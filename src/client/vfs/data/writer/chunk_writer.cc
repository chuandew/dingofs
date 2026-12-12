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

#include "client/vfs/data/writer/chunk_writer.h"

#include <absl/container/inlined_vector.h>
#include <butil/compiler_specific.h>
#include <glog/logging.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#include "client/vfs/common/async_util.h"
#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/completion_lane.h"
#include "client/vfs/common/helper.h"
#include "client/vfs/data/reader/reader_registry.h"
#include "client/vfs/hub/vfs_hub.h"
#include "client/vfs/vfs_meta.h"
#include "common/callback.h"
#include "common/status.h"
#include "common/sync_point.h"
#include "utils/scoped_cleanup.h"

namespace dingofs {
namespace client {
namespace vfs {

namespace {
thread_local bool t_in_commit_callback = false;
}  // namespace

#define METHOD_NAME() ("ChunkWriter::" + std::string(__FUNCTION__))

// protected by mutex_
ChunkWriter::ChunkWriter(VFSHub* hub, uint64_t ino, uint64_t index)
    : hub_(hub),
      chunk_(hub->GetFsId(), ino, index, hub->GetChunkSize(),
             hub->GetBlockSize()),
      page_size_(hub->GetWriteMemPool()->GetPageSize()) {}

ChunkWriter::~ChunkWriter() {
  VLOG(12) << fmt::format("{} Destroy Chunk addr: {}", UUID(),
                          static_cast<const void*>(this));
  Stop();
  slices_.clear();
}

void ChunkWriter::Stop() {
  if (stopped_.load(std::memory_order_relaxed)) {
    return;
  }

  CHECK_EQ(WritersCount(), 0) << fmt::format(
      "{} Stop requires the caller to close the write entry "
      "and drain all FileWriter writes first",
      UUID());

  std::map<uint64_t, SliceWriterPtr> discarded;
  bool needs_flush;
  {
    std::lock_guard<std::mutex> sl(slice_mutex_);
    std::lock_guard<std::mutex> fl(flush_mutex_);
    if (!error_status_.ok()) {
      discarded.swap(slices_);
      slice_order_.clear();
      tail_index_.clear();
    }
    needs_flush = !slices_.empty();
  }
  discarded.clear();
  if (needs_flush) DoSyncFlush();

  {
    // Earlier flushes can still be in flight even when slices_ was empty.
    std::unique_lock<std::mutex> lg(flush_mutex_);
    flush_stopping_ = true;
    TEST_SYNC_POINT("ChunkWriter::Stop:before_wait_flush_queue");
    flush_empty_cv_.wait(lg, [this] { return flush_queue_.empty(); });
  }

  stopped_.store(true, std::memory_order_relaxed);
}

Status ChunkWriter::Write(ContextSPtr ctx, const char* buf, int32_t size,
                          int32_t chunk_offset, WriteCredit* credit) {
  CHECK_NOTNULL(credit);
  CHECK(!stopped_.load(std::memory_order_relaxed));
  auto span = hub_->GetTraceManager()->StartChildSpanFromContext(
      "ChunkWriter::Write", ctx);

  int64_t write_file_offset = chunk_.chunk_start + chunk_offset;
  ChunkWriteInfo info(SpanScope::GetContext(span, ctx), buf, size, chunk_offset,
                      write_file_offset, credit);
  Writer writer;
  writer.write_info = &info;

  VLOG(4) << fmt::format("{} BufferWrite Start writer: {}", UUID(),
                         writer.ToString());
  CHECK_GE(chunk_.chunk_end, info.end_file_offset);

  std::unique_lock<std::mutex> lock(writer_mutex_);
  writers_.push_back(&writer);
  writer.cv.wait(lock,
                 [&] { return writer.done || writers_.front() == &writer; });
  if (writer.done) return writer.status;

  Writer* last = writers_.back();
  bool has_full = false;
  std::vector<PendingBlockUpload> pending_uploads;
  auto write_one = [&](Writer* w) {
    w->status = GetErrorStatus();
    if (!w->status.ok()) return;
    const auto& info = *w->write_info;
    auto lookup = GetSliceUnlocked(info.chunk_offset, info.size);
    w->status =
        lookup.slice->Write(info.ctx, info.buf, info.size, info.chunk_offset,
                            info.credit, &pending_uploads);
    if (!w->status.ok()) {
      if (lookup.created) {
        CHECK_EQ(lookup.slice->Len(), 0);
        slices_.erase(lookup.slice->Seq());
      }
      return;
    }
    const int32_t new_end = info.end_chunk_offset;
    if (lookup.created) {
      const size_t new_idx = slice_order_.size();
      slice_order_.push_back(
          SliceMeta{info.chunk_offset, new_end, lookup.slice});
      tail_index_[new_end] = new_idx;
      if (info.size == chunk_.chunk_size) has_full = true;
    } else {
      auto& meta = slice_order_[lookup.order_idx];
      auto it = tail_index_.find(meta.end);
      if (it != tail_index_.end() && it->second == lookup.order_idx) {
        tail_index_.erase(it);
      }
      meta.end = new_end;
      tail_index_[new_end] = lookup.order_idx;
      if (new_end - meta.start == chunk_.chunk_size) has_full = true;
    }
    DCHECK_EQ(lookup.slice->End(), new_end);
    if (lookup.created && lookup.slice->SliceId() == 0) {
      lookup.slice->StartPrepareSliceId();
      if (lookup.slice->SliceId() != 0 && info.size >= chunk_.block_size) {
        lookup.slice->FlushReadyBlocks(info.ctx, &pending_uploads);
      }
    }
  };

  if (last == &writer) {
    lock.unlock();
    std::lock_guard<std::mutex> slice_lock(slice_mutex_);
    write_one(&writer);
  } else {
    absl::InlinedVector<Writer*, 8> batch(writers_.begin(), writers_.end());
    lock.unlock();
    std::sort(batch.begin(), batch.end(), [](const Writer* a, const Writer* b) {
      return a->write_info->chunk_offset < b->write_info->chunk_offset;
    });
    std::lock_guard<std::mutex> slice_lock(slice_mutex_);
    for (Writer* w : batch) write_one(w);
  }

  lock.lock();
  auto next = writers_.begin();
  for (;;) {
    Writer* ready = *next++;
    if (ready != &writer) {
      ready->done = true;
      ready->cv.notify_all();
    }
    if (ready == last) break;
  }
  writers_.erase(writers_.begin(), next);
  if (!writers_.empty()) {
    writers_.front()->cv.notify_all();
  }
  lock.unlock();

  for (auto& upload : pending_uploads) {
    SliceWriter::SubmitBlockUpload(hub_, std::move(upload));
  }
  if (has_full) TriggerFlush();
  return writer.status;
}

ChunkWriter::SliceLookup ChunkWriter::GetSliceUnlocked(int32_t chunk_pos,
                                                       int32_t size) {
  size_t idx;
  if (auto* slice = FindWritableSliceUnLocked(chunk_pos, size, &idx)) {
    return {slice, false, idx};
  }
  return {CreateSliceUnlocked(chunk_pos), true, kInvalidSliceIndex};
}

SliceWriter* ChunkWriter::FindWritableSliceUnLocked(int32_t chunk_pos,
                                                    int32_t size,
                                                    size_t* out_idx) {
  auto it = tail_index_.find(chunk_pos);
  if (it == tail_index_.end()) return nullptr;

  const size_t idx = it->second;
  const SliceMeta& cand = slice_order_[idx];
  DCHECK_EQ(cand.end, chunk_pos);
  if (idx + 1 == slice_order_.size()) {
    *out_idx = idx;
    return cand.ptr;
  }

  const int32_t end_in_chunk = chunk_pos + size;
  for (size_t i = slice_order_.size(); i-- > idx + 1;) {
    const auto& newer = slice_order_[i];
    if (chunk_pos < newer.end && end_in_chunk > newer.start) {
      // A newer slice covering the tail blocks every future append here.
      if (newer.start <= chunk_pos && chunk_pos < newer.end) {
        tail_index_.erase(it);
      }
      return nullptr;
    }
  }
  *out_idx = idx;
  return cand.ptr;
}

SliceWriter* ChunkWriter::CreateSliceUnlocked(int32_t chunk_pos) {
  SliceDataContext ctx(chunk_.fs_id, chunk_.ino, chunk_.index,
                       chunk_.chunk_size, chunk_.block_size, page_size_);
  auto sw = std::make_shared<SliceWriter>(ctx, hub_, chunk_pos);
  auto [it, inserted] = slices_.try_emplace(ctx.seq, sw);
  CHECK(inserted) << "Slice seq already exists: " << ctx.seq;
  return sw.get();
}

Status ChunkWriter::CommitSlices(ContextSPtr ctx,
                                 const std::vector<Slice>& slices) {
  // Shared writer model: a commit batch may aggregate slices from multiple
  // fhs, so no single fh applies. Pass 0 sentinel; metasystem only uses
  // this argument for log/trace output.
  return hub_->GetMetaSystem()->WriteSlice(ctx, chunk_.ino, chunk_.index,
                                           /*fh*/ 0, slices);
}

ChunkWriter::FlushTask ChunkWriter::fake_header_;

void ChunkWriter::FlushTaskDone(FlushTask* flush_task, Status s) {
  // TODO: get ctx from parent
  auto span = hub_->GetTraceManager()->StartSpan("ChunkWriter::FlushTaskDone");
  if (!s.ok()) {
    LOG(WARNING) << fmt::format(
        "{} FlushTaskDone Failed chunk_flush_task: {}, status: {}", UUID(),
        flush_task->chunk_flush_task->ToString(), s.ToString());
  }

  {
    std::lock_guard<std::mutex> lg(flush_mutex_);
    flush_task->status = s;
    flush_task->done = true;

    CHECK(!flush_queue_.empty());

    auto* header = flush_queue_.front();
    if (flush_task != header) {
      VLOG(4) << fmt::format(
          "{} FlushTaskDone Return because flush_chunk_task: {} is not the "
          "header of the flush_queue_, flush_queue size : {}, "
          "header_task_addr: {}",
          UUID(), flush_task->ToString(), flush_queue_.size(),
          static_cast<const void*>(&fake_header_));
      return;
    } else {
      VLOG(4) << fmt::format(
          "{} FlushTaskDone become header_task: {} of the flush_queue_, "
          "flush_task_addr: {}, flush_queue size: {}, insert fake_header: {}",
          UUID(), flush_task->ToString(), static_cast<const void*>(flush_task),
          flush_queue_.size(), static_cast<const void*>(&fake_header_));

      flush_queue_.push_front(&fake_header_);
    }
  }

  // only the first flush task in the queue can be processed
  // may use another commit thread or make meta is async

  VLOG(4) << fmt::format(
      "{} FlushTaskDone header_task: {} will commit flush_tasks", UUID(),
      flush_task->UUID());

  TryCommitFlushTasks(SpanScope::GetContext(span));
}

void ChunkWriter::TryCommitFlushTasks(ContextSPtr ctx) {
  auto span = hub_->GetTraceManager()->StartChildSpanFromContext(
      "ChunkWriter::TryCommitFlushTasks", ctx);
  const bool inline_completion = FLAGS_vfs_inline_completion;
  auto* blocking = hub_->GetBlockingLane();
  const bool on_blocking = blocking && blocking->IsOnBlockingLane();
  auto needs_offload = [this, inline_completion] {
    if (inline_completion) return true;
    auto* lane = hub_->GetCompletionLane();
    if (lane && lane->IsOnCompletionLane()) return true;
    auto* store = hub_->GetBlockStore();
    return store && store->GetCallbackDomain() ==
                        blockaccess::CallbackDomain::kPollerSensitive;
  };
  bool commit_allowed = true;
  if (blocking && !on_blocking &&
      hub_->GetMetaSystem()->IsWriteSliceBlocking() && needs_offload()) {
    if (blocking->PostPostCommit([this, ctx] { TryCommitFlushTasks(ctx); }))
      return;
    // The queue owner must still drain every callback on rejection.
    MarkErrorStatus(Status::Abort("metadata lane stopped"));
    commit_allowed = false;
  }

  for (;;) {
    absl::InlinedVector<FlushTask*, 4> batch;
    {
      std::lock_guard<std::mutex> lock(flush_mutex_);
      DCHECK_EQ(flush_queue_.front(), &fake_header_);
      auto it = std::next(flush_queue_.begin());
      while (it != flush_queue_.end() && (*it)->done) {
        batch.push_back(*it++);
      }
      flush_queue_.erase(std::next(flush_queue_.begin()), it);
      if (batch.empty()) {
        flush_queue_.pop_front();
        if (BAIDU_UNLIKELY(flush_stopping_) && flush_queue_.empty()) {
          flush_empty_cv_.notify_all();
        }
        return;
      }
    }

    std::vector<Slice> slices;
    Status batch_error;
    // Only the contiguous successful prefix can become visible.
    const bool can_commit = commit_allowed && GetErrorStatus().ok();
    for (auto* task : batch) {
      if (!task->status.ok()) {
        batch_error = task->status;
        break;
      }
      if (can_commit && task->chunk_flush_task.has_value()) {
        task->chunk_flush_task->GetCommitSlices(slices);
      }
    }
    if (!slices.empty()) {
      Status status = CommitSlices(ctx, slices);
      if (status.ok()) {
        auto* readers = hub_->GetReaderRegistry();
        for (const auto& slice : slices) {
          readers->InvalidateByIno(chunk_.ino, chunk_.chunk_start + slice.pos,
                                   slice.len);
        }
      } else {
        MarkErrorStatus(status);
      }
    }
    if (!batch_error.ok()) MarkErrorStatus(batch_error);

    if (!inline_completion) {
      std::vector<FlushTask*> tasks(batch.begin(), batch.end());
      Status batch_status = GetErrorStatus();
      hub_->GetCBExecutor()->Execute([batch_status, tasks = std::move(tasks)] {
        for (auto* task : tasks) {
          task->cb(batch_status);
          delete task;
        }
      });
      continue;
    }

    Status err;
    bool has_more;
    {
      std::lock_guard<std::mutex> lock(flush_mutex_);
      err = error_status_;
      has_more = flush_queue_.size() > 1 && flush_queue_[1]->done;
      if (!has_more) {
        flush_queue_.pop_front();
        if (BAIDU_UNLIKELY(flush_stopping_) && flush_queue_.empty()) {
          flush_empty_cv_.notify_all();
        }
      }
    }
    // Keep the header until callbacks finish when handing off to another
    // shard. A last-batch callback may release the writer's final owner.
    {
      const bool previous = std::exchange(t_in_commit_callback, true);
      SCOPED_CLEANUP({ t_in_commit_callback = previous; });
      for (auto* task : batch) {
        task->cb(err);
        delete task;
      }
    }
    if (!has_more) return;
    if (!on_blocking && commit_allowed) {
      auto* lane = hub_->GetCompletionLane();
      if (lane && lane->IsOnCompletionLane() && !lane->IsStopping() &&
          lane->PostContinuation(chunk_.ino,
                                 [this, ctx] { TryCommitFlushTasks(ctx); })) {
        return;
      }
    }
  }
}

void ChunkWriter::DoFlushAsync(StatusCallback cb, uint64_t chunk_flush_id,
                               ExecHint hint) {
  VLOG(4) << fmt::format("{} Start DoFlushAsync chunk_flush_id: {}", UUID(),
                         chunk_flush_id);
  std::map<uint64_t, SliceWriterPtr> to_commit;
  uint64_t slice_count = 0;
  Status error_status;
  FlushTask* flush_task{nullptr};

  // Hold slice_mutex_ across BOTH the move-out of slices_ AND the push to
  // flush_queue_. Without this, two concurrent FlushByIno callers can
  // interleave: T1 takes slices_ first, T2 takes empty, but T2 reaches
  // flush_mutex_ first and pushes an empty FlushTask in FRONT of T1's. The
  // empty task short-circuits via ChunkFlushTask::RunAsync's cb(OK) path,
  // and TryCommitFlushTasks dispatches T2's user cb (FlushByIno return)
  // long before T1's actual commit hits MDS — letting a subsequent read
  // observe a stale slice list.
  {
    std::lock_guard<std::mutex> sl(slice_mutex_);
    to_commit = std::move(slices_);
    slice_count = to_commit.size();

    // Test-only sync point. With the fix in place we are still holding
    // slice_mutex_ here, so any concurrent caller must block. Pre-fix this
    // sync point would have been outside any lock, letting a second caller
    // sneak in and push an empty FlushTask ahead of ours.
    TEST_SYNC_POINT("ChunkWriter::DoFlushAsync:after_take_slices");

    std::lock_guard<std::mutex> fl(flush_mutex_);
    error_status = error_status_;

    if (flush_stopping_) {
      slices_ = std::move(to_commit);
      error_status = Status::Stop("chunk writer stopped");
    } else {
      slice_order_.clear();
      tail_index_.clear();
      if (error_status.ok()) {
        flush_queue_.emplace_back(new FlushTask{
            .chunk_flush_id = chunk_flush_id,
            .status = Status::OK(),
            .cb = std::move(cb),
        });

        flush_task = flush_queue_.back();
        flush_task->chunk_flush_task.emplace(
            chunk_.ino, chunk_.index, chunk_flush_id, std::move(to_commit));
      } else if (!flush_queue_.empty()) {
        // Close must wait for earlier commits even after a sticky error.
        flush_queue_.emplace_back(new FlushTask{
            .chunk_flush_id = chunk_flush_id,
            .done = true,
            .status = error_status,
            .cb = std::move(cb),
        });
        return;
      }
    }
  }

  if (!error_status.ok()) {
    LOG(WARNING) << fmt::format(
        "{} End FlushAsync because error already happend, chunk_flush_id: "
        "{}, status: {}",
        UUID(), chunk_flush_id, error_status.ToString());

    cb(error_status);
    return;
  }

  CHECK_NOTNULL(flush_task);

  VLOG(1) << fmt::format(
      "{} FlushAsync will run chunk_flush_task: {} slice_count: {}, "
      "flush_task_addr: {}",
      UUID(), flush_task->ToString(), slice_count,
      static_cast<const void*>(flush_task));

  flush_task->chunk_flush_task->RunAsync(
      [this, flush_task](Status s) { FlushTaskDone(flush_task, std::move(s)); },
      hint);

  VLOG(4) << fmt::format("End FlushAsync chunk_flush_id: {}", chunk_flush_id);
}

void ChunkWriter::AssertCanSyncFlush() { DCHECK(!t_in_commit_callback); }

Status ChunkWriter::DoSyncFlush() {
  AssertCanSyncFlush();
  uint64_t chunk_flush_id =
      chunk_flush_id_gen.fetch_add(1, std::memory_order_relaxed);
  Status s;
  Synchronizer sync;
  DoFlushAsync(sync.AsStatusCallBack(s), chunk_flush_id,
               FLAGS_vfs_inline_submit ? ExecHint::kInlineSubmit
                                       : ExecHint::kBackground);
  sync.Wait();
  if (!s.ok()) {
    LOG(ERROR) << fmt::format(
        "{} DoSyncFlush failed, chunk_flush_id: {}, status: {}", UUID(),
        chunk_flush_id, s.ToString());
  }
  return s;
}

void ChunkWriter::FlushAsync(StatusCallback cb, ExecHint hint) {
  TEST_SYNC_POINT("ChunkWriter::FlushAsync:before_do_flush");
  uint64_t chunk_flush_id =
      chunk_flush_id_gen.fetch_add(1, std::memory_order_relaxed);
  VLOG(4) << fmt::format("{} FlushAsync chunk_flush_id: {}", UUID(),
                         chunk_flush_id);

  DoFlushAsync(std::move(cb), chunk_flush_id, hint);
}

Status ChunkWriter::GetErrorStatus() const {
  if (BAIDU_LIKELY(!has_error_.load(std::memory_order_acquire)))
    return Status::OK();
  std::lock_guard<std::mutex> lg(flush_mutex_);
  return error_status_;
}

void ChunkWriter::TriggerFlush() {
  uint64_t chunk_flush_id =
      chunk_flush_id_gen.fetch_add(1, std::memory_order_relaxed);
  VLOG(4) << fmt::format("{} TriggerFlush Start chunk_flush_id: {}", UUID(),
                         chunk_flush_id);

  std::string uuid = UUID();
  DoFlushAsync(
      [chunk_flush_id, uuid](Status s) {
        if (!s.ok()) {
          LOG(WARNING) << fmt::format(
              "{} TriggerFlush Fail chunk_flush_id: {} status: {}", uuid,
              chunk_flush_id, s.ToString());
        } else {
          VLOG(4) << fmt::format(
              "{} TriggerFlush End successfully, chunk_flush_id: {}", uuid,
              chunk_flush_id);
        }
      },
      chunk_flush_id, ExecHint::kBackground);
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
