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

#include "client/vfs/data/writer/file_writer.h"

#include <butil/compiler_specific.h>
#include <bvar/reducer.h>
#include <fmt/format.h>
#include <glog/logging.h>
#include <unistd.h>

#include <atomic>
#include <boost/intrusive_ptr.hpp>
#include <cstdint>
#include <memory>
#include <mutex>

#include "client/vfs/common/async_util.h"
#include "client/vfs/data/writer/chunk_writer.h"
#include "client/vfs/hub/vfs_hub.h"
#include "common/writemempool/write_mem_pool.h"

namespace dingofs {
namespace client {
namespace vfs {

#define METHOD_NAME() ("FileWriter::" + std::string(__FUNCTION__))

static std::atomic<uint64_t> file_flush_id_gen{1};

namespace {

bvar::Adder<int64_t> g_close_after_flush_failure_num(
    "vfs_file_writer_close_after_flush_failure_num");

size_t PageNeed(uint64_t offset, uint64_t size, uint64_t page_size) {
  CHECK_GT(page_size, 0);
  return static_cast<size_t>(((offset % page_size) + size + page_size - 1) /
                             page_size);
}

}  // namespace

FileWriter::~FileWriter() { Close(); }

void FileWriter::Close() {
  std::unique_lock<std::mutex> lg(mutex_);
  if (closed_) {
    cv_.wait(lg, [this] { return close_complete_; });
    return;
  }

  closed_ = true;

  VLOG(9) << fmt::format("{} FileWriter closed ", uuid_);

  while (writers_count_ > 0 || inflight_flushes_ != 0) {
    VLOG(1) << fmt::format(
        "{} Close waiting, writers_count_: {}, inflight_flush_task_count_: {}",
        uuid_, writers_count_, inflight_flushes_);
    cv_.wait(lg);
  }

  Status flush_status = GetStatus();
  if (flush_status.ok()) {
    CHECK_EQ(write_generation_, flushed_generation_)
        << fmt::format("{} Close found unflushed data", uuid_);
  } else {
    MarkAllChunksBrokenLocked(flush_status);
    g_close_after_flush_failure_num << 1;
    LOG(ERROR) << fmt::format(
        "{} Close after flush failure, write_generation: {}, "
        "flushed_generation: {}, status: {}",
        uuid_, write_generation_, flushed_generation_, flush_status.ToString());
  }

  for (auto& pair : chunk_writers_) {
    ChunkWriter* chunk_writer = pair.second;
    chunk_writer->Stop();
    delete chunk_writer;
  }
  close_complete_ = true;
  cv_.notify_all();
}

void FileWriter::AcquireRef() {
  int64_t orgin = refs_.fetch_add(1);
  VLOG(12) << fmt::format("{} AcquireRef origin refs: {}", uuid_, orgin);
  CHECK_GE(orgin, 0);
}

void FileWriter::ReleaseRef() {
  const auto ino = ino_;
  const auto previous = refs_.fetch_sub(1);
  VLOG(12) << fmt::format("file_writer-{} ReleaseRef origin refs: {}", ino,
                          previous);
  CHECK_GT(previous, 0);
  if (previous == 1) {
    delete this;
  }
}

FileWriter::WriteTicket FileWriter::AcquireWriteTicket() {
  while (gate_state_.fetch_add(1, std::memory_order_acq_rel) &
         kGateExclusiveBit) {
    ReleaseWriteTicketRaw();
    std::unique_lock<std::mutex> lock(gate_mutex_);
    gate_cv_.wait(lock, [this] {
      return !(gate_state_.load(std::memory_order_acquire) & kGateExclusiveBit);
    });
  }
  return WriteTicket(this);
}

void FileWriter::ReleaseWriteTicketRaw() {
  // Either the exclusive request observes zero or the last decrement sees
  // its bit and takes gate_mutex_ after the request has been enqueued.
  if (gate_state_.fetch_sub(1, std::memory_order_acq_rel) ==
      kGateExclusiveBit + 1) {
    MaybeDispatchNextExclusive();
  }
}

struct FileWriter::MetaExclusiveGuard::State {
  explicit State(FileWriter* writer) : writer(writer) {}
  ~State() {
    if (done) {
      writer->ReleaseMetaExclusiveAndRun(std::move(done));
    } else {
      writer->ReleaseMetaExclusive();
    }
  }
  boost::intrusive_ptr<FileWriter> writer;
  std::function<void()> done;
};

FileWriter::MetaExclusiveGuard::MetaExclusiveGuard(FileWriter* writer)
    : writer_(std::make_shared<State>(writer)) {}

void FileWriter::MetaExclusiveGuard::ReleaseAndRun(std::function<void()> cb) {
  if (!writer_) {
    if (cb) cb();
    return;
  }
  CHECK(!writer_->done)
      << "ReleaseAndRun called twice on the same exclusive guard";
  writer_->done = std::move(cb);
  reset();
}

void FileWriter::AcquireMetaExclusiveAsync(
    std::function<void(MetaExclusiveGuard)> cb) {
  AcquireMetaExclusiveAsyncImpl(std::move(cb), /*allow_owner_reentry=*/false);
}

void FileWriter::AcquireMetaExclusiveAsyncImpl(
    std::function<void(MetaExclusiveGuard)> cb, bool allow_owner_reentry) {
  std::unique_lock<std::mutex> lock(gate_mutex_);
  const bool on_completion_owner =
      allow_owner_reentry && gate_running_completion_ &&
      std::this_thread::get_id() == gate_completion_owner_;
  // Async work may need this same lane worker. Leave admission open for
  // writes until the completion returns, even when it submitted the work.
  if (gate_running_completion_ && !on_completion_owner) {
    gate_waiters_.push_back(std::move(cb));
    return;
  }

  const auto prev =
      gate_state_.fetch_or(kGateExclusiveBit, std::memory_order_acq_rel);
  if (prev == 0 && !gate_exclusive_active_ && !gate_draining_ &&
      gate_owner_waiters_.empty() &&
      (on_completion_owner ||
       (gate_waiters_.empty() && gate_deferred_completions_.empty()))) {
    gate_exclusive_active_ = true;
    lock.unlock();
    return cb(MetaExclusiveGuard(this));
  }
  auto& queue = on_completion_owner ? gate_owner_waiters_ : gate_waiters_;
  queue.push_back(std::move(cb));
  // A writer may have drained while we held gate_mutex_. Its callback
  // can drop the last handle, so pin this through the final unlock.
  boost::intrusive_ptr<FileWriter> pin(this);
  DrainExclusiveWaitersLocked(lock);
  lock.unlock();
}

void FileWriter::DrainExclusiveWaitersLocked(
    std::unique_lock<std::mutex>& lock) {
  if (gate_draining_) return;
  gate_draining_ = true;
  for (;;) {
    while (!gate_exclusive_active_) {
      auto* queue = &gate_owner_waiters_;
      if (queue->empty()) {
        queue = !gate_running_completion_ &&
                        gate_deferred_completions_.empty() &&
                        !gate_waiters_.empty()
                    ? &gate_waiters_
                    : nullptr;
      }
      if (!queue) {
        gate_state_.fetch_and(~kGateExclusiveBit, std::memory_order_release);
        gate_cv_.notify_all();
        break;
      }
      if (gate_state_.load(std::memory_order_acquire) & ~kGateExclusiveBit) {
        break;
      }

      auto cb = std::move(queue->front());
      queue->pop_front();
      gate_exclusive_active_ = true;
      auto guard = MetaExclusiveGuard(this);
      lock.unlock();
      // Inline guard release leaves the next grant to this loop.
      cb(std::move(guard));
      cb = nullptr;
      lock.lock();
    }
    if (gate_exclusive_active_ || gate_running_completion_ ||
        !gate_owner_waiters_.empty() || gate_deferred_completions_.empty()) {
      gate_draining_ = false;
      return;
    }

    // Allow reentrant grants, but keep draining completions on this thread.
    gate_draining_ = false;
    gate_running_completion_ = true;
    gate_completion_owner_ = std::this_thread::get_id();
    while (!gate_exclusive_active_ && gate_owner_waiters_.empty() &&
           !gate_deferred_completions_.empty()) {
      auto done = std::move(gate_deferred_completions_.front());
      gate_deferred_completions_.pop_front();
      lock.unlock();
      done();
      done = nullptr;
      lock.lock();
    }
    gate_running_completion_ = false;
    gate_completion_owner_ = std::thread::id{};

    if (gate_exclusive_active_ || gate_draining_) return;
    if (!gate_owner_waiters_.empty() || !gate_waiters_.empty()) {
      gate_state_.fetch_or(kGateExclusiveBit, std::memory_order_acq_rel);
    } else if (gate_deferred_completions_.empty()) {
      return;
    }
    gate_draining_ = true;
  }
}

void FileWriter::MaybeDispatchNextExclusive() {
  boost::intrusive_ptr<FileWriter> pin(this);
  std::unique_lock<std::mutex> lock(gate_mutex_);
  DrainExclusiveWaitersLocked(lock);
}

void FileWriter::ReleaseMetaExclusive() { ReleaseMetaExclusiveAndRun(nullptr); }

void FileWriter::ReleaseMetaExclusiveAndRun(std::function<void()> cb) {
  boost::intrusive_ptr<FileWriter> pin(this);
  std::unique_lock<std::mutex> lock(gate_mutex_);
  gate_exclusive_active_ = false;
  if (cb) gate_deferred_completions_.push_back(std::move(cb));
  DrainExclusiveWaitersLocked(lock);
}

FileWriter::MetaExclusiveGuard FileWriter::AcquireMetaExclusive() {
  std::mutex mutex;
  std::condition_variable cv;
  MetaExclusiveGuard guard;
  bool ready = false;
  AcquireMetaExclusiveAsyncImpl(
      [&](MetaExclusiveGuard granted) {
        std::lock_guard<std::mutex> lock(mutex);
        guard = std::move(granted);
        ready = true;
        cv.notify_one();
      },
      /*allow_owner_reentry=*/true);
  std::unique_lock<std::mutex> lock(mutex);
  cv.wait(lock, [&] { return ready; });
  return guard;
}

Status FileWriter::Write(ContextSPtr ctx, const char* buf, uint64_t size,
                         uint64_t offset, uint64_t* out_wsize) {
  // Define the out-param on every path.
  *out_wsize = 0;
  DINGOFS_RETURN_NOT_OK(GetStatus());

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      return Status::BadFd("file already closed");
    } else {
      writers_count_++;
    }
  }

