// Copyright (c) 2023 dingodb.com, Inc. All Rights Reserved
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef DINGOFS_SRC_CLIENT_VFS_META_MEMORY_H_
#define DINGOFS_SRC_CLIENT_VFS_META_MEMORY_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "absl/hash/hash.h"
#include "bthread/types.h"
#include "client/vfs/metasystem/meta_system.h"
#include "client/vfs/vfs_meta.h"
#include "common/trace/context.h"
#include "dingofs/mds.pb.h"
#include "json/value.h"

namespace dingofs {
namespace client {
namespace vfs {
namespace memory {

// for ReadDir/ReadDirPlus
class ReadDirStateMemo {
 public:
  ReadDirStateMemo();
  ~ReadDirStateMemo();

  struct State {
    std::string last_name;
    bool is_end{false};
  };

  uint64_t NewState();
  bool GetState(uint64_t fh, State& state);
  void UpdateState(uint64_t fh, const State& state);
  void DeleteState(uint64_t fh);

 private:
  std::atomic<uint64_t> id_generator_{1000};
  uint64_t GenID() { return id_generator_.fetch_add(1); }

  bthread_mutex_t mutex_;
  // fh: last dir/file name
  std::map<uint64_t, State> state_map_;
};

// for open file
class OpenFileMemo {
 public:
  OpenFileMemo();
  ~OpenFileMemo();

  struct State {
    uint32_t ref_count{0};
  };

  bool IsOpened(Ino ino);
  void Open(Ino ino);
  bool Close(Ino ino);  // True on last close.

 private:
  bthread_mutex_t mutex_;
  // ino: open file
  std::map<uint64_t, State> file_map_;
};

// for store file data
class DataStorage {
 public:
  DataStorage();
  ~DataStorage();

  struct DataBuffer {
    std::string data;
  };
  using DataBufferPtr = std::shared_ptr<DataBuffer>;

  Status Read(Ino ino, off_t off, size_t size, char* buf, size_t& rsize);
  Status Write(Ino ino, off_t off, const char* buf, size_t size);

  bool GetLength(Ino ino, size_t& length);

 private:
  DataBufferPtr GetDataBuffer(Ino ino);

  bthread_mutex_t mutex_;
  std::map<uint64_t, DataBufferPtr> data_map_;
};

class FileChunkMap {
 public:
  Status NewSliceId(uint64_t* id);

  Status Read(Ino ino, uint64_t index, std::vector<Slice>* slices);
  Status Write(Ino ino, uint64_t index, const std::vector<Slice>& slices);
  void Remove(Ino ino);
  void Truncate(Ino ino, uint64_t new_length, uint64_t chunk_size);

 private:
  friend class FileChunkMapTestPeer;

  struct Chunk {
    // chunk index -> slices
    std::map<uint64_t, std::vector<Slice>> slices;
  };

  static constexpr size_t kNumShards = 64;
  struct alignas(64) Shard {
    std::mutex mu;
    std::unordered_map<Ino, Chunk> chunk_map;
  };
  Shard& GetShard(Ino ino) {
    return shards_[absl::HashOf(ino) & (kNumShards - 1)];
  }

  std::array<Shard, kNumShards> shards_;
  std::atomic<uint64_t> slice_id_generator_{1000};
};

class MemoryMetaSystem;

class DirIterator;
using DirIteratorSPtr = std::shared_ptr<DirIterator>;

class DirIterator {
 public:
  DirIterator(MemoryMetaSystem* system, Ino ino)
      : ino_(ino), meta_system_(system) {}

  static DirIteratorSPtr New(MemoryMetaSystem* system, Ino ino) {
    return std::make_shared<DirIterator>(system, ino);
  }

  Status Seek();

  bool Valid(uint64_t offset) const { return offset < dir_entries_.size(); }

  DirEntry GetValueAt(uint64_t offset, bool with_attr);

  void SetDirEntries(std::vector<DirEntry>&& dir_entries);

  std::mutex& Mutex() { return mutex_; }

 private:
  std::mutex mutex_;

