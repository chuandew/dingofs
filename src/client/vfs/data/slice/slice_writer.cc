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

#include "client/vfs/data/slice/slice_writer.h"

#include <absl/container/inlined_vector.h>
#include <butil/iobuf.h>
#include <butil/time.h>
#include <fmt/format.h>
#include <gflags/gflags.h>
#include <glog/logging.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/completion_lane.h"
#include "client/vfs/common/helper.h"
#include "client/vfs/hub/vfs_hub.h"
#include "client/vfs/vfs_meta.h"
#include "common/callback.h"
#include "common/status.h"
#include "utils/scoped_cleanup.h"

namespace dingofs {
namespace client {
namespace vfs {

BlockData* SliceWriter::FindBlockDataUnlocked(uint32_t block_index) {
  auto iter = block_datas_.find(block_index);
  if (iter == block_datas_.end()) {
    return nullptr;
  }
  VLOG(4) << fmt::format(
      "{} Found existing block data for block index: {}, block: {}", UUID(),
      block_index, iter->second->ToString());
  return iter->second.get();
}

BlockData* SliceWriter::CreateBlockDataUnlocked(uint32_t block_index,
                                                int32_t block_offset) {
  auto [new_iter, inserted] = block_datas_.emplace(
      block_index, std::make_unique<BlockData>(context_, vfs_hub_,
                                               vfs_hub_->GetWriteMemPool(),
                                               block_index, block_offset));
  CHECK(inserted) << fmt::format(
      "{} CreateBlockDataUnlocked on existing block index: {}", UUID(),
      block_index);

  VLOG(4) << fmt::format(
      "{} Creating new block data for block index: {}, block: {}", UUID(),
      block_index, new_iter->second->ToString());

  return new_iter->second.get();
}

// --- slice_id async pre-allocation ---

bool SliceWriter::TryPrepareSliceIdLocal() {
  uint64_t sid = 0;
  if (!vfs_hub_->GetMetaSystem()->TryNewSliceIdLocal(&sid)) return false;
  CHECK_GT(sid, 0);
  PublishSliceId(sid);
  return true;
}

void SliceWriter::StartPrepareSliceId() {
  if (SliceId() != 0) return;
  if (TryPrepareSliceIdLocal()) return;

  auto weak = weak_from_this();
  CHECK(!weak.expired()) << UUID() << " must be owned by shared_ptr";
  auto* lane = vfs_hub_->GetBlockingLane();
  if (lane) {
    // Refills serialize in IdCache. Leave two workers for foreground I/O.
    const uint32_t limit = lane->NumThreads() <= 2 ? 0u : 1u;
    if (!vfs_hub_->TryAcquirePrepareSliceIdSlot(limit)) return;
  }

  auto task = [weak = std::move(weak), meta = vfs_hub_->GetMetaSystem(),
               trace_manager = vfs_hub_->GetTraceManager(), ino = context_.ino,
               uuid = UUID()] {
    {
      auto self = weak.lock();
      if (!self || self->SliceId() != 0) return;
    }
    auto span = trace_manager->StartSpan("SliceWriter::PrepareSliceId");
    auto ctx = SpanScope::GetContext(span);
    uint64_t slice_id = 0;
    Status s = meta->NewSliceId(ctx, ino, &slice_id);

    VLOG(2) << fmt::format("{} PrepareSliceId status={}", uuid, s.ToString());
    if (!s.ok()) {
      LOG(WARNING) << fmt::format(
          "{} PrepareSliceId failed: {}, DoFlush will retry synchronously",
          uuid, s.ToString());
      return;
    }

    CHECK_GT(slice_id, 0);
    if (auto self = weak.lock()) {
      if (!self->PublishSliceId(slice_id)) {
        LOG(INFO) << fmt::format(
            "{} PrepareSliceId raced DoFlush fallback, abandoning id {} "
            "(winner {})",
            uuid, slice_id, self->SliceId());
      }
    } else {
      LOG(INFO) << fmt::format(
          "{} PrepareSliceId finished after writer destroyed, abandoning id "
          "{}",
          uuid, slice_id);
    }
  };

  if (!lane) {
    vfs_hub_->GetWriteBackgroundExecutor()->Execute(std::move(task));
    return;
  }

  if (!lane->PostIoProducer([hub = vfs_hub_, task = std::move(task)] {
        SCOPED_CLEANUP({ hub->ReleasePrepareSliceIdSlot(); });
        task();
      })) {
    vfs_hub_->ReleasePrepareSliceIdSlot();
    VLOG(2) << UUID() << " PrepareSliceId rejected, deferring to DoFlush";
  }
}

// --- Write with streaming upload ---

Status SliceWriter::Write(ContextSPtr ctx, const char* buf, int32_t size,
                          int32_t chunk_offset, WriteCredit* credit) {
  std::vector<PendingBlockUpload> uploads;
  DINGOFS_RETURN_NOT_OK(
      Write(std::move(ctx), buf, size, chunk_offset, credit, &uploads));
  for (auto& upload : uploads) SubmitBlockUpload(vfs_hub_, std::move(upload));
  return Status::OK();
}

Status SliceWriter::Write(ContextSPtr ctx, const char* buf, int32_t size,
                          int32_t chunk_offset, WriteCredit* credit,
                          std::vector<PendingBlockUpload>* out_uploads) {
  auto span = vfs_hub_->GetTraceManager()->StartChildSpanFromContext(
      "SliceWriter::Write", ctx);

  int32_t end_in_chunk = chunk_offset + size;

  VLOG(4) << fmt::format("{} Start writing chunk_range: [{}-{}] len: {}",
                         UUID(), chunk_offset, end_in_chunk, size);

  CHECK_GT(size, 0);
  int32_t block_size = context_.block_size;
  int32_t slice_internal_offset = chunk_offset - chunk_offset_;
  uint32_t block_index = slice_internal_offset / block_size;
  int32_t block_offset = slice_internal_offset % block_size;

  std::lock_guard<std::mutex> lock(write_flush_mutex_);
  CHECK_EQ(chunk_offset, chunk_offset_ + len_) << ToStringUnlocked();
  CHECK(!flush_requested_) << fmt::format(
      "{} Write called after FlushAsync closed the write epoch", UUID());
  ctx = SpanScope::GetContext(span, ctx);
  CHECK_NOTNULL(credit);
  const auto new_block_pages = [page_size = context_.page_size](
                                   int32_t n, int32_t offset) {
    return (static_cast<size_t>(offset % page_size) + n + page_size - 1) /
           page_size;
  };
  if (size <= block_size - block_offset) {
    auto* block = FindBlockDataUnlocked(block_index);
    if (block) {
      DINGOFS_RETURN_NOT_OK(block->ReservePages(size, block_offset, credit));
    } else {
      const size_t need = new_block_pages(size, block_offset);
      CHECK_GT(need, 0);
      absl::InlinedVector<char*, 64> allocated(need);
      DINGOFS_RETURN_NOT_OK(vfs_hub_->GetWriteMemPool()->Allocate(
          credit, allocated.data(), need));
      block = CreateBlockDataUnlocked(block_index, block_offset);
      block->AttachPages(size, block_offset, allocated.data(), need);
    }
    block->ApplyWrite(ctx, buf, size, block_offset);
  } else {
    struct BlockSpan {
      uint32_t index;
      int32_t offset;
      const char* buf;
      int32_t size;
      BlockData* block;
      size_t missing;
    };
    absl::InlinedVector<BlockSpan, 16> spans;
    size_t total_missing = 0;
    for (int32_t remaining = size; remaining > 0; ++block_index) {
      const int32_t n = std::min(remaining, block_size - block_offset);
      auto* block = FindBlockDataUnlocked(block_index);
      const size_t missing = block ? block->CountMissingPages(n, block_offset)
                                   : new_block_pages(n, block_offset);
      spans.push_back({block_index, block_offset, buf, n, block, missing});
      total_missing += missing;
      remaining -= n;
      buf += n;
      block_offset = 0;
    }

    // Allocate the entire write before changing any existing block.
    absl::InlinedVector<char*, 64> allocated(total_missing);
    if (total_missing > 0) {
      DINGOFS_RETURN_NOT_OK(vfs_hub_->GetWriteMemPool()->Allocate(
          credit, allocated.data(), total_missing));
    }
    char** cursor = allocated.data();
    for (auto& block_span : spans) {
      if (!block_span.block)
        block_span.block =
            CreateBlockDataUnlocked(block_span.index, block_span.offset);
      if (block_span.missing > 0) {
        block_span.block->AttachPages(block_span.size, block_span.offset,
                                      cursor, block_span.missing);
        cursor += block_span.missing;
      }
      block_span.block->ApplyWrite(ctx, block_span.buf, block_span.size,
                                   block_span.offset);
    }
  }

  len_ += size;
  if (len_ >= block_size) FlushUpTo(ctx, len_, out_uploads);
  return Status::OK();
}

void SliceWriter::FlushReadyBlocks(
    const ContextSPtr& ctx, std::vector<PendingBlockUpload>* out_uploads) {
  CHECK_NOTNULL(out_uploads);
  std::lock_guard<std::mutex> lock(write_flush_mutex_);
  CHECK(!flush_requested_);
  if (len_ >= context_.block_size) FlushUpTo(ctx, len_, out_uploads);
}

// --- FlushUpTo: upload all blocks with end <= written_len ---

void SliceWriter::FlushUpTo(const ContextSPtr& ctx, int32_t written_len,
                            std::vector<PendingBlockUpload>* out_uploads) {
  uint64_t sid = SliceId();
  if (sid == 0 && TryPrepareSliceIdLocal()) {
    sid = SliceId();
  }
  if (sid == 0) {
    VLOG(2) << fmt::format(
        "{} FlushUpTo skipped: slice_id not ready (pending or alloc failed)",
        UUID());
    return;
  }

  int32_t block_size = context_.block_size;
  uint32_t blocks_registered = 0;

  for (auto it = block_datas_.begin(); it != block_datas_.end();) {
    int32_t end = (it->first + 1) * block_size;
    if (end <= written_len) {
      flush_barrier_->TrackStreamingUpload(FlushBarrier::BlockInfo{
          .index = it->first,
          .size = static_cast<uint32_t>(it->second->Len()),
          .start_us = static_cast<uint64_t>(butil::cpuwide_time_us())});
      out_uploads->push_back(
          {flush_barrier_, ctx, sid, it->first, std::move(it->second)});

      it = block_datas_.erase(it);
      ++blocks_registered;
    } else {
      ++it;
    }
  }

  if (blocks_registered > 0) {
    VLOG(2) << fmt::format(
        "{} FlushUpTo registered={}, remaining={}, written_len={}", UUID(),
        blocks_registered, block_datas_.size(), written_len);
  }
}

// --- Async block upload ---

void SliceWriter::SubmitBlockUpload(VFSHub* hub, PendingBlockUpload upload) {
  auto span =
      hub->GetTraceManager()->StartSpan("SliceWriter::SubmitBlockUpload");
  const auto& context = upload.block_data->GetSliceContext();
  const Ino ino = context.ino;
  BlockKey key(upload.slice_id, upload.block_index, upload.block_data->Len());
  PutReq req;
  req.handle = BlockHandle(context.fs_id, key);
  req.data = upload.block_data->ToIOBuffer();
  req.write_back = FLAGS_vfs_data_writeback ||
                   hub->GetFileSuffixWatcher()->ShouldWriteback(ino);

  auto* store = hub->GetBlockStore();
  const bool poller_sensitive = store->GetCallbackDomain() ==
                                blockaccess::CallbackDomain::kPollerSensitive;
  auto on_done = [hub, poller_sensitive, ino, span,
                  barrier = std::move(upload.barrier),
                  data = upload.block_data.release(), key](Status s) mutable {
    // A trace exporter can lock. End poller spans on the completion worker.
    if (!poller_sensitive) SpanScope::End(span);
    auto finish = [poller_span = poller_sensitive ? std::move(span) : nullptr,
                   barrier = std::move(barrier), data, key,
                   s = std::move(s)]() mutable {
      SpanScope::End(poller_span);
      HandleUploadCompletion(std::move(barrier), data, key, std::move(s));
    };
    if (poller_sensitive) {
      std::function<void()> run = std::move(finish);
      auto* lane = hub->GetCompletionLane();
      if (lane && lane->Post(ino, run)) return;
      return run();
    } else if (!FLAGS_vfs_inline_completion) {
      hub->GetCBExecutor()->Execute(std::move(finish));
      return;
    }
    finish();
  };
  store->PutAsync(SpanScope::GetContext(span, upload.ctx), std::move(req),
                  std::move(on_done));
}

void SliceWriter::HandleUploadCompletion(std::shared_ptr<FlushBarrier> barrier,
                                         BlockData* block_data,
                                         const BlockKey& key, Status status) {
  std::unique_ptr<BlockData> owner(block_data);
  const auto& context = owner->GetSliceContext();

  if (!status.ok()) {
    LOG(WARNING) << fmt::format(
        "slice_data-{} Block upload key={}, index={} failed: {}",
        context.UUID(), key.StoreKey(), key.index, status.ToString());
  } else {
    VLOG(4) << fmt::format(
        "slice_data-{} Block upload key={}, index={} succeeded", context.UUID(),
        key.StoreKey(), key.index);
  }

  owner.reset();
  barrier->FinishUpload(key.index, status);
}

// --- FlushAsync / DoFlush ---

void SliceWriter::FlushAsync(StatusCallback cb, ExecHint hint) {
  VLOG(4) << fmt::format("{} FlushAsync Start", UUID());

  {
    std::lock_guard<std::mutex> lg(write_flush_mutex_);
    CHECK(!flush_requested_) << fmt::format(
        "{} FlushAsync already requested, unexpected state", UUID());
    flush_requested_ = true;
  }

  auto self = shared_from_this();
  if (hint == ExecHint::kInlineSubmit && FLAGS_vfs_inline_submit) {
    // An empty ID cache may require an RPC even with preallocation in flight.
    if (SliceId() == 0 && !TryPrepareSliceIdLocal()) {
      auto* lane = vfs_hub_->GetBlockingLane();
      if (lane && !lane->IsOnBlockingLane()) {
        std::function<void()> flush_task = [self, cb]() mutable {
          self->DoFlush(std::move(cb));
        };
        switch (lane->TryPostIoProducer(flush_task)) {
          case BlockingLane::PostResult::kAccepted:
            return;
          case BlockingLane::PostResult::kQueueFull:
            if (auto* executor = vfs_hub_->GetFlushExecutor();
                executor && executor->TryExecute(std::move(flush_task))) {
              return;
            }
            [[fallthrough]];
          case BlockingLane::PostResult::kStopping:
            flush_task = nullptr;
            flush_barrier_->AbortFlush(
                Status::Abort("metadata lane unavailable"),
                MakeFlushCompletion(std::move(cb)));
            return;
        }
      }
    }
    self->DoFlush(std::move(cb));
    return;
  }
  vfs_hub_->GetFlushExecutor()->Execute(
      [self = std::move(self), cb = std::move(cb)]() mutable {
        self->DoFlush(std::move(cb));
      });
}

StatusCallback SliceWriter::MakeFlushCompletion(StatusCallback cb) {
  auto deliver = [weak = weak_from_this(), cb = std::move(cb)](Status status) {
    if (auto self = weak.lock()) {
      self->flush_completed_.store(true, std::memory_order_release);
    }
    cb(std::move(status));
  };
  if (FLAGS_vfs_inline_completion ||
      vfs_hub_->GetBlockStore()->GetCallbackDomain() ==
          blockaccess::CallbackDomain::kPollerSensitive) {
    return deliver;
  }
  return [cb_executor = vfs_hub_->GetCBExecutor(), uuid = UUID(),
          deliver = std::move(deliver)](Status status) mutable {
    cb_executor->Execute([uuid = std::move(uuid), deliver = std::move(deliver),
                          status = std::move(status)]() mutable {
      VLOG(4) << fmt::format("{} CompleteFlush status: {}", uuid,
                             status.ToString());
      deliver(std::move(status));
    });
  };
}

Status SliceWriter::GetOrAllocateSliceId(ContextSPtr ctx, uint64_t* slice_id) {
  *slice_id = SliceId();
  if (*slice_id != 0) {
    return Status::OK();
  }

  VLOG(2) << fmt::format(
      "{} DoFlush: prepared slice id not ready, allocating synchronously",
      UUID());
  auto* meta = vfs_hub_->GetMetaSystem();
  if (!meta->TryNewSliceIdLocal(slice_id)) {
    Status s = meta->NewSliceId(ctx, context_.ino, slice_id);
    if (!s.ok()) {
      *slice_id = SliceId();
      if (*slice_id != 0) return Status::OK();
      return s;
    }
  }
  CHECK_GT(*slice_id, 0);

  // The asynchronous preparation may publish between the initial read and
  // this allocation. Keep the first published id and abandon the other one.
  if (!PublishSliceId(*slice_id)) {
    uint64_t winner = SliceId();
    // INFO on purpose: see the matching abandon log in PrepareSliceId.
    LOG(INFO) << fmt::format(
        "{} DoFlush fallback raced PrepareSliceId, abandoning id {} "
        "(winner {})",
        UUID(), *slice_id, winner);
    *slice_id = winner;
  }
  return Status::OK();
}

std::map<uint32_t, BlockDataUPtr> SliceWriter::TakeRemainingBlocks() {
  std::lock_guard<std::mutex> lock(write_flush_mutex_);
  return std::move(block_datas_);
}

std::vector<FlushBarrier::BlockInfo> SliceWriter::DescribeUploads(
    const std::map<uint32_t, BlockDataUPtr>& blocks) {
  std::vector<FlushBarrier::BlockInfo> uploads;
  uploads.reserve(blocks.size());
  for (const auto& [index, block_data] : blocks) {
    uploads.push_back(FlushBarrier::BlockInfo{
        .index = index,
        .size = static_cast<uint32_t>(block_data->Len()),
        .start_us = static_cast<uint64_t>(butil::cpuwide_time_us())});
  }
  return uploads;
}

void SliceWriter::SubmitUploads(const ContextSPtr& ctx, uint64_t slice_id,
                                std::map<uint32_t, BlockDataUPtr> blocks) {
  for (auto& [index, block_data] : blocks) {
    SubmitBlockUpload(vfs_hub_, {flush_barrier_, ctx, slice_id, index,
                                 std::move(block_data)});
  }
}

void SliceWriter::DoFlush(StatusCallback cb) {
  auto span = vfs_hub_->GetTraceManager()->StartSpan("SliceWriter::DoFlush");
  auto ctx = SpanScope::GetContext(span);
  uint64_t start_us = butil::cpuwide_time_us();

  VLOG(2) << fmt::format("{} DoFlush start", UUID());

  StatusCallback done = MakeFlushCompletion(std::move(cb));

  // === Step 1: Check existing upload errors (fast fail) ===
  Status existing_error = flush_barrier_->FirstError();
  if (!existing_error.ok()) {
    LOG(WARNING) << fmt::format("{} DoFlush early fail: {}", UUID(),
                                existing_error.ToString());
    flush_barrier_->AbortFlush(existing_error, std::move(done));
    return;
  }

  // === Step 2: Ensure slice_id ===
  uint64_t sid = 0;
  Status id_status = GetOrAllocateSliceId(ctx, &sid);
  if (!id_status.ok()) {
    LOG(ERROR) << fmt::format("{} DoFlush NewSliceId failed: {}", UUID(),
                              id_status.ToString());
    flush_barrier_->AbortFlush(id_status, std::move(done));
    return;
  }

  // === Step 3: Take remaining blocks (partial + any not yet streamed) ===
  auto remaining = TakeRemainingBlocks();

  VLOG(2) << fmt::format(
      "{} DoFlush merging remaining={}, streaming_inflight={}", UUID(),
      remaining.size(), flush_barrier_->Inflight());

  auto remaining_uploads = DescribeUploads(remaining);

  // === Step 4: Atomically register every final upload. ===
  if (!flush_barrier_->RegisterFinalUploads(remaining_uploads,
                                            std::move(done))) {
    return;
  }

  // === Step 5: Submit remaining blocks without waiting for streaming. ===
  SubmitUploads(ctx, sid, std::move(remaining));

  VLOG(2) << fmt::format("{} DoFlush submitted remaining={}, elapsed_us={}",
                         UUID(), remaining_uploads.size(),
                         butil::cpuwide_time_us() - start_us);
}

Slice SliceWriter::GetCommitSlice() {
  int32_t len = 0;
  {
    std::lock_guard<std::mutex> lg(write_flush_mutex_);
    len = len_;
  }

  uint64_t sid = SliceId();
  // Caller (ChunkFlushTask) must only call this after a successful flush,
  // at which point either PrepareSliceId or DoFlush's sync fallback has
  // published a valid id via CAS. A zero id here means contract violation.
  CHECK_GT(sid, 0) << fmt::format(
      "{} GetCommitSlice called before slice_id is published "
      "(flush not done or failed?)",
      UUID());

  Slice slice{
      .id = sid, .size = len, .off = 0, .len = len, .pos = chunk_offset_};

  VLOG(4) << fmt::format(
      "{} GetCommitSlices completed, slice: {}, slice_data: {}", UUID(),
      Slice2Str(slice), ToString());
  return slice;
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
