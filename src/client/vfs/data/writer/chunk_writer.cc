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
      chunk_(hub->GetFsInfo().id, ino, index, hub->GetFsInfo().chunk_size,
             hub->GetFsInfo().block_size),
      page_size_(hub->GetWriteMemPool()->GetPageSize()) {}

ChunkWriter::~ChunkWriter() {
  VLOG(12) << fmt::format("{} Destroy Chunk addr: {}", UUID(),
                          static_cast<const void*>(this));
  Stop();
  slices_.clear();
}

Status ChunkWriter::Stop() {
  if (stopped_.load(std::memory_order_relaxed)) {
    return GetErrorStatus();
  }

  {
    std::unique_lock<std::mutex> lock(writer_mutex_);
    writer_stopping_ = true;
    writers_empty_cv_.wait(lock, [this] { return writers_.empty(); });
  }

  bool needs_flush = true;
  if (FLAGS_vfs_inline_completion) {
    // An inline final callback may release the last file reference. A clean
    // chunk needs only the queue drain, without a nested synchronous flush.
    std::lock_guard<std::mutex> lock(slice_mutex_);
    needs_flush = !slices_.empty();
  }
  Status status;
  if (needs_flush) status = DoSyncFlush();
  {
    std::unique_lock<std::mutex> lock(flush_mutex_);
    flush_stopping_ = true;
    flush_empty_cv_.wait(lock, [this] { return flush_queue_.empty(); });
  }

  stopped_.store(true, std::memory_order_relaxed);
  return status.ok() ? GetErrorStatus() : status;
}

Status ChunkWriter::Write(ContextSPtr ctx, const char* buf, int32_t size,
                          int32_t chunk_offset) {
  CHECK(!stopped_.load(std::memory_order_relaxed));
  auto span = hub_->GetTraceManager()->StartChildSpanFromContext(
      "ChunkWriter::Write", ctx);

  int64_t write_file_offset = chunk_.chunk_start + chunk_offset;
  ChunkWriteInfo info(SpanScope::GetContext(span, ctx), buf, size, chunk_offset,
                      write_file_offset);
  Writer writer;
  writer.write_info = &info;

  VLOG(4) << fmt::format("{} BufferWrite Start writer: {}", UUID(),
                         writer.ToString());
  CHECK_GE(chunk_.chunk_end, info.end_file_offset);

  std::unique_lock<std::mutex> lock(writer_mutex_);
  writers_.push_back(&writer);
  writer.cv.wait(lock,
                 [&] { return writer.done || writers_.front() == &writer; });
  if (writer.done) return std::move(writer.status);

  Writer* last = writers_.back();
  bool has_full = false;
  std::vector<PendingBlockUpload> pending_uploads;
  auto write_one = [&](Writer* w) {
    const auto& info = *w->write_info;
    auto* slice = GetSliceUnlocked(info.chunk_offset, info.size);
    w->status = slice->Write(info.ctx, info.buf, info.size, info.chunk_offset,
                             &pending_uploads);
    if (w->status.ok() && slice->Len() == chunk_.chunk_size) has_full = true;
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
    for (auto it = batch.begin(); it != batch.end(); ++it) {
      write_one(*it);
      if (!(*it)->status.ok()) {
        // Only unattempted writes inherit the failure. Earlier writes landed.
        const Status& failure = (*it)->status;
        while (++it != batch.end()) (*it)->status = failure;
        break;
      }
    }
  }

  for (auto& upload : pending_uploads) {
    SliceWriter::SubmitBlockUpload(hub_, std::move(upload));
  }
  if (has_full) TriggerFlush();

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
  } else if (BAIDU_UNLIKELY(writer_stopping_)) {
    writers_empty_cv_.notify_all();
  }
  return std::move(writer.status);
}

SliceWriter* ChunkWriter::GetSliceUnlocked(int32_t chunk_pos, int32_t size) {
  SliceWriter* slice = FindWritableSliceUnLocked(chunk_pos, size);
  if (slice == nullptr) {
    slice = CreateSliceUnlocked(chunk_pos);
    VLOG(4) << fmt::format("{} Created new slice_data: {}", UUID(),
                           slice->ToString());
  }
  CHECK_NOTNULL(slice);
  return slice;
}