  Ino ino_{0};

  std::vector<DirEntry> dir_entries_;
  MemoryMetaSystem* meta_system_{nullptr};
};

class DirIteratorManager {
 public:
  DirIteratorManager();
  ~DirIteratorManager();

  void Put(uint64_t fh, DirIteratorSPtr dir_iterator);
  DirIteratorSPtr Get(uint64_t fh);
  void Delete(uint64_t fh);

 private:
  bthread_mutex_t mutex_;
  // fh -> DirIteratorSPtr
  std::map<uint64_t, DirIteratorSPtr> dir_iterator_map_;
};

class MemoryMetaSystem : public vfs::MetaSystem {
 public:
  explicit MemoryMetaSystem(std::string fs_name = "");
  ~MemoryMetaSystem() override;

  using PBInode = pb::mds::Inode;
  using PBDentry = pb::mds::Dentry;

  struct Dentry {
    PBDentry dentry;
    std::map<std::string, PBDentry> children;
  };

  struct ReadDirResult {
    PBDentry dentry;
    PBInode inode;
  };

  Status Init(bool skip_mount) override;
  bool SupportsCheckpoint() const override { return false; }
  void Stop(bool skip_unmount) override;

  bool Dump(ContextSPtr ctx, Json::Value& value) override;
  bool Dump(const DumpOption& options, Json::Value& value) override;
  bool Load(ContextSPtr ctx, const Json::Value& value) override;

  pb::mds::FsInfo GetFsInfo() { return fs_info_; }

  Status Lookup(ContextSPtr ctx, Ino parent, const std::string& name,
                Attr* attr) override;

  Status MkNod(ContextSPtr ctx, Ino parent, const std::string& name,
               uint32_t uid, uint32_t gid, uint32_t mode, uint64_t rdev,
               Attr* attr) override;

  Status Open(ContextSPtr ctx, Ino ino, int flags, uint64_t fh,
              bool* keep_cache) override;

  Status Create(ContextSPtr ctx, Ino parent, const std::string& name,
                uint32_t uid, uint32_t gid, uint32_t mode, int flags,
                Attr* attr, uint64_t fh) override;

  bool TryFlushLocal(ContextSPtr ctx, Ino ino, uint64_t fh,
                     Status* out) override;
  Status Flush(ContextSPtr ctx, Ino ino, uint64_t fh) override;

  Status Close(ContextSPtr ctx, Ino ino, uint64_t fh) override;

  bool TryReadSliceLocal(ContextSPtr ctx, Ino ino, uint64_t index, uint64_t fh,
                         std::vector<Slice>* slices, uint64_t* version,
                         Status* out) override;
  Status ReadSlice(ContextSPtr ctx, Ino ino, uint64_t index, uint64_t fh,
                   std::vector<Slice>* slices, uint64_t& version) override;
  bool TryNewSliceIdLocal(uint64_t* id) override;
  Status NewSliceId(ContextSPtr ctx, Ino ino, uint64_t* id) override;
  Status WriteSlice(ContextSPtr ctx, Ino ino, uint64_t index, uint64_t fh,
                    const std::vector<Slice>& slices) override;
  Status Write(ContextSPtr ctx, Ino ino, const char* buf, uint64_t offset,
               uint64_t size, uint64_t fh) override;

  Status MkDir(ContextSPtr ctx, Ino parent, const std::string& name,
               uint32_t uid, uint32_t gid, uint32_t mode, Attr* attr) override;

  Status RmDir(ContextSPtr ctx, Ino parent, const std::string& name) override;

  Status OpenDir(ContextSPtr ctx, Ino ino, uint64_t fh,
                 bool& need_cache) override;

  Status ReadDir(ContextSPtr ctx, Ino ino, uint64_t fh, uint64_t offset,
                 bool with_attr, ReadDirHandler handler,
                 uint32_t& count) override;

  Status ReleaseDir(ContextSPtr ctx, Ino ino, uint64_t fh) override;