  auto span = vfs_hub_->GetTraceManager()->StartChildSpanFromContext(
      "FileWriter::Write", ctx);

  int32_t chunk_size = GetChunkSize();
  CHECK(chunk_size > 0) << "chunk size not allow 0";

  int64_t chunk_index = offset / chunk_size;
  int32_t chunk_offset = static_cast<int32_t>(offset % chunk_size);

  VLOG(3) << "File::Write, ino: " << ino_ << ", buf: " << Helper::Char2Addr(buf)
          << ", size: " << size << ", offset: " << offset
          << ", chunk_size: " << chunk_size;

  const char* pos = buf;

  Status s;
  uint64_t written_size = 0;
  WriteMemPool* pool = vfs_hub_->GetWriteMemPool();

  while (size > 0) {
    const int32_t write_size = static_cast<int32_t>(
        std::min(size, static_cast<uint64_t>(chunk_size - chunk_offset)));

    // Admission can wait for a flush, so reserve before taking writer locks.
    WriteCredit credit;
    s = pool->Reserve(PageNeed(static_cast<uint64_t>(chunk_offset),
                               static_cast<uint64_t>(write_size),
                               static_cast<uint64_t>(pool->GetPageSize())),
                      &credit);
    if (!s.ok()) break;

    // Reserve may have waited while flush or shutdown changed writer state.
    ChunkWriter* chunk;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      s = GetStatus();
      if (!s.ok()) break;
      if (closed_) {
        s = Status::BadFd("file already closed");
        break;
      }
      chunk = GetOrCreateChunkWriterLocked(chunk_index);
    }
    s = chunk->Write(SpanScope::GetContext(span, ctx), pos, write_size,
                     chunk_offset, &credit);
    if (!s.ok()) {
      credit.Reset();
      break;
    }