// TODO: maybe this algorithm is not good enough
SliceWriter* ChunkWriter::FindWritableSliceUnLocked(int32_t chunk_pos,
                                                    int32_t size) {
  int32_t end_in_chunk = chunk_pos + size;

  //   from new to old
  for (auto it = slices_.rbegin(); it != slices_.rend(); ++it) {
    uint64_t seq = it->first;
    SliceWriter* slice = it->second.get();
    CHECK_NOTNULL(slice);

    VLOG(6) << fmt::format(
        "{} FindWritableSliceUnLocked for chunk_range: "
        "[{}-{}], size: {}, seq: {}, check slice: {}",
        UUID(), chunk_pos, end_in_chunk, size, seq, slice->ToString());

    // if overlap with slice, then use new slice
    if (chunk_pos < slice->End() && end_in_chunk > slice->ChunkOffset()) {
      return nullptr;
    }

    if (chunk_pos == slice->End()) {
      return slice;
    }
  }

  return nullptr;
}

SliceWriter* ChunkWriter::CreateSliceUnlocked(int32_t chunk_pos) {
  SliceDataContext ctx(chunk_.fs_id, chunk_.ino, chunk_.index,
                       chunk_.chunk_size, chunk_.block_size, page_size_);
  auto sw = std::make_shared<SliceWriter>(ctx, hub_, chunk_pos);
  auto [it, inserted] = slices_.try_emplace(ctx.seq, sw);
  CHECK(inserted) << "Slice seq already exists: " << ctx.seq;
  sw->StartPrepareSliceId();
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
  auto* blocking = inline_completion ? hub_->GetBlockingLane() : nullptr;
  const bool on_blocking = blocking && blocking->IsOnBlockingLane();
  bool commit_allowed = true;
  if (blocking && !on_blocking &&
      hub_->GetMetaSystem()->IsWriteSliceBlocking()) {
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
    for (auto* task : batch) {
      if (task->status.ok()) {
        task->chunk_flush_task->GetCommitSlices(slices);
      } else {
        MarkErrorStatus(task->status);
      }
    }
    if (commit_allowed && !slices.empty()) {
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

    if (!inline_completion) {
      std::vector<FlushTask*> tasks(batch.begin(), batch.end());
      hub_->GetCBExecutor()->Execute([this, tasks = std::move(tasks)] {
        for (auto* task : tasks) {
          task->cb(GetErrorStatus());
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
    // Only the retained queue header pins this writer. A last-batch
    // callback can release its final owner.
    bool posted = false;
    if (has_more && !on_blocking && commit_allowed) {
      auto* lane = hub_->GetCompletionLane();
      if (lane && lane->IsOnCompletionLane() && !lane->IsStopping()) {
        posted = lane->PostContinuation(
            chunk_.ino, [this, ctx] { TryCommitFlushTasks(ctx); });
      }
    }
    {
      const bool previous = std::exchange(t_in_commit_callback, true);
      SCOPED_CLEANUP({ t_in_commit_callback = previous; });
      for (auto* task : batch) {
        task->cb(err);
        delete task;
      }
    }
    if (!has_more || posted) return;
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

    if (error_status.ok()) {
      flush_queue_.emplace_back(new FlushTask{
          .chunk_flush_id = chunk_flush_id,
          .status = Status::OK(),
          .cb = std::move(cb),
      });

      flush_task = flush_queue_.back();
      flush_task->chunk_flush_task.emplace(
          chunk_.ino, chunk_.index, chunk_flush_id, std::move(to_commit));
    }  // end if error_status.ok()
    //  not ok pass throuth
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
  CHECK(!stopped_.load(std::memory_order_relaxed));
  uint64_t chunk_flush_id =
      chunk_flush_id_gen.fetch_add(1, std::memory_order_relaxed);
  VLOG(4) << fmt::format("{} FlushAsync chunk_flush_id: {}", UUID(),
                         chunk_flush_id);

  DoFlushAsync(std::move(cb), chunk_flush_id, hint);
}

Status ChunkWriter::GetErrorStatus() const {
  std::lock_guard<std::mutex> lg(flush_mutex_);
  return error_status_;
}

void ChunkWriter::TriggerFlush() {
  CHECK(!stopped_.load(std::memory_order_relaxed));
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
