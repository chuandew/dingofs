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

#ifndef DINGOFS_CLIENT_VFS_DATA_READER_FILE_READER_H_
#define DINGOFS_CLIENT_VFS_DATA_READER_FILE_READER_H_

#include <fmt/format.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

#include "absl/container/btree_map.h"
#include "client/vfs/data/reader/read_request.h"
#include "client/vfs/data/reader/readahead_policy.h"
#include "client/vfs/data_buffer.h"
#include "client/vfs/vfs.h"
#include "common/status.h"
#include "common/trace/context.h"

namespace dingofs {
namespace client {
namespace vfs {

class VFSHub;
class FileReaderTestPeer;

class FileReader {
 public:
  FileReader(VFSHub* hub, uint64_t fh, uint64_t ino);

  ~FileReader();

  void Close();

  void ReadAsync(ContextSPtr ctx, DataBuffer* data_buffer, int64_t size,
                 int64_t offset, std::atomic<bool>* cancelled, ReadCallback cb,
                 RegisterReadInterrupt on_wait = {});

  Status Read(ContextSPtr ctx, DataBuffer* data_buffer, int64_t size,
              int64_t offset, uint64_t* out_rsize);

  // Single-shot maintenance entry for the hub-level periodic scanner: runs
  // the idle readahead reclaim (ShrinkMem) once if the reader is still open.
  // Unlike the removed per-object periodic task, it never re-arms itself.
  // Safe to call concurrently with Close/Read; snapshot holders keep the
  // object alive, and the closing flag makes this a no-op after Close.
  void ShrinkIfOpen();

  // NOTE: if we manage filehandle by ino,
  // then write/commit_slice/fallocate/truncate/copyfile_range should call this
  void Invalidate(int64_t offset, int64_t size);

  void AcquireRef();

  // caller should ensure ReleaseRef called outside of lock
  void ReleaseRef();

  bool HasEverRead() const {
    return ever_read_.load(std::memory_order_seq_cst);
  }

  Ino GetIno() const { return ino_; }

  static constexpr uint8_t kMaxRefreshCount = 16;

 private:
  static constexpr size_t kMaxReadRequests = 64;
  struct AsyncRead;
  friend class VFSAsyncFlushTest;
  friend class FileReaderAsyncTest;
  friend class ReaderRegistryTest;
  friend class FileReaderTestPeer;
  friend class ReaderRegistryTaskTestPeer;

  friend void intrusive_ptr_add_ref(FileReader* reader) {
    reader->AcquireRef();
  }

  friend void intrusive_ptr_release(FileReader* reader) {
    reader->ReleaseRef();
  }

  Status GetAttr(ContextSPtr ctx, Attr* attr);

  void CheckPrefetch(ContextSPtr ctx, const Attr& attr,
                     const FileRange& frange);

  void ShrinkMem();

  int64_t TotalMem() const;
  int64_t UsedMem() const;
  double UsedRatio() const;

  void DoReadRequstInline(ContextSPtr ctx, ReadRequestSptr req);
  // Posts DoReadRequst to the read executor; takes no locks itself.
  void RunReadRequest(ContextSPtr ctx, ReadRequestSptr req);
  // Both submission paths enter these without mutex_ held.
  void OnReadRequestComplete(ContextSPtr ctx, ReadRequestSptr req, Status s);
  void DoReadRequst(ContextSPtr ctx, ReadRequestSptr req, ExecHint hint);

  // Caller must hold mutex_.
  ReadRequestSptr NewReadRequest(int64_t s, int64_t e);
  // Caller must hold mutex_.
  void DeleteReadRequestUnlock(ReadRequestSptr req);
  void DeleteReadRequest(ReadRequestSptr req);
  void ScheduleReadRequestCleanup(ReadRequestSptr req);

  // Caller must hold mutex_.
  void CheckReadahead(ContextSPtr ctx, const FileRange& frange, int64_t flen,
                      std::vector<ReadRequestSptr>& submit);
  // Caller must hold mutex_.
  void MakeReadahead(ContextSPtr ctx, const FileRange& frange,
                     std::vector<ReadRequestSptr>& submit);

  // Caller must hold mutex_.
  ReadRequestSptr FindCoveringRequest(const FileRange& frange);
  // Caller must hold mutex_.
  std::vector<int64_t> SplitRange(ContextSPtr ctx, const FileRange& frange);
  // Caller must hold mutex_.
  std::vector<PartialReadRequest> PrepareRequests(
      ContextSPtr ctx, const std::vector<int64_t>& ranges,
      std::vector<ReadRequestSptr>& submit);

  // Caller must hold mutex_.
  bool IsProtectedReq(const ReadRequestSptr& req) const;
  // Caller must hold mutex_.
  void CleanUpRequest(ContextSPtr ctx, const FileRange& frange,
                      std::vector<ReadRequestSptr>& retired);

  // Caller holds mutex_ and releases retired references after unlocking.
  void ReclaimIdleLocked(const FileRange& keep,
                         std::vector<ReadRequestSptr>& retired);

  void ReleasePartialRequests(const std::vector<PartialReadRequest>& reqs);
  bool AppendReady(const FileRange& range, IOBuffer* buffer);
  VFSHub* vfs_hub_;
  const uint64_t fh_;
  const uint64_t ino_;
  const std::string uuid_;
  const int32_t chunk_size_{0};
  const int32_t block_size_{0};

  std::atomic<int64_t> refs_{0};
  std::atomic<bool> ever_read_{false};

  // Guards the two warmup watermarks below: CheckPrefetch runs before Read
  // takes mutex_, and check-plus-advance must be atomic across readers.
  std::mutex intime_warmup_mutex_;
  uint64_t last_intime_warmup_mtime_{0};
  uint64_t last_intime_warmup_trigger_{0};

  std::atomic<bool> closing_{false};

  // Track active multi-slot snapshots. Each records the most recent
  // overlapping invalidation, so unrelated writes cannot evict its history.
  std::atomic<uint64_t> invalidate_epoch_{0};
  // Bumped on EOF-changing invalidations (truncate/collapse/O_TRUNC/rollback)
  // so GetAttr length snapshots and single-block reads recheck EOF without
  // retrying on unrelated range writes.
  std::atomic<uint64_t> size_invalidate_epoch_{0};
  struct ReadVersion {
    FileRange range;
    uint64_t last_invalidation;
  };
  std::vector<ReadVersion*> active_versions_;
  std::mutex mutex_;
  int64_t last_cleanup_sec_{0};
  std::unique_ptr<ReadaheadPoclicy> policy_;
  // TODO : use dec/inc refs
  // seq -> ReadRequestSptr
  absl::btree_map<int64_t, ReadRequestSptr> requests_;
};

}  // namespace vfs
}  // namespace client
}  // namespace dingofs

#endif  // DINGOFS_CLIENT_VFS_DATA_READER_FILE_READER_H_