    // Publish every independently flushable chunk before the next Reserve can
    // block. Pressure flush uses these generations as its dirty predicate.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++write_generation_;
    }
    credit.Reset();
    pool->NotifyDirtyPublished();

    pos += write_size;
    size -= write_size;

    written_size += write_size;

    offset += write_size;
    chunk_index = static_cast<int64_t>(offset / chunk_size);
    chunk_offset = static_cast<int32_t>(offset % chunk_size);
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    writers_count_--;
    if (BAIDU_UNLIKELY(closed_ && writers_count_ == 0 &&
                       inflight_flushes_ == 0)) {
      cv_.notify_all();
    }
  }

  *out_wsize = written_size;

  // Partial progress is a POSIX short write, not a failure. A zero-byte result
  // surfaces the admission, sticky writer, or shutdown status.
  if (written_size > 0) {
    return Status::OK();
  }
  return s;
}

int32_t FileWriter::GetChunkSize() const { return vfs_hub_->GetChunkSize(); }

ChunkWriter* FileWriter::GetOrCreateChunkWriterLocked(int64_t chunk_index) {
  auto iter = chunk_writers_.find(chunk_index);
  if (iter != chunk_writers_.end()) {
    return iter->second;
  } else {
    auto* chunk_writer = new ChunkWriter(vfs_hub_, ino_, chunk_index);
    chunk_writers_[chunk_index] = chunk_writer;
    return chunk_writer;
  }
}