  Status Link(ContextSPtr ctx, Ino ino, Ino new_parent,
              const std::string& new_name, Attr* attr) override;
  Status Unlink(ContextSPtr ctx, Ino parent, const std::string& name) override;
  Status Symlink(ContextSPtr ctx, Ino parent, const std::string& name,
                 uint32_t uid, uint32_t gid, const std::string& link,
                 Attr* att) override;
  Status ReadLink(ContextSPtr ctx, Ino ino, std::string* link) override;

  bool TryGetAttrLocal(ContextSPtr ctx, Ino ino, Attr* attr) override;
  Status GetAttr(ContextSPtr ctx, Ino ino, Attr* attr) override;
  Status SetAttr(ContextSPtr ctx, Ino ino, int set, const Attr& in_attr,
                 Attr* out_attr) override;
  Status Fallocate(ContextSPtr ctx, Ino ino, int mode, uint64_t offset,
                   uint64_t length) override;
  Status GetXattr(ContextSPtr ctx, Ino ino, const std::string& name,
                  std::string* value) override;
  Status SetXattr(ContextSPtr ctx, Ino ino, const std::string& name,
                  const std::string& value, int flags) override;
  Status RemoveXattr(ContextSPtr ctx, Ino ino,
                     const std::string& name) override;
  Status ListXattr(ContextSPtr ctx, Ino ino,
                   std::vector<std::string>* xattrs) override;

  Status Rename(ContextSPtr ctx, Ino old_parent, const std::string& old_name,
                Ino new_parent, const std::string& new_name) override;

  Status StatFs(ContextSPtr ctx, Ino ino, FsStat* fs_stat) override;

  Status GetFsInfo(ContextSPtr ctx, FsInfo* fs_info) override;

  bool GetDescription(Json::Value& value) override;
  bool GetSummary(Json::Value&) override { return true; }

 private:
  friend class DirIterator;

  const std::string fs_name_;
  pb::mds::FsInfo fs_info_;

  std::atomic<uint64_t> ino_generator_{1000};
  uint64_t GenIno() { return ino_generator_++; }

  void AddDentry(const Dentry& dentry);
  Status CreateFile(Ino parent, const std::string& name, uint32_t uid,
                    uint32_t gid, uint32_t mode, uint64_t rdev, bool open,
                    Attr* attr);

  Status RemoveChild(Ino parent, const std::string& name, bool directory);

  bool GetChildDentry(uint64_t parent_ino, const std::string& name,
                      PBDentry& dentry);
  bool GetAllChildDentry(uint64_t parent_ino,
                         std::vector<DirEntry>& dir_entries);

  void AddInode(const PBInode& inode);
  bool GetInode(Ino ino, PBInode& inode);

  void DecOrDeleteInodeNlink(Ino ino, uint32_t count = 1);
  void UpdateXAttr(Ino ino, const std::string& name, const std::string& value);
  void RemoveXAttr(Ino ino, const std::string& name);
  void UpdateInodeLength(Ino ino, size_t length);

  bthread_mutex_t mutex_;
  // parent_ino: dentry
  std::map<uint64_t, Dentry> dentry_map_;

  static constexpr size_t kInodeShards = 64;
  struct alignas(64) InodeShard {
    mutable std::shared_mutex mu;
    std::unordered_map<Ino, PBInode> inodes;
  };
  InodeShard& GetInodeShard(Ino ino) {
    return inode_shards_[absl::HashOf(ino) & (kInodeShards - 1)];
  }
  // Lock order: mutex_ (dentries) -> inode shard -> open memo or chunk
  // shard. Hold the inode lock across open count and link count changes.
  std::array<InodeShard, kInodeShards> inode_shards_;

  // for read dir
  ReadDirStateMemo read_dir_state_memo_;

  // for open file
  OpenFileMemo open_file_memo_;

  DirIteratorManager dir_iterator_manager_;

  // for store file data
  DataStorage data_storage_;

  FileChunkMap file_chunk_map_;
};

}  // namespace memory
}  // namespace vfs
}  // namespace client
}  // namespace dingofs

#endif  // DINGOFS_SRC_CLIENT_VFS_META_MEMORY_H_
