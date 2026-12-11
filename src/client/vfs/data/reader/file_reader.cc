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

#include "client/vfs/data/reader/file_reader.h"

#include <absl/synchronization/blocking_counter.h>
#include <aws/s3/model/ObjectLockRetentionMode.h>
#include <butil/strings/string_split.h>
#include <butil/time.h>
#include <bvar/latency_recorder.h>
#include <fmt/format.h>
#include <glog/logging.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <boost/range/algorithm/find.hpp>
#include <boost/range/algorithm/sort.hpp>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <memory>
#include <mutex>

#include "client/vfs/components/prefetch_manager.h"
#include "client/vfs/components/warmup_manager.h"
#include "client/vfs/data/common/common.h"
#include "client/vfs/data/reader/chunk_reader.h"
#include "client/vfs/data_buffer.h"
#include "client/vfs/hub/vfs_hub.h"
#include "client/vfs/vfs_meta.h"
#include "common/status.h"
#include "common/trace/context.h"
#include "read_request.h"
#include "utils/scoped_cleanup.h"

namespace dingofs {
namespace client {
namespace vfs {

// TODO: maybe we need rreq manager in future
static bvar::Adder<uint64_t> vfs_rreq_in_queue("vfs_rreq_in_queue");
static bvar::Adder<uint64_t> vfs_rreq_inflighting("vfs_rreq_inflighting");

// Read-mempool backpressure observability (for tuning the watermark; see
// read-path-readmempool.md §5). All auto-exposed on /vars.
static bvar::Adder<uint64_t> vfs_read_readahead_suppressed_num(
    "vfs_read_readahead_suppressed_num");  // readahead skipped (over watermark)
static const uint64_t kReqValidityTimeoutS = 30;
static const uint32_t kMaxReadRequests = 64;

#define METHOD_NAME() ("FileReader::" + std::string(__FUNCTION__))

namespace {

bool CanDeleteRequest(const ReadRequestSptr& req) {
  std::unique_lock<std::mutex> req_lock(req->mutex);
  return req->readers == 0 && req->state == ReadRequestState::kInvalid;
}

bool AllocateSlot(ReadRequest& req, ReadMemPool& pool) {
  auto len = static_cast<size_t>(req.req.frange.len);
  auto slot = pool.Allocate(len);
  if (!slot) return false;
  req.dst = ReadBufView{slot.data(), 0, len};
  req.buffer.AppendUserData(slot.Disown(), len, pool.Deleter());
  return true;
}

}  // namespace

FileReader::FileReader(VFSHub* hub, uint64_t fh, uint64_t ino)
    : vfs_hub_(hub),
      fh_(fh),
      ino_(ino),
      uuid_(fmt::format("file_reader-{}-{}", ino, fh)),
      chunk_size_(hub->GetFsInfo().chunk_size),
      block_size_(hub->GetFsInfo().block_size),
      policy_(new ReadaheadPoclicy(fh)) {}

// when file reader destructor called,
// meas no reader and all background read requests should be done
FileReader::~FileReader() {
  CHECK(closing_.load(std::memory_order_acquire))
      << uuid_ << " FileReader destructor called without Close";

  {
    std::vector<ReadRequestSptr> to_delete;

    std::unique_lock<std::mutex> lock(mutex_);
    for (auto& [req_id, req_ptr] : requests_) {
      {
        std::lock_guard<std::mutex> req_lock(req_ptr->mutex);
        VLOG(12) << fmt::format("{} FileReader destructor delete req: {}",
                                uuid_, req_ptr->ToStringUnlock());
        CHECK_EQ(req_ptr->readers, 0);
        req_ptr->ToStateUnLock(ReadRequestState::kInvalid,
                               TransitionReason::kInvalidate);
      }
      to_delete.push_back(req_ptr);
    }

    for (const auto& req : to_delete) {
      DeleteReadRequestUnlock(req);
    }
  }

  if (FLAGS_vfs_print_readahead_stats) {
    LOG(INFO) << fmt::format("{} FileReader done, readahead_stats: {}", uuid_,
                             policy_->readahead_stats.ToString());
  }
}

Status FileReader::Open() {
  VLOG(9) << fmt::format("{} FileReader opened", uuid_);
  SchedulePeriodicShrink();
  return Status::OK();
}

void FileReader::Close() {
  if (closing_.load(std::memory_order_acquire)) {
    return;
  }
  closing_.store(true, std::memory_order_release);
  VLOG(9) << fmt::format("{} FileReader closed", uuid_);
}

void FileReader::AcquireRef() {
  int64_t orgin = refs_.fetch_add(1);
  VLOG(12) << fmt::format("{} AcquireRef origin refs: {}", uuid_, orgin);
  CHECK_GE(orgin, 0);
}

void FileReader::ReleaseRef() {
  const auto ino = ino_;
  const auto fh = fh_;
  const auto previous = refs_.fetch_sub(1);
  VLOG(12) << fmt::format("file_reader-{}-{} ReleaseRef origin refs: {}", ino,
                          fh, previous);
  CHECK_GT(previous, 0);
  if (previous == 1) {
    delete this;
  }
}

void FileReader::ShrinkMem() {
  int64_t used = UsedMem();
  int64_t total = TotalMem();

  // Only reclaim idle readahead once the pool is under pressure.
  if (UsedRatio() < FLAGS_vfs_read_mempool_readahead_watermark) {
    VLOG(3) << fmt::format(
        "{} ShrinkMem skipped, used: {}, total: {}, ratio < {}", uuid_, used,
        total, FLAGS_vfs_read_mempool_readahead_watermark);
    return;
  }

  int64_t now = butil::monotonic_time_s();
  int64_t idle_sec = 60;
  if (total > 0) {
    idle_sec /= std::max<int64_t>(1, used / total);
  }
  VLOG(9) << fmt::format(
      "{} ShrinkMem start, used: {}, total: {}, idle_sec: {}, now: {}", uuid_,
      used, total, idle_sec, now);

  std::vector<ReadRequestSptr> to_delete;

  std::unique_lock<std::mutex> lock(mutex_);
  for (auto& [req_id, req] : requests_) {
    std::unique_lock<std::mutex> req_lock(req->mutex);
    VLOG(9) << fmt::format("{} ShrinkMem check req: {}", uuid_,
                           req->ToStringUnlock());

    // We can only delete if no one is reading it
    if (req->readers > 0) {
      continue;
    }

    // TODO: support delete new/busy requests
    bool should_drop = false;
    if (req->state == ReadRequestState::kInvalid) {
      should_drop = true;
    } else if (req->state == ReadRequestState::kReady) {
      if (req->access_sec + idle_sec < now) {
        should_drop = true;
      } else if (!IsProtectedReq(req)) {
        should_drop = true;
      }
    }

    if (should_drop) {
      if (req->state == ReadRequestState::kReady) {
        req->ToStateUnLock(ReadRequestState::kInvalid,
                           TransitionReason::kCleanUp);
      }
      to_delete.push_back(req);
    }
  }

  for (const auto& req : to_delete) {
    DeleteReadRequestUnlock(req);
  }
}

void FileReader::SchedulePeriodicShrink() {
  if (closing_.load(std::memory_order_acquire)) {
    LOG(INFO) << fmt::format("{} SchedulePeriodicShrink skipped because closed",
                             uuid_);
    return;
  }

  AcquireRef();
  std::shared_ptr<FileReader> guard(this,
                                    [](FileReader* p) { p->ReleaseRef(); });
  vfs_hub_->GetReadCleanupExecutor()->Schedule(
      [guard = std::move(guard)] { guard->RunPeriodicShrink(); },
      FLAGS_vfs_periodic_flush_interval_ms);
}

void FileReader::RunPeriodicShrink() {
  if (closing_.load(std::memory_order_acquire)) {
    LOG(INFO) << fmt::format("{} RunPeriodicShrink skipped because closed",
                             uuid_);
    return;
  }

  ShrinkMem();

  SchedulePeriodicShrink();
}

void FileReader::Invalidate(int64_t offset, int64_t size) {
  VLOG(9) << fmt::format("{} Invalidate for range [{}-{}))", uuid_, offset,
                         offset + size);
  std::vector<ReadRequestSptr> to_delete;

  std::unique_lock<std::mutex> lock(mutex_);

  const FileRange range{offset, size};
  ++invalidate_epoch_;
  for (auto* version : active_versions_) {
    if (range.Overlaps(version->range))
      version->last_invalidation = invalidate_epoch_;
  }
  for (auto it = requests_.begin(); it != requests_.end();) {
    auto req = (it++)->second;
    if (!req->Overlaps(range)) continue;
    std::lock_guard<std::mutex> req_lock(req->mutex);
    if (req->state == kBusy) {
      req->ToStateUnLock(kRefresh, kInvalidate);
    } else if (req->state == kReady) {
      if (req->readers > 0) {
        req->detached = true;
        requests_.erase(req->ReqId());
      } else {
        req->ToStateUnLock(kInvalid, kInvalidate);
        to_delete.push_back(req);
      }
    }
  }
  for (const auto& req : to_delete) {
    DeleteReadRequestUnlock(req);
  }
}

void FileReader::DoReadRequstInline(ContextSPtr ctx, ReadRequestSptr req) {
  AcquireRef();
  vfs_rreq_inflighting << 1;
  DoReadRequst(std::move(ctx), std::move(req));
  vfs_rreq_inflighting << -1;
  ReleaseRef();
}

void FileReader::RunReadRequest(ContextSPtr ctx, ReadRequestSptr req) {
  AcquireRef();
  vfs_rreq_in_queue << 1;

  vfs_hub_->GetReadExecutor()->Execute([this, ctx = std::move(ctx), req]() {
    vfs_rreq_in_queue << -1;

    vfs_rreq_inflighting << 1;
    DoReadRequst(ctx, req);
    vfs_rreq_inflighting << -1;

    ReleaseRef();
  });
}

// split request by block boundary
ReadRequestSptr FileReader::NewReadRequest(int64_t s, int64_t e) {
  int64_t chunk_indx = s / chunk_size_;
  int64_t chunk_offset = s % chunk_size_;

  int64_t block_end_in_chunk = ((chunk_offset / block_size_) + 1) * block_size_;
  int64_t block_end = (chunk_indx * chunk_size_) + block_end_in_chunk;

  int64_t req_end = std::min(e, block_end);

  VLOG(12) << fmt::format(
      "{} NewReadRequest split: requested=[{}-{}), block_boundary={}, "
      "actual=[{}-{}), len={}",
      uuid_, s, e, block_end, s, req_end, (req_end - s));

  std::shared_ptr<ReadRequest> req = std::make_shared<ReadRequest>(
      ino_, chunk_indx, chunk_offset,
      FileRange{.offset = s, .len = (req_end - s)});

  req->state = ReadRequestState::kNew;
  req->status = Status::OK();
  req->access_sec = butil::monotonic_time_s();
  req->readers = 0;

  auto [it, inserted] = requests_.emplace(req->ReqId(), std::move(req));
  CHECK(inserted);
  ReadRequestSptr new_req = it->second;
  VLOG(9) << fmt::format("{} NewReadRequest req: {}", uuid_,
                         new_req->ToString());

  AllocateSlot(*new_req, *vfs_hub_->GetReadMemPool());
  return new_req;
}

// Reclaim unowned failed requests on the cleanup executor.
void FileReader::ScheduleReadRequestCleanup(ReadRequestSptr req) {
  AcquireRef();
  vfs_hub_->GetReadCleanupExecutor()->Execute([this, req]() {
    DeleteReadRequest(req);
    ReleaseRef();
  });
}

void FileReader::DeleteReadRequest(ReadRequestSptr req) {
  std::lock_guard<std::mutex> lock(mutex_);
  DeleteReadRequestUnlock(req);
}

// Caller holds mutex_; req->mutex is not required.
//
// The CHECK is sound because eligibility is stable once true: kInvalid has no
// outgoing transition, and readers can only rise under mutex_ (PrepareRequests
// registers the reference before the request first runs). A failure means that
// invariant was broken — an IncReader outside mutex_, or a request made
// runnable before its reference was registered.
//
// erase() stays idempotent on purpose: several paths reclaim on the same
// (kInvalid && readers == 0) condition — the scheduled async cleanup,
// CleanUpRequest, ShrinkMem, InvalidateRange, the foreground Read release,
// and the destructor. A synchronous path can erase the request between the
// async decision and this call, so finding it already gone is legitimate;
// assert eligibility, never the erase count.
void FileReader::DeleteReadRequestUnlock(ReadRequestSptr req) {
  VLOG(9) << fmt::format("{} DeleteReadRequest req: {}", uuid_,
                         req->ToString());
  CHECK(CanDeleteRequest(req)) << req->ToString() << " cannot be deleted";

  // The pool slot is released when req->buffer's IOBuf block refcount hits
  // zero (after the reply), which auto-updates the pool's OutstandingBytes.
  requests_.erase(req->ReqId());
}

void FileReader::OnReadRequestComplete(ContextSPtr ctx, ReadRequestSptr req,
                                       Status s) {
  std::unique_lock<std::mutex> lock(req->mutex);
  CHECK(req->state == kBusy || req->state == kRefresh);
  if (closing_.load(std::memory_order_acquire)) {
    s = Status::Abort("closing");
  } else if (req->state == kRefresh) {
    req->dst = {};
    // Returning a slot can wake another read. Drop it outside the slot lock.
    IOBuffer old = std::move(req->buffer);
    lock.unlock();
    old = IOBuffer();
    lock.lock();
    if (closing_.load(std::memory_order_acquire)) {
      s = Status::Abort("closing");
    } else if (AllocateSlot(*req, *vfs_hub_->GetReadMemPool())) {
      req->ToStateUnLock(kQueued, kReadDone);
      lock.unlock();
      RunReadRequest(std::move(ctx), req);
      return;
    } else {
      s = Status::OutOfMemory("read mempool exhausted on refresh");
    }
  }
  req->status = s;
  req->access_sec = butil::monotonic_time_s();
  req->ToStateUnLock(s.ok() ? kReady : kInvalid, kReadDone);
  auto waiters = std::move(req->waiters);
  bool cleanup = !s.ok() && req->readers == 0;
  lock.unlock();
  if (cleanup) ScheduleReadRequestCleanup(req);
  for (auto& wake : waiters) wake();
}

void FileReader::DoReadRequst(ContextSPtr ctx, ReadRequestSptr req) {
  {
    std::unique_lock<std::mutex> req_lock(req->mutex);
    VLOG(9) << fmt::format("{} DoReadRequst start req: {}", uuid_,
                           req->ToStringUnlock());
    CHECK(req->state == kNew || req->state == kStarting ||
          req->state == kQueued);
    req->ToStateUnLock(ReadRequestState::kBusy, TransitionReason::kReading);
  }

  if (closing_.load(std::memory_order_acquire)) {
    OnReadRequestComplete(ctx, req, Status::Abort("closing"));
    return;
  }

  // Report a transient allocation failure before starting storage I/O.
  if (req->dst.base == nullptr) {
    OnReadRequestComplete(ctx, req,
                          Status::OutOfMemory("read mempool exhausted"));
    return;
  }

  auto span =
      vfs_hub_->GetTraceManager()->StartSpan("FileReader::DoReadRequst");

  AcquireRef();

  auto reader = std::make_shared<ChunkReader>(vfs_hub_, fh_, req->req);
  reader->ReadAsync(SpanScope::GetContext(span, ctx), req->dst,
                    [this, reader, req, span, ctx](Status s) {
                      SpanScope::AddEvent(span, "Complete ReadAsync callback");
                      this->OnReadRequestComplete(ctx, req, s);
                      ReleaseRef();
                    });
}

int64_t FileReader::TotalMem() const {
  return static_cast<int64_t>(vfs_hub_->GetReadMemPool()->TotalSize());
}

// Bytes currently held by live read requests (the pool is the accountant now;
// ReadBufferManager is gone). Equals the sum of in-flight request slots.
int64_t FileReader::UsedMem() const {
  return vfs_hub_->GetReadMemPool()->OutstandingBytes();
}

double FileReader::UsedRatio() const {
  return vfs_hub_->GetReadMemPool()->UsageRatio();
}

bool FileReader::IsProtectedReq(const ReadRequestSptr& req) const {
  if (policy_->level == 0) {
    VLOG(12) << fmt::format(
        "{} IsProtectedReq check req {} policy: {}, not protected due to "
        "policy level 0",
        uuid_, req->ToStringUnlock(), policy_->ToString());
    return false;
  }

  int64_t readahead = policy_->ReadaheadSize();
  int64_t bt = std::max(readahead / 8, (int64_t)block_size_);

  int64_t s = policy_->last_offset >= bt ? policy_->last_offset - bt : 0;
  int64_t e = policy_->last_offset + readahead;

  VLOG(9) << fmt::format(
      "{} IsProtectedReq check req {} policy: {}, range: [{}-{})", uuid_,
      req->ToStringUnlock(), policy_->ToString(), s, e);

  if (s >= e) {
    return false;
  }

  FileRange frange{.offset = s, .len = e - s};
  if (req->Overlaps(frange)) {
    return true;
  }

  return false;
};

void FileReader::MakeReadahead(ContextSPtr ctx, const FileRange& frange,
                               std::vector<ReadRequestSptr>& submit) {
  auto span = vfs_hub_->GetTraceManager()->StartChildSpanFromContext(
      "FileReader::MakeReadahead", ctx);
  VLOG(9) << fmt::format("{} MakeReadahead, input frange: {}", uuid_,
                         frange.ToString());
  CHECK_GT(frange.len, 0);

  // Readahead is speculative: suppress it once pool usage is above the
  // readahead watermark so the foreground reads keep their headroom.
  if (UsedRatio() > FLAGS_vfs_read_mempool_readahead_watermark) {
    vfs_read_readahead_suppressed_num << 1;
    LOG(INFO) << fmt::format(
        "{} MakeReadahead skipped, pool usage ratio {} > {}", uuid_,
        UsedRatio(), FLAGS_vfs_read_mempool_readahead_watermark);
    return;
  }

  FileRange ahead = frange;

  for (auto it = requests_.rbegin(); it != requests_.rend(); ++it) {
    int64_t req_id = it->first;
    ReadRequest* req = it->second.get();

    std::unique_lock<std::mutex> req_lock(req->mutex);

    VLOG(9) << fmt::format("{} MakeReadahead check req: {} for frange: {}",
                           uuid_, req->ToStringUnlock(), ahead.ToString());

    if (req->state == ReadRequestState::kInvalid) {
      continue;
    }

    if (req->req.frange.offset <= ahead.offset &&
        req->req.frange.End() > ahead.offset) {
      if (req->req.frange.End() < ahead.End()) {
        // ahead:              |--------|
        // or existing req:  |---|
        // NOTE: sequence is important here
        ahead.len = ahead.End() - req->req.frange.End();
        ahead.offset = req->req.frange.End();
      } else {
        // ahead:              |--------|
        // existing req:     |------------|
        ahead.len = 0;
        break;
      }
    } else {
      // has overlap
      // ahead:              |--------|
      // or existing req:       |---|

      // ahead:              |--------|
      // or existing req:            |----|
      // has overlap
      if (!(ahead.offset >= req->req.frange.End() ||
            ahead.End() <= req->req.frange.offset)) {
        ahead.len = 0;
        break;
      }

      // others cases, no overlap ,readahead frange
      // ahead:              |--------|
      // or existing req:|-|

      // ahead:              |--------|
      // or existing req:                 |-|
    }
  };

  VLOG(9) << fmt::format("{} MakeReadahead: final_ahead: {}, origin_ahead: {}",
                         uuid_, ahead.ToString(), frange.ToString());

  if (ahead.len > 0) {
    int64_t s = ahead.offset;
    int64_t e = ahead.End();

    while (s < e) {
      VLOG(9) << fmt::format(
          "{} MakeReadahead create new req for range [{},{}), len: {}", uuid_,
          s, e, (e - s));
      auto req = NewReadRequest(s, e);
      req->state = kQueued;
      submit.push_back(req);

      s = req->req.frange.End();
    }
  }
}

void FileReader::CheckReadahead(ContextSPtr ctx, const FileRange& frange,
                                int64_t flen,
                                std::vector<ReadRequestSptr>& submit) {
  auto span = vfs_hub_->GetTraceManager()->StartChildSpanFromContext(
      "FileReader::CheckReadahead", ctx);

  VLOG(9) << fmt::format("{} CheckReadahead frange: {} policy: {}, flen: {}",
                         uuid_, frange.ToString(), policy_->ToString(), flen);
  CHECK_GT(flen, frange.offset);

  int64_t read_buffer_used = UsedMem();
  int64_t max_read_buffer_size = TotalMem();
  policy_->UpdateOnRead(frange, read_buffer_used, max_read_buffer_size);

  if (policy_->level > 0) {
    int64_t s = frange.End();
    int64_t ahead_size = policy_->ReadaheadSize();
    FileRange ahead = {.offset = s, .len = ahead_size};

    if (ahead.End() > flen) {
      ahead.len = flen - ahead.offset;
    }

    VLOG(9) << fmt::format(
        "{} CheckReadahead try make readahead: {} for frange: {}, flen: {}, "
        "cal_ahead_size: {}, policy: {}",
        uuid_, ahead.ToString(), frange.ToString(), flen, ahead_size,
        policy_->ToString());

    if (ahead.len > 0) {
      MakeReadahead(SpanScope::GetContext(span, ctx), ahead, submit);
    }
  }

  policy_->last_offset = frange.End();
}

std::vector<int64_t> FileReader::SplitRange(ContextSPtr ctx,
                                            const FileRange& frange) {
  auto span = vfs_hub_->GetTraceManager()->StartChildSpanFromContext(
      "FileReader::SplitRange", ctx);

  std::vector<int64_t> ranges;
  ranges.push_back(frange.offset);
  ranges.push_back(frange.End());

  auto contains = [&ranges](uint64_t point) -> bool {
    return boost::range::find(ranges, point) != ranges.end();
  };

  for (const auto& [uuid, req] : requests_) {
    // state is written by completion threads under req->mutex only; an
    // unlocked read here is a data race even though mutex_ is held.
    std::unique_lock<std::mutex> req_lock(req->mutex);

    VLOG(9) << fmt::format("{} SplitRange check req: {} for frange: {}", uuid_,
                           req->ToStringUnlock(), frange.ToString());

    if (req->state == ReadRequestState::kInvalid) {
      continue;
    }

    if (frange.Contains(req->req.frange.offset) &&
        !contains(req->req.frange.offset)) {
      ranges.push_back(req->req.frange.offset);
    }

    uint64_t req_end = req->req.frange.End();
    if (frange.Contains(req_end) && !contains(req_end)) {
      ranges.push_back(req_end);
    }
  }

  boost::range::sort(ranges);
  return ranges;
};

std::vector<PartialReadRequest> FileReader::PrepareRequests(
    ContextSPtr ctx, const std::vector<int64_t>& ranges,
    std::vector<ReadRequestSptr>& submit) {
  auto span = vfs_hub_->GetTraceManager()->StartChildSpanFromContext(
      "FileReader::PrepareRequests", ctx);
  std::vector<PartialReadRequest> read_reqs;

  int64_t edges = ranges.size();
  for (int64_t i = 0; i < edges - 1; ++i) {
    CHECK(ranges[i] < ranges[i + 1])
        << " invalid range edges: " << ranges[i] << " >= " << ranges[i + 1];
    bool added = false;
    int64_t s = ranges[i];
    int64_t e = ranges[i + 1];

    for (const auto& [uuid, req] : requests_) {
      std::unique_lock<std::mutex> req_lock(req->mutex);

      VLOG(9) << fmt::format(
          "{} PrepareRequests check req: {} for range [{}-{}))", uuid_,
          req->ToStringUnlock(), s, e);

      if (req->state == ReadRequestState::kInvalid) {
        continue;
      }

      if (req->req.frange.offset <= s && req->req.frange.End() >= e) {
        read_reqs.emplace_back(PartialReadRequest{
            .req = req, .offset = s - req->req.frange.offset, .len = e - s});
        req->access_sec = butil::monotonic_time_s();
        req->IncReaderUnlock();
        added = true;

        VLOG(9) << fmt::format(
            "{} PrepareRequests reuse existing req: {} for range [{}-{}), "
            "len: {}",
            uuid_, req->UUID(), s, e, (e - s));
        break;
      }
    }  // end for

    if (!added) {
      while (s < e) {
        VLOG(9) << fmt::format(
            "{} PrepareRequests create new req for range [{}-{}), len: {}",
            uuid_, s, e, (e - s));
        auto req = NewReadRequest(s, e);

        read_reqs.emplace_back(PartialReadRequest{
            .req = req, .offset = 0, .len = req->req.frange.len});
        req->IncReader();
        req->state = kStarting;
        submit.push_back(req);
        s = req->req.frange.End();
      }
    }
  }

  return read_reqs;
};

void FileReader::ReclaimIdleLocked(const FileRange& keep,
                                   std::vector<ReadRequestSptr>& retired) {
  for (const auto& [id, req] : requests_) {
    std::lock_guard<std::mutex> lock(req->mutex);
    if (req->readers > 0 || keep.Overlaps(req->req.frange)) continue;
    if (req->state == kReady) {
      req->ToStateUnLock(kInvalid, TransitionReason::kCleanUp);
    }
    if (req->state == kInvalid) retired.push_back(req);
  }
  for (const auto& req : retired) DeleteReadRequestUnlock(req);
}

void FileReader::CleanUpRequest(ContextSPtr ctx, const FileRange& frange,
                                std::vector<ReadRequestSptr>& to_delete) {
  auto span = vfs_hub_->GetTraceManager()->StartChildSpanFromContext(
      "FileReader::CleanUpRequest", ctx);

  const uint64_t now = butil::monotonic_time_s();
  if (requests_.size() <= kMaxReadRequests && now == last_cleanup_sec_) return;
  last_cleanup_sec_ = now;
  size_t req_num = requests_.size();

  auto can_remove = [&req_num, now, this](const ReadRequestSptr& req) -> bool {
    if (req->access_sec + kReqValidityTimeoutS < now) {
      VLOG(12) << fmt::format(
          "{} CleanUpRequest remove timeout req: {} req_num: {}", uuid_,
          req->ToStringUnlock(), req_num);
      return true;
    }

    if (req_num > kMaxReadRequests && !IsProtectedReq(req)) {
      VLOG(12) << fmt::format(
          "{} CleanUpRequest remove useless req: {} req_num: {}", uuid_,
          req->ToStringUnlock(), req_num);
      return true;
    }

    return false;
  };

  // TODO: if req.offset ia large than the file
  // length, can delete directly
  auto should_delete = [&](const ReadRequestSptr& req) -> bool {
    std::unique_lock<std::mutex> req_lock(req->mutex);

    if (req->state == ReadRequestState::kInvalid) {
      // when invalid, if no one holds ref, can delete directly
      // if some one holds ref, it's holder's responsibility to clean up later
      return req->readers == 0;
    }

    if (frange.Overlaps(req->req.frange)) {
      return false;
    }

    if (!can_remove(req)) {
      return false;
    }

    if (req->state == ReadRequestState::kReady && req->readers == 0) {
      req->ToStateUnLock(ReadRequestState::kInvalid,
                         TransitionReason::kCleanUp);
      return true;
    }

    return false;
  };

  for (auto& [req_id, req] : requests_) {
    VLOG(9) << fmt::format("{} CleanUpRequest check req: {}", uuid_,
                           req->ToString());
    if (should_delete(req)) {
      to_delete.push_back(req);
      req_num--;
    }
  }

  for (const auto& req : to_delete) {
    DeleteReadRequestUnlock(req);
  }
}

void FileReader::CheckPrefetch(ContextSPtr ctx, const Attr& attr,
                               const FileRange& frange) {
  auto span = vfs_hub_->GetTraceManager()->StartChildSpanFromContext(
      "FileReader::CheckPrefetch", ctx);

  uint64_t time_now = butil::monotonic_time_s();
  bool trigger_warmup = false;
  if (FLAGS_vfs_intime_warmup_enable) {
    // Concurrent reads reach here without mutex_, so checking and advancing
    // the two watermarks must be one atomic step or racing readers all pass
    // the threshold and double-submit. An mtime regression (clock fix,
    // cross-node drift, truncate-recreate) means changed content, so it
    // triggers explicitly instead of via unsigned-subtraction wraparound.
    std::lock_guard<std::mutex> lk(intime_warmup_mutex_);
    if ((time_now - last_intime_warmup_trigger_) >
            FLAGS_vfs_warmup_trigger_restart_interval_secs ||
        attr.mtime < last_intime_warmup_mtime_ ||
        (attr.mtime - last_intime_warmup_mtime_) >
            FLAGS_vfs_warmup_mtime_restart_interval_secs) {
      last_intime_warmup_trigger_ = time_now;
      last_intime_warmup_mtime_ = attr.mtime;
      trigger_warmup = true;
    }
  }

  if (trigger_warmup) {
    LOG(INFO) << fmt::format("{} Trigger intime warmup", uuid_);
    vfs_hub_->GetWarmupManager()->SubmitTask(WarmupTaskContext{ino_});
  }

  // Prefetch blocks if enabled
  if (FLAGS_vfs_prefetch_blocks > 0 &&
      vfs_hub_->GetBlockStore()->EnableCache()) {
    CHECK(frange.offset >= 0);
    vfs_hub_->GetPrefetchManager()->SubmitTask(
        PrefetchContext{ino_, frange.offset, static_cast<int64_t>(attr.length),
                        FLAGS_vfs_prefetch_blocks});
  }
}

void FileReader::ReleasePartialRequests(
    const std::vector<PartialReadRequest>& parts) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& part : parts) {
    part.req->DecReader();
    if (!part.req->detached && CanDeleteRequest(part.req))
      DeleteReadRequestUnlock(part.req);
  }
}

// mutex_ excludes invalidation across the entire snapshot. IOBuffer copies
// own the backing slot after this lock is released.
bool FileReader::AppendReady(const FileRange& range, IOBuffer* buffer) {
  IOBuffer snapshot;
  auto offset = range.offset;
  while (offset < range.End()) {
    bool found = false;
    for (const auto& [id, req] : requests_) {
      const auto& slot = req->req.frange;
      if (offset < slot.offset || offset >= slot.End()) continue;
      std::lock_guard<std::mutex> lock(req->mutex);
      if (req->state != kReady) continue;
      auto len = std::min(slot.End(), range.End()) - offset;
      CHECK_EQ(req->buffer.AppendTo(&snapshot, len, offset - slot.offset), len);
      req->access_sec = butil::monotonic_time_s();
      offset += len;
      found = true;
      break;
    }
    if (!found) return false;
  }
  buffer->Append(&snapshot);
  return true;
}

Status FileReader::Read(ContextSPtr ctx, DataBuffer* data_buffer, int64_t size,
                        int64_t offset, uint64_t* out_rsize) {
  // Keep the bounded legacy SDK wait available during rollout.
  if (!FLAGS_vfs_read_waiter_v2) {
    for (int ms = 0;
         ms < 2000 && !closing_.load() &&
         UsedRatio() > FLAGS_vfs_read_mempool_backpressure_watermark;
         ms += 10) {
      usleep(10000);
    }
  }
  std::promise<Status> done;
  auto result = done.get_future();
  ReadAsync(ctx, data_buffer, size, offset, nullptr, [&](Status s, uint64_t n) {
    *out_rsize = n;
    done.set_value(std::move(s));
  });
  return result.get();
}

Status FileReader::GetAttr(ContextSPtr ctx, Attr* attr) {
  auto span = vfs_hub_->GetTraceManager()->StartChildSpanFromContext(
      "FileWriter::GetAttr", ctx);

  // GetAttr changes inner_req and may set reason. Keep those fields private
  // to this metadata lookup while preserving the caller's request identity.
  auto span_ctx = !span && ctx ? std::make_shared<Context>(*ctx)
                               : SpanScope::GetContext(span);
  span_ctx->inner_req = true;
  Status s = vfs_hub_->GetMetaSystem()->GetAttr(span_ctx, ino_, attr);
  if (!s.ok()) {
    LOG(WARNING) << fmt::format("{} GetAttr failed, status: {}", uuid_,
                                s.ToString());
  }

  return s;
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