void FileWriter::OnFlushDone(uint64_t file_flush_id, uint64_t target_generation,
                             StatusCallback cb, Status status) {
  if (BAIDU_UNLIKELY(!status.ok())) {
    SetStatusIfBroken(status);
    LOG(WARNING) << "File::AsyncFlush failed, ino: " << ino_
                 << ", file_flush_id: " << file_flush_id
                 << ", status: " << status.ToString();
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (status.ok()) {
      flushed_generation_ = std::max(flushed_generation_, target_generation);
    }
    --inflight_flushes_;
    if (BAIDU_UNLIKELY(closed_ && writers_count_ == 0 &&
                       inflight_flushes_ == 0)) {
      cv_.notify_all();
    }
  }
  cb(std::move(status));
}

void FileWriter::AsyncFlush(StatusCallback cb, ExecHint hint) {
  const auto file_flush_id =
      file_flush_id_gen.fetch_add(1, std::memory_order_relaxed);
  ChunkWriter* single_chunk = nullptr;
  FileFlushTask::Chunks chunks;
  uint64_t target_generation;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (closed_ || chunk_writers_.empty()) {
      auto status =
          closed_ ? Status::BadFd("file already closed") : Status::OK();
      lock.unlock();
      cb(std::move(status));
      return;
    }
    if (chunk_writers_.size() == 1) {
      single_chunk = chunk_writers_.begin()->second;
    } else {
      chunks.assign(chunk_writers_.begin(), chunk_writers_.end());
    }
    target_generation = write_generation_;
    ++inflight_flushes_;
  }

  AcquireRef();
  auto done = [this, file_flush_id, target_generation,
               cb = std::move(cb)](Status s) mutable {
    OnFlushDone(file_flush_id, target_generation, std::move(cb), std::move(s));
    ReleaseRef();
  };
  if (single_chunk) {
    single_chunk->FlushAsync(std::move(done), hint);
    return;
  }
  auto task =
      std::make_shared<FileFlushTask>(ino_, file_flush_id, std::move(chunks));
  task->RunAsync(
      [task, done = std::move(done)](Status s) mutable { done(std::move(s)); },
      hint);
}

bool FileWriter::TryFastCleanCheck() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return !closed_ && writers_count_ == 0 &&
         write_generation_ == flushed_generation_ && inflight_flushes_ == 0 &&
         !broken_.load(std::memory_order_acquire);
}

void FileWriter::FlushDirtyAsync(StatusCallback cb) {
  bool dirty = false;
  bool closed = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    closed = closed_;
    dirty = write_generation_ > flushed_generation_;
  }

  if (closed) {
    cb(Status::BadFd("file already closed"));
  } else if (!dirty) {
    cb(Status::OK());
  } else {
    AsyncFlush(std::move(cb), ExecHint::kBackground);
  }
}

Status FileWriter::Flush() {
  ChunkWriter::AssertCanSyncFlush();
  Status s;
  Synchronizer sync;
  AsyncFlush(sync.AsStatusCallBack(s), FLAGS_vfs_inline_submit
                                           ? ExecHint::kInlineSubmit
                                           : ExecHint::kBackground);
  sync.Wait();
  return s;
}

Status FileWriter::GetStatus() const {
  if (BAIDU_LIKELY(!broken_.load(std::memory_order_acquire)))
    return Status::OK();
  std::lock_guard<std::mutex> lg(status_mutex_);
  return file_status_;
}

void FileWriter::AbortAllChunks(const Status& s) {
  if (s.ok()) return;
  SetStatusIfBroken(s);
  std::lock_guard<std::mutex> lock(mutex_);
  MarkAllChunksBrokenLocked(s);
}

void FileWriter::MarkAllChunksBrokenLocked(const Status& s) {
  for (const auto& entry : chunk_writers_) entry.second->MarkErrorStatus(s);
}

void FileWriter::SetStatusIfBroken(const Status& s) {
  if (s.ok()) return;
  std::lock_guard<std::mutex> lg(status_mutex_);
  if (file_status_.ok()) {
    file_status_ = s;
    broken_.store(true, std::memory_order_release);
  }
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
