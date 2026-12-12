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

#ifndef DINGOFS_CLIENT_VFS_DATA_WRITER_FILE_WRITER_H_
#define DINGOFS_CLIENT_VFS_DATA_WRITER_FILE_WRITER_H_

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "client/vfs/data/writer/chunk_writer.h"
#include "client/vfs/data/writer/task/file_flush_task.h"
#include "common/status.h"

namespace dingofs {
namespace client {
namespace vfs {

class VFSHub;
class FileWriterTestPeer;

class FileWriter {
  struct ReleaseWrite {
    void operator()(FileWriter* writer) const {
      writer->ReleaseWriteTicketRaw();
    }
  };

 public:
  FileWriter(VFSHub* hub, uint64_t ino)
      : vfs_hub_(hub), ino_(ino), uuid_(fmt::format("file_writer-{}", ino_)) {}

  ~FileWriter();

  void Close();

  [[nodiscard]] Status Write(ContextSPtr ctx, const char* buf, uint64_t size,
                             uint64_t offset, uint64_t* out_wsize);

  // A handle pins the writer for the full lifetime of a write ticket.
  using WriteTicket = std::unique_ptr<FileWriter, ReleaseWrite>;

  // Copies share ownership. Only the last release can reopen the gate.
  class MetaExclusiveGuard {
   public:
    MetaExclusiveGuard() = default;
    explicit operator bool() const { return writer_ != nullptr; }
    void reset() { writer_.reset(); }
    // The grant owner supplies one completion, even if other copies remain.
    void ReleaseAndRun(std::function<void()> cb);

   private:
    friend class FileWriter;
    struct State;
    explicit MetaExclusiveGuard(FileWriter* writer);
    std::shared_ptr<State> writer_;
  };

  [[nodiscard]] WriteTicket AcquireWriteTicket();
  [[nodiscard]] MetaExclusiveGuard AcquireMetaExclusive();
  void AcquireMetaExclusiveAsync(std::function<void(MetaExclusiveGuard)> cb);

  bool TryFastCleanCheck() const;

  void AsyncFlush(StatusCallback cb, ExecHint hint = ExecHint::kBackground);

  Status Flush();

  // Dirty-only flush for pressure and periodic maintenance, not a final Flush.
  // Completes exactly once: clean/empty writers inline with OK, closed writers
  // inline with BadFd. Concurrent writes may require a later round.
  // Callbacks may run inline or on a flush completion thread: transfer holder
  // release to the independent cleanup executor, never synchronously Close or
  // drain the callback's executor. Keep the writer and its dependencies alive
  // through callback completion.
  void FlushDirtyAsync(StatusCallback cb);

  void AcquireRef();

  // caller should ensure ReleaseRef called outside of lock
  void ReleaseRef();

  uint64_t Ino() const { return ino_; }

  // Sticky-broken status; absorbed from File::file_status_. Once set, all
  // subsequent Write / Flush via this writer return the broken status.
  Status GetStatus() const;
  void SetStatusIfBroken(const Status& s);
  void AbortAllChunks(const Status& s);

 private:
  friend class FileWriterTestPeer;
  friend class VFSAsyncFlushTest;
  friend void intrusive_ptr_add_ref(FileWriter* writer) {
    writer->AcquireRef();
  }
  friend void intrusive_ptr_release(FileWriter* writer) {
    writer->ReleaseRef();
  }

  void ReleaseWriteTicketRaw();
  void AcquireMetaExclusiveAsyncImpl(std::function<void(MetaExclusiveGuard)> cb,
                                     bool allow_owner_reentry);
  void MaybeDispatchNextExclusive();
  void DrainExclusiveWaitersLocked(std::unique_lock<std::mutex>& lock);
  void ReleaseMetaExclusiveAndRun(std::function<void()> cb);
  void ReleaseMetaExclusive();

  int32_t GetChunkSize() const;

  ChunkWriter* GetOrCreateChunkWriterLocked(int64_t chunk_index);
  void MarkAllChunksBrokenLocked(const Status& s);

  void OnFlushDone(uint64_t file_flush_id, uint64_t target_generation,
                   StatusCallback cb, Status status);
  VFSHub* vfs_hub_;
  const uint64_t ino_;
  const std::string uuid_;

  std::atomic<int64_t> refs_{0};

  // kGateExclusiveBit closes write admission. Low bits count active writers,
  // which must drain before a single metadata owner can enter. Reentrant
  // gate_owner_waiters_ take priority over gate_deferred_completions_, then
  // external gate_waiters_. Run callbacks outside gate_mutex_ so the owner
  // can reenter without waiting behind a caller blocked on its completion.
  static constexpr uint64_t kGateExclusiveBit = uint64_t{1} << 63;
  std::atomic<uint64_t> gate_state_{0};
  mutable std::mutex gate_mutex_;
  std::condition_variable gate_cv_;
  bool gate_exclusive_active_{false};
  bool gate_draining_{false};
  bool gate_running_completion_{false};
  std::thread::id gate_completion_owner_{};
  std::deque<std::function<void(MetaExclusiveGuard)>> gate_owner_waiters_;
  std::deque<std::function<void()>> gate_deferred_completions_;
  std::deque<std::function<void(MetaExclusiveGuard)>> gate_waiters_;

  std::atomic<bool> broken_{false};
  mutable std::mutex status_mutex_;
  Status file_status_;  // sticky after first error

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool closed_{false};
  bool close_complete_{false};
  int64_t writers_count_{0};
  int64_t inflight_flushes_{0};
  // Generations are a final-close invariant, not an exact account of what an
  // arbitrary concurrent Flush happened to include. Lifecycle owners must
  // quiesce writes, complete one final explicit Flush, and only then Close.
  uint64_t write_generation_{0};
  uint64_t flushed_generation_{0};

  // chunk_index -> chunk
  // chunk is used by file/file_flush_task/chunk_flush_task
  // owned by FileWriter
  std::unordered_map<int64_t, ChunkWriter*> chunk_writers_;
};

}  // namespace vfs
}  // namespace client
}  // namespace dingofs

#endif  // DINGOFS_CLIENT_VFS_DATA_WRITER_FILE_WRITER_H_
