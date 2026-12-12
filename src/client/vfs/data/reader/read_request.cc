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

#include <butil/time.h>
#include <bvar/bvar.h>

#include <algorithm>
#include <boost/intrusive_ptr.hpp>
#include <chrono>
#include <climits>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/cleanup_executor.h"
#include "client/vfs/common/completion_lane.h"
#include "client/vfs/data/reader/file_reader.h"
#include "client/vfs/data/writer/file_writer.h"
#include "client/vfs/data/writer_table.h"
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
  boost::intrusive_ptr<FileReader> reader;
  ContextSPtr ctx;
  IOBuffer* output;
  const FileRange requested;
  std::atomic<bool>* cancelled;
  ReadCallback done;
  RegisterReadInterrupt on_wait;
  std::vector<PartialReadRequest> parts;
  std::atomic<size_t> remaining{0};
  ReadVersion version{};
  uint64_t start_size_epoch{0};
  uint64_t epoch{0};
  bool version_registered{false};
  using Clock = std::chrono::steady_clock;
  std::optional<Clock::time_point> deadline;
  int retries{0};
  static constexpr int kMaxDirtyFlushRetries = 2;
  int flush_retries{0};
  std::atomic<bool> flush_async{false};
  bool prefetched = false;
  bool counted_backpressure = false;
  bool from_waiter = false;

  AsyncRead(FileReader& reader, ContextSPtr ctx, IOBuffer* output,
            FileRange requested, std::atomic<bool>* cancelled,
            ReadCallback done, RegisterReadInterrupt on_wait)
      : reader(&reader),
        ctx(std::move(ctx)),
        output(output),
        requested(requested),
        cancelled(cancelled),
        done(std::move(done)),
        on_wait(std::move(on_wait)) {}

  bool Interrupted() const {
    return reader->closing_.load(std::memory_order_acquire) ||
           (cancelled && cancelled->load(std::memory_order_acquire));
  }

  // Relay outside reader->mutex_: a wake can resume another read inline.
  // The pool checks the front watermark against actual usage after allocation.
  void RelayIfWoken() {
    if (BAIDU_UNLIKELY(from_waiter)) {
      from_waiter = false;
      reader->vfs_hub_->GetReadMemPool()->RelayWaiters();
    }
  }

  // Callback copies must share the gate so even an inline completion can
  // release it before Prepare, cancellation, or the last writer reference.
  struct ExclusiveSnapshot {
    ExclusiveSnapshot(VFSHub* hub, WriterTable* table, FileWriter* writer,
                      FileWriter::MetaExclusiveGuard gate)
        : hub(hub), table(table), writer(writer), gate(std::move(gate)) {}
    ExclusiveSnapshot(const ExclusiveSnapshot&) = delete;
    ExclusiveSnapshot& operator=(const ExclusiveSnapshot&) = delete;
    ~ExclusiveSnapshot() { ReleaseAndRun(nullptr); }

    VFSHub* hub;
    WriterTable* table;
    FileWriter* writer;
    FileWriter::MetaExclusiveGuard gate;

    void ReleaseAndRun(std::function<void()> cb) {
      auto* w = std::exchange(writer, nullptr);
      if (!w) return;
      gate.ReleaseAndRun([hub = hub, table = table, w, cb = std::move(cb)] {
        auto release = [table, w] { table->ReleaseWriter(w); };
        auto* cleanup = hub->GetCleanupExecutor();
        if (!cleanup || !cleanup->PostIoTask(release)) release();
        if (cb) cb();
      });
    }
  };

  void Start(bool skip_backpressure = false,
             std::shared_ptr<ExclusiveSnapshot> snapshot = nullptr) {
    auto finish = [this, skip_backpressure, snapshot](Status s,
                                                      const Attr& attr) {
      if (snapshot) {
        return snapshot->ReleaseAndRun(
            [self = shared_from_this(), skip_backpressure, s, attr] {
              if (!s.ok()) return self->done(s, 0);
              self->Prepare(attr, skip_backpressure, /*snapshot_clean=*/true);
            });
      }
      if (!s.ok()) {
        RelayIfWoken();
        return done(s, 0);
      }
      Prepare(attr, skip_backpressure);
    };
    if (Interrupted()) return finish(Status::Abort("read interrupted"), {});
    start_size_epoch =
        reader->size_invalidate_epoch_.load(std::memory_order_acquire);
    Attr attr;
    if (reader->vfs_hub_->GetMetaSystem()->TryGetAttrLocal(ctx, reader->ino_,
                                                           &attr)) {
      return finish(Status::OK(), attr);
    }
    auto lookup = [self = shared_from_this(), finish] {
      Attr attr;
      auto s = self->reader->GetAttr(self->ctx, &attr);
      finish(std::move(s), attr);
    };
    auto* lane = reader->vfs_hub_->GetBlockingLane();
    if (!lane || lane->IsOnBlockingLane()) return lookup();
    if (!snapshot && on_wait) on_wait({});
    if (Interrupted()) return finish(Status::Abort("read interrupted"), {});
    std::function<void()> task = std::move(lookup);
    switch (lane->TryPostIoProducer(task)) {
      case BlockingLane::PostResult::kAccepted:
        return;
      case BlockingLane::PostResult::kQueueFull:
        if (auto* read_exec = reader->vfs_hub_->GetReadExecutor()) {
          if (read_exec->TryExecute(std::move(task))) return;
        }
        break;
      case BlockingLane::PostResult::kStopping:
        break;
    }
    finish(Status::Abort("metadata lane unavailable"), {});
  }

  void ScheduleStart(bool skip_backpressure,
                     std::shared_ptr<ExclusiveSnapshot> snapshot,
                     bool from_callback) {
    auto* hub = reader->vfs_hub_;
    if (!from_callback || !hub->GetBlockStore()->MayHoldThrottleInCallback()) {
      return Start(skip_backpressure, std::move(snapshot));
    }

    // A dependent GET may need the throttle slot held by this PUT callback.
    std::function<void()> run = [self = shared_from_this(), skip_backpressure,
                                 snapshot]() mutable {
      self->Start(skip_backpressure, std::move(snapshot));
    };
    auto* lane = hub->GetCompletionLane();
    if (lane && lane->PostContinuation(reader->ino_, run)) return;
    auto* exec = hub->GetReadExecutor();
    if (exec && exec->TryExecute(std::move(run))) return;
    if (!lane && !exec) return run();

    auto abort = [self = shared_from_this()] {
      self->done(Status::Abort("read offload stopped"), 0);
    };
    if (snapshot) return snapshot->ReleaseAndRun(std::move(abort));
    abort();
  }

  // Under sustained extensions, keep writes out until GetAttr observes the
  // length covered by the flushed slices. Never block the metadata lane on IO.
  void FlushAndSnapshot(WriterTable* table, FileWriter* writer,
                        bool skip_backpressure) {
    if (on_wait) on_wait({});
    writer->AcquireMetaExclusiveAsync(
        [self = shared_from_this(), table, writer,
         skip_backpressure](FileWriter::MetaExclusiveGuard gate) {
          auto snapshot = std::make_shared<ExclusiveSnapshot>(
              self->reader->vfs_hub_, table, writer, std::move(gate));
          if (writer->TryFastCleanCheck()) {
            return self->Start(skip_backpressure, std::move(snapshot));
          }
          writer->AsyncFlush(
              [self, snapshot, skip_backpressure](Status s) {
                if (s.ok()) s = snapshot->writer->GetStatus();
                if (!s.ok()) {
                  return snapshot->ReleaseAndRun(
                      [self, s] { self->done(s, 0); });
                }
                self->ScheduleStart(skip_backpressure, snapshot, true);
              },
              ExecHint::kBackground);
        });
  }

  void RetryVersion(bool skip_backpressure = false) {
    if (retries < 3) {
      ++retries;
      return Start(skip_backpressure);
    }
    RelayIfWoken();
    vfs_read_version_retry_exhausted << 1;
    done(Status::IoError("read version retry exhausted"), 0);
  }

  void Prepare(const Attr& attr, bool skip_backpressure,
               bool snapshot_clean = false) {
    if (Interrupted()) {
      RelayIfWoken();
      return done(Status::Abort("read interrupted"), 0);
    }
    const auto length =
        requested.offset >= attr.length
            ? 0
            : std::min<uint64_t>(requested.len, attr.length - requested.offset);
    // A sibling can extend the visible length between the initial flush and
    // GetAttr. Publish its slices before treating any missing data as holes.
    if (length && !snapshot_clean) {
      auto* table = reader->vfs_hub_->GetWriterTable();
      if (table && table->HasDirtyWriter(reader->ino_)) {
        RelayIfWoken();
        auto* handles = reader->vfs_hub_->GetHandleManager();
        if (flush_retries < kMaxDirtyFlushRetries && handles) {
          ++flush_retries;
          flush_async.store(false, std::memory_order_relaxed);
          return handles->FlushByInoAsync(
              reader->ino_,
              [self = shared_from_this(), skip_backpressure](Status s) {
                if (!s.ok()) return self->done(s, 0);
                self->ScheduleStart(
                    skip_backpressure, nullptr,
                    self->flush_async.load(std::memory_order_acquire));
              },
              [this, on_wait = on_wait] {
                flush_async.store(true, std::memory_order_release);
                if (on_wait) on_wait({});
              });
        }
        // The last writer may have closed since HasDirtyWriter.
        if (auto* writer = table->PeekWriter(reader->ino_)) {
          return FlushAndSnapshot(table, writer, skip_backpressure);
        }
      }
    }
    const FileRange range{requested.offset, static_cast<int64_t>(length)};
    if (length && !prefetched) {
      prefetched = true;
      reader->CheckPrefetch(ctx, attr, range);
    }
    std::vector<ReadRequestSptr> fg_submit, bg_submit, retired;
    {
      std::unique_lock<std::mutex> lock(reader->mutex_);
      // Validate even EOF before using the attribute snapshot.
      if (reader->size_invalidate_epoch_.load(std::memory_order_relaxed) !=
          start_size_epoch) {
        lock.unlock();
        return RetryVersion(skip_backpressure);
      }
      if (!length) {
        lock.unlock();
        RelayIfWoken();
        return done(Status::OK(), 0);
      }
      bool ready = reader->AppendReady(range, output);
      if (!ready && !skip_backpressure && FLAGS_vfs_read_waiter_v2 &&
          reader->UsedRatio() > FLAGS_vfs_read_mempool_backpressure_watermark) {
        reader->ReclaimIdleLocked(range, retired);
        lock.unlock();
        // Returning pool slots may resume other parked reads.
        retired.clear();
        if (reader->UsedRatio() > FLAGS_vfs_read_mempool_backpressure_watermark)
          return Park(attr);
        lock.lock();
        if (reader->size_invalidate_epoch_.load(std::memory_order_relaxed) !=
            start_size_epoch) {
          lock.unlock();
          return RetryVersion(skip_backpressure);
        }
        ready = reader->AppendReady(range, output);
      }
      if (ready) {
        if (reader->UsedRatio() <
            std::min(FLAGS_vfs_read_mempool_readahead_watermark,
                     FLAGS_vfs_read_mempool_backpressure_watermark)) {
          reader->CheckReadahead(ctx, range, attr.length, bg_submit);
        }
        if (!bg_submit.empty() ||
            reader->requests_.size() > FileReader::kMaxReadRequests) {
          reader->CleanUpRequest(ctx, range, retired);
        }
        lock.unlock();
        retired.clear();
        for (auto& req : bg_submit) reader->RunReadRequest(ctx, std::move(req));
        RelayIfWoken();
        return done(Status::OK(), range.len);
      }
      reader->CleanUpRequest(ctx, range, retired);
      if (auto req = reader->FindCoveringRequest(range)) {
        parts.push_back(
            {req, range.offset - req->req.frange.offset, range.len});
      } else {
        auto ranges = reader->SplitRange(ctx, range);
        parts = reader->PrepareRequests(ctx, ranges, fg_submit);
      }
      if (parts.size() > 1) {
        epoch = reader->invalidate_epoch_.load(std::memory_order_relaxed);
        version = {range, epoch};
        reader->active_versions_.push_back(&version);
        version_registered = true;
      }
      constexpr int64_t kTailSize = 32 << 10;
      auto tail =
          static_cast<int64_t>(std::min<uint64_t>(attr.length, kTailSize));
      if (attr.length - range.End() < kTailSize) {
        reader->MakeReadahead(
            ctx, {static_cast<int64_t>(attr.length) - tail, tail}, bg_submit);
      }
      reader->CheckReadahead(ctx, range, attr.length, bg_submit);
    }
    retired.clear();
    RelayIfWoken();
    Submit(std::move(fg_submit), std::move(bg_submit));
  }

  void Park(const Attr& attr) {
    using namespace std::chrono;
    RelayIfWoken();
    if (Interrupted()) return done(Status::Abort("read interrupted"), 0);
    auto* hub = reader->vfs_hub_;
    auto* pool = hub->GetReadMemPool();
    auto* lane = hub->GetCompletionLane();
    auto ticket = std::make_shared<WaiterTicket>();
    const auto now = Clock::now();
    if (!deadline)
      deadline = now + milliseconds(FLAGS_vfs_read_mempool_wait_timeout_ms);
    if (now >= *deadline) return Prepare(attr, true);
    ticket->abs_deadline = *deadline;
    ticket->cancelled = cancelled;
    ticket->requested_bytes =
        static_cast<size_t>(std::max<int64_t>(requested.len, 4096));
    const auto key = reader->ino_;
    auto start_us = butil::monotonic_time_us();
    if (!counted_backpressure) {
      counted_backpressure = true;
      vfs_read_backpressure_num << 1;
    }
    ticket->wake_cb = [self = shared_from_this(), pool, lane, key,
                       start_us](Status s) {
      vfs_read_backpressure_wait << (butil::monotonic_time_us() - start_us);
      if (s.IsTimeout()) vfs_read_backpressure_timeout_num << 1;
      auto resume = [self, s] {
        if (!s.ok() && !s.IsTimeout()) return self->done(s, 0);
        self->from_waiter = s.ok();
        self->Start(s.IsTimeout());
      };
      if (!lane) return resume();
      if (!lane->PostContinuation(key, std::move(resume))) {
        if (s.ok()) pool->RelayWaiters();
        self->done(Status::Abort("completion lane stopped"), 0);
      }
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

    switch (
        pool->TryEnqueueWaiter(FLAGS_vfs_read_mempool_backpressure_watermark,
                               ticket, FLAGS_vfs_read_mempool_max_waiters)) {
      case WaitResult::kEnqueued: {
        auto expire = [weak, pool] {
          if (auto t = weak.lock()) {
            pool->CancelWaiter(t, Status::Timeout("read mempool wait timeout"));
          }
        };
        const auto remain =
            ceil<milliseconds>(ticket->abs_deadline - Clock::now());
        if (remain.count() <= 0) return expire();
        if (!hub->GetReadCleanupExecutor()->Schedule(
                expire, std::min<int64_t>(remain.count(), INT_MAX))) {
          pool->CancelWaiter(ticket, Status::Abort("read cleanup stopped"));
          return;
        }
        if (steady_clock::now() >= ticket->abs_deadline) expire();
        return;
      }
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
    auto wake = [self = shared_from_this()] {
      self->Arrive(/*from_callback=*/true);
    };
    for (const auto& part : parts) {
      std::lock_guard<std::mutex> lock(part.req->mutex);
      if (part.req->state == kReady || part.req->state == kInvalid) {
        --remaining;
      } else {
        part.req->waiters.emplace_back(wake);
      }
    }
    // The caller's extra count keeps the reply behind interrupt registration.
    if (remaining.load(std::memory_order_relaxed) > 1 && on_wait) on_wait({});
    for (auto& req : fg_submit) {
      if (FLAGS_vfs_inline_submit) {
        reader->DoReadRequstInline(ctx, std::move(req));
      } else {
        reader->RunReadRequest(ctx, std::move(req));
      }
    }
    for (auto& req : bg_submit) reader->RunReadRequest(ctx, std::move(req));
    Arrive(/*from_callback=*/false);
  }

  void Arrive(bool from_callback = false) {
    if (remaining.fetch_sub(1) != 1) return;
    bool overlap = false;
    if (version_registered) {
      std::lock_guard<std::mutex> lock(reader->mutex_);
      auto& versions = reader->active_versions_;
      versions.erase(std::find(versions.begin(), versions.end(), &version));
      overlap = version.last_invalidation != epoch;
      version_registered = false;
    }
    if (reader->size_invalidate_epoch_.load(std::memory_order_acquire) !=
        start_size_epoch) {
      overlap = true;
    }
    Status s;
    uint64_t bytes = 0;
    for (const auto& part : parts) {
      std::lock_guard<std::mutex> lock(part.req->mutex);
      s = part.req->status;
      if (!s.ok()) break;
    }
    if (Interrupted()) s = Status::Abort("read interrupted");
    if (!overlap && s.ok()) {
      // The reader reference makes ready slots immutable, even after detach.
      for (const auto& part : parts) {
        CHECK_EQ(part.req->buffer.AppendTo(output, part.len, part.offset),
                 part.len);
        bytes += part.len;
      }
    }
    reader->ReleasePartialRequests(parts);
    parts.clear();
    if (overlap && s.ok()) {
      if (!from_callback) return RetryVersion();
      // Storage may hold the last throttle slot until this callback returns.
      std::function<void()> retry = [self = shared_from_this()] {
        self->RetryVersion();
      };
      auto* lane = reader->vfs_hub_->GetCompletionLane();
      if (lane && lane->PostContinuation(reader->ino_, retry)) return;
      auto* read_exec = reader->vfs_hub_->GetReadExecutor();
      if (read_exec && read_exec->TryExecute(std::move(retry))) return;
      if (!lane && !read_exec) return RetryVersion();
      return done(Status::Abort("read retry stopped"), 0);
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
