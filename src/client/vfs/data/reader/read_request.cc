/*
 * Copyright (c) 2025 dingodb.com, Inc. All Rights Reserved
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "client/vfs/data/reader/read_request.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <mutex>

#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/completion_lane.h"
#include "client/vfs/data/reader/file_reader.h"
#include "client/vfs/hub/vfs_hub.h"
#include "common/options/client.h"

namespace dingofs {
namespace client {
namespace vfs {

static bvar::Adder<uint64_t> vfs_read_backpressure_num(
    "vfs_read_backpressure_num");  // foreground reads that hit backpressure
static bvar::LatencyRecorder vfs_read_backpressure_wait(
    "vfs_read_backpressure_wait");  // foreground wait time (us)
static bvar::Adder<uint64_t> vfs_read_backpressure_timeout_num(
    "vfs_read_backpressure_timeout_num");  // wait window expired still over wm

static bvar::Adder<uint64_t> vfs_read_version_retry_exhausted(
    "vfs_read_version_retry_exhausted");

void ReadRequest::ToStateUnLock(ReadRequestState new_state,
                                TransitionReason reason) {
  VLOG(9) << fmt::format("ReadRequest::ToState uuid: {} [{}-{}] reason: {}",
                         UUID(), ReadRequestStateToString(state),
                         ReadRequestStateToString(new_state),
                         TransitionReasonToString(reason));
  state = new_state;
}

std::string ReadRequest::ToStringUnlock() const {
  return fmt::format(
      "(uuid: {}, state: {}, readers: {}, access_sec: {},req:  {}, status: {})",
      UUID(), ReadRequestStateToString(state), readers, access_sec,
      req.ToString(), status.ToString());
}

std::string ReadRequest::ToString() const {
  std::unique_lock<std::mutex> lock(mutex);
  return ToStringUnlock();
}

std::string PartialReadRequest::ToString() const {
  return fmt::format("(uuid: {}, req_range: [{}-{}), req: {})", req->UUID(),
                     offset, (offset + len), req->ToString());
}

std::string PartialReadRequest::ToStringUnlock() const {
  return fmt::format("(uuid: {}, req_range: [{}-{}), req: {})", req->UUID(),
                     offset, (offset + len), req->ToStringUnlock());
}

// One owner of the foreground references and completion callback per read.
// The extra count in Submit keeps inline completions behind waiter
// registration.
struct FileReader::AsyncRead : std::enable_shared_from_this<AsyncRead> {
  FileReader& reader;
  ContextSPtr ctx;
  IOBuffer* output;
  const FileRange requested;
  std::atomic<bool>* cancelled;
  ReadCallback done;
  RegisterReadInterrupt on_wait;
  std::vector<PartialReadRequest> parts;
  std::atomic<size_t> remaining{0};
  ReadVersion version{};
  uint64_t epoch{0};
  using Clock = std::chrono::steady_clock;
  std::optional<Clock::time_point> deadline;
  int retries{0};

  AsyncRead(FileReader& reader, ContextSPtr ctx, IOBuffer* output,
            FileRange requested, std::atomic<bool>* cancelled,
            ReadCallback done, RegisterReadInterrupt on_wait)
      : reader(reader),
        ctx(std::move(ctx)),
        output(output),
        requested(requested),
        cancelled(cancelled),
        done(std::move(done)),
        on_wait(std::move(on_wait)) {}

  bool Interrupted() const {
    return reader.closing_.load(std::memory_order_acquire) ||
           (cancelled && cancelled->load(std::memory_order_acquire));
  }

  void Start() {
    if (Interrupted()) return done(Status::Abort("read interrupted"), 0);
    Attr attr;
    if (reader.vfs_hub_->GetMetaSystem()->TryGetAttrLocal(ctx, reader.ino_,
                                                          &attr)) {
      return Prepare(attr, false);
    }
    auto lookup = [self = shared_from_this()] {
      Attr attr;
      auto s = self->reader.GetAttr(self->ctx, &attr);
      if (!s.ok()) return self->done(s, 0);
      self->Prepare(attr, false);
    };
    auto* lane = reader.vfs_hub_->GetBlockingLane();
    if (!lane || lane->IsOnBlockingLane()) return lookup();
    if (!lane->PostIoProducer(std::move(lookup)))
      done(Status::Abort("metadata lane unavailable"), 0);
  }

  void Prepare(const Attr& attr, bool skip_backpressure) {
    if (Interrupted()) return done(Status::Abort("read interrupted"), 0);
    if (requested.offset >= attr.length || requested.len == 0)
      return done(Status::OK(), 0);
    const FileRange range{requested.offset,
                          static_cast<int64_t>(std::min<uint64_t>(
                              requested.len, attr.length - requested.offset))};
    if (!deadline) reader.CheckPrefetch(ctx, attr, range);
    std::vector<ReadRequestSptr> fg_submit, bg_submit, retired;
    {
      std::unique_lock<std::mutex> lock(reader.mutex_);
      bool ready = reader.AppendReady(range, output);
      if (!ready && !skip_backpressure && FLAGS_vfs_read_waiter_v2 &&
          reader.UsedRatio() > FLAGS_vfs_read_mempool_backpressure_watermark) {
        reader.ReclaimIdleLocked(range, retired);
        lock.unlock();
        // Returning pool slots may resume other parked reads.
        retired.clear();
        if (reader.UsedRatio() > FLAGS_vfs_read_mempool_backpressure_watermark)
          return Park(attr);
        lock.lock();
        ready = reader.AppendReady(range, output);
      }
      if (ready) {
        if (reader.UsedRatio() <
            std::min(FLAGS_vfs_read_mempool_readahead_watermark,
                     FLAGS_vfs_read_mempool_backpressure_watermark)) {
          reader.CheckReadahead(ctx, range, attr.length, bg_submit);
        }
        lock.unlock();
        for (auto& req : bg_submit) reader.RunReadRequest(ctx, std::move(req));
        return done(Status::OK(), range.len);
      }
      reader.CleanUpRequest(ctx, range, retired);
      auto ranges = reader.SplitRange(ctx, range);
      parts = reader.PrepareRequests(ctx, ranges, fg_submit);
      if (parts.size() > 1) {
        epoch = reader.invalidate_epoch_;
        version = {range, epoch};
        reader.active_versions_.push_back(&version);
      }
      constexpr int64_t kTailSize = 32 << 10;
      auto tail =
          static_cast<int64_t>(std::min<uint64_t>(attr.length, kTailSize));
      if (attr.length - range.End() < kTailSize) {
        reader.MakeReadahead(
            ctx, {static_cast<int64_t>(attr.length) - tail, tail}, bg_submit);
      }
      reader.CheckReadahead(ctx, range, attr.length, bg_submit);
    }
    retired.clear();
    Submit(std::move(fg_submit), std::move(bg_submit));
  }

  void Park(const Attr& attr) {
    using namespace std::chrono;
    auto* hub = reader.vfs_hub_;
    auto* pool = hub->GetReadMemPool();
    auto* lane = hub->GetCompletionLane();
    auto ticket = std::make_shared<WaiterTicket>();
    const auto now = Clock::now();
    if (!deadline)
      deadline = now + milliseconds(FLAGS_vfs_read_mempool_wait_timeout_ms);
    if (now >= *deadline) return Prepare(attr, true);
    auto delay = ceil<milliseconds>(*deadline - now);
    ticket->abs_deadline = *deadline;
    ticket->cancelled = cancelled;
    const auto key = reader.ino_;
    auto start_us = butil::monotonic_time_us();
    vfs_read_backpressure_num << 1;
    ticket->wake_cb = [self = shared_from_this(), lane, key, attr,
                       start_us](Status s) {
      vfs_read_backpressure_wait << (butil::monotonic_time_us() - start_us);
      if (s.IsTimeout()) vfs_read_backpressure_timeout_num << 1;
      auto resume = [self, attr, s] {
        if (!s.ok() && !s.IsTimeout()) return self->done(s, 0);
        self->Prepare(attr, s.IsTimeout());
      };
      if (!lane) return resume();
      if (!lane->PostContinuation(key, std::move(resume)))
        self->done(Status::Abort("completion lane stopped"), 0);
    };
    std::weak_ptr<WaiterTicket> weak = ticket;
    if (on_wait && lane) {
      on_wait([weak, pool, lane, key](std::shared_ptr<void> owner) {
        lane->PostContinuation(key, [weak, pool, owner = std::move(owner)] {
          if (auto t = weak.lock())
            pool->CancelWaiter(t, Status::Abort("interrupted"));
        });
      });
    }

    auto expire = [weak, pool] {
      if (auto t = weak.lock())
        pool->CancelWaiter(t, Status::Timeout("read mempool wait timeout"));
    };
    // Arm the timer before publishing. Check the deadline again after enqueue
    // in case the timer already ran while the ticket was being registered.
    if (!hub->GetReadCleanupExecutor()->Schedule(
            expire, std::min<int64_t>(delay.count(), INT_MAX))) {
      return done(Status::Abort("read cleanup stopped"), 0);
    }
    switch (
        pool->TryEnqueueWaiter(FLAGS_vfs_read_mempool_backpressure_watermark,
                               ticket, FLAGS_vfs_read_mempool_max_waiters)) {
      case WaitResult::kEnqueued:
        if (steady_clock::now() >= ticket->abs_deadline) expire();
        return;
      case WaitResult::kProceedNow:
        return Prepare(attr, true);
      case WaitResult::kCancelled:
        return done(Status::Abort("interrupted"), 0);
      case WaitResult::kStopping:
        return done(Status::Abort("stopping"), 0);
      case WaitResult::kQueueFull:
        return done(Status::OutOfMemory("read mempool waiter queue full"), 0);
    }
  }

  void Submit(std::vector<ReadRequestSptr> fg_submit,
              std::vector<ReadRequestSptr> bg_submit) {
    remaining = parts.size() + 1;
    auto wake = [self = shared_from_this()] { self->Arrive(); };
    for (const auto& part : parts) {
      std::lock_guard<std::mutex> lock(part.req->mutex);
      if (part.req->state == kReady || part.req->state == kInvalid) {
        --remaining;
      } else {
        part.req->waiters.emplace_back(wake);
      }
    }
    for (auto& req : fg_submit) {
      if (FLAGS_vfs_inline_submit) {
        reader.DoReadRequstInline(ctx, std::move(req));
      } else {
        reader.RunReadRequest(ctx, std::move(req));
      }
    }
    for (auto& req : bg_submit) reader.RunReadRequest(ctx, std::move(req));
    Arrive();
  }

  void Arrive() {
    if (remaining.fetch_sub(1) != 1) return;
    bool overlap = false;
    if (parts.size() > 1) {
      std::lock_guard<std::mutex> lock(reader.mutex_);
      auto& versions = reader.active_versions_;
      versions.erase(std::find(versions.begin(), versions.end(), &version));
      overlap = version.last_invalidation != epoch;
    }
    Status s;
    uint64_t bytes = 0;
    for (const auto& part : parts) {
      std::lock_guard<std::mutex> lock(part.req->mutex);
      s = part.req->status;
      if (!s.ok()) break;
    }
    if (Interrupted()) s = Status::Abort("read interrupted");
    const bool retry = s.ok() && overlap && retries < 2;
    if (s.ok() && overlap && !retry) vfs_read_version_retry_exhausted << 1;
    if (!retry && s.ok()) {
      // The reader reference makes ready slots immutable, even after detach.
      for (const auto& part : parts) {
        CHECK_EQ(part.req->buffer.AppendTo(output, part.len, part.offset),
                 part.len);
        bytes += part.len;
      }
    }
    reader.ReleasePartialRequests(parts);
    parts.clear();
    if (retry) {
      ++retries;
      return Start();
    }
    done(s, bytes);
  }
};

void FileReader::ReadAsync(ContextSPtr ctx, DataBuffer* data_buffer,
                           int64_t size, int64_t offset,
                           std::atomic<bool>* cancelled, ReadCallback cb,
                           RegisterReadInterrupt on_wait) {
  // Publish before the first metadata lookup or read snapshot.
  if (!ever_read_.load(std::memory_order_acquire)) {
    ever_read_.store(true, std::memory_order_seq_cst);
  }
  if (offset < 0 || size < 0 || size > INT64_MAX - offset) {
    return cb(Status::InvalidParam("invalid read range"), 0);
  }
  std::make_shared<AsyncRead>(*this, std::move(ctx), data_buffer->RawIOBuffer(),
                              FileRange{offset, size}, cancelled, std::move(cb),
                              std::move(on_wait))
      ->Start();
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
