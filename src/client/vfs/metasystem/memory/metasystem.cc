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

#include "client/vfs/metasystem/memory/metasystem.h"

#include <fcntl.h>
#include <uuid/uuid.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

#include "bthread/mutex.h"
#include "client/vfs/common/helper.h"
#include "client/vfs/metasystem/mds/helper.h"
#include "client/vfs/vfs_meta.h"
#include "common/blockaccess/daos/daos_accesser.h"
#include "common/status.h"
#include "common/trace/context.h"
#include "dingofs/error.pb.h"
#include "dingofs/mds.pb.h"
#include "fmt/format.h"
#include "gflags/gflags.h"
#include "glog/logging.h"
#include "json/value.h"
#include "utils/uuid.h"

// Metadata stays in process. The mounted filesystem selects the data backend.
DEFINE_string(vfs_memory_fs_storage_type, "s3",
              "Memory FS backend: s3 or daos");
DEFINE_uint32(vfs_memory_fs_id, 10000, "Filesystem ID for memory metadata");
DEFINE_string(vfs_memory_fs_daos_sys, "", "DAOS system name");
DEFINE_string(vfs_memory_fs_daos_pool, "", "DAOS pool label or UUID");
DEFINE_string(vfs_memory_fs_daos_pool_uuid, "", "DAOS pool UUID");
DEFINE_string(vfs_memory_fs_daos_container, "", "DAOS container base label");
DEFINE_string(vfs_memory_fs_daos_container_uuid, "",
              "DAOS anchor container UUID");
DEFINE_string(vfs_memory_fs_daos_rp_oclass,
              dingofs::blockaccess::kDefaultDaosRpOclass, "DAOS replica class");
DEFINE_string(vfs_memory_fs_daos_ec_oclass,
              dingofs::blockaccess::kDaosEcOclassAuto, "DAOS EC class");
DEFINE_uint32(vfs_memory_fs_daos_ec_cell_sz,
              dingofs::blockaccess::kDefaultDaosEcCellSz, "DAOS EC cell bytes");
DEFINE_uint32(vfs_memory_fs_daos_shards,
              dingofs::blockaccess::kDefaultDaosObjShards,
              "DAOS object shards");
DEFINE_uint32(vfs_memory_fs_daos_buckets,
              dingofs::blockaccess::kDefaultDaosDkeyBuckets,
              "DAOS dkey buckets");
DEFINE_bool(vfs_memory_fs_daos_exclusive, true,
            "Use dedicated DAOS containers");
DEFINE_bool(vfs_memory_fs_daos_provision, true,
            "Provision DAOS containers or attach by UUID when false");
DEFINE_int32(vfs_memory_fs_daos_rd_fac, -1,
             "DAOS redundancy factor (-1 = auto)");
DEFINE_uint32(vfs_memory_fs_daos_rd_lvl,
              dingofs::blockaccess::kDefaultDaosRdLvl, "DAOS redundancy level");
DEFINE_string(vfs_memory_fs_daos_csum, dingofs::blockaccess::kDefaultDaosCsum,
              "DAOS checksum algorithm");
DEFINE_string(vfs_memory_fs_name, "dummy_fs",
              "Filesystem name reported in MemoryMetaSystem FsInfo");
DEFINE_string(vfs_memory_fs_s3_ak, "UAJ1WIVF3NM5XRIL0OU2",
              "S3 access key reported in MemoryMetaSystem FsInfo");
DEFINE_string(vfs_memory_fs_s3_sk, "X9MxdCZslPmXADljX140iiN6r81aGgCnO61wEA3L",
              "S3 secret key reported in MemoryMetaSystem FsInfo");
DEFINE_string(vfs_memory_fs_s3_endpoint, "http://10.220.68.19:80",
              "S3 endpoint reported in MemoryMetaSystem FsInfo");
DEFINE_string(vfs_memory_fs_s3_bucket, "dummy-fs",
              "S3 bucket name reported in MemoryMetaSystem FsInfo");

static const uint64_t kRootIno = 1;
static const uint64_t kDefaultBlockSize = 4 * 1024 * 1024;
static const uint64_t kDefaultChunkSize = 64 * 1024 * 1024;

namespace dingofs {
namespace client {
namespace vfs {
namespace memory {

ReadDirStateMemo::ReadDirStateMemo() {
  CHECK(bthread_mutex_init(&mutex_, nullptr) == 0) << "init mutex fail.";
}

ReadDirStateMemo::~ReadDirStateMemo() {
  CHECK(bthread_mutex_destroy(&mutex_) == 0) << "destroy mutex fail.";
}

uint64_t ReadDirStateMemo::NewState() {
  BAIDU_SCOPED_LOCK(mutex_);

  uint64_t id = GenID();
  state_map_[id] = State{};

  return id;
}

bool ReadDirStateMemo::GetState(uint64_t fh, ReadDirStateMemo::State& state) {
  BAIDU_SCOPED_LOCK(mutex_);

  auto it = state_map_.find(fh);
  if (it == state_map_.end()) {
    return false;
  }

  state = it->second;

  return true;
}

void ReadDirStateMemo::UpdateState(uint64_t fh,
                                   const ReadDirStateMemo::State& state) {
  BAIDU_SCOPED_LOCK(mutex_);

  auto it = state_map_.find(fh);
  if (it != state_map_.end()) {
    it->second = state;
  }
}

void ReadDirStateMemo::DeleteState(uint64_t fh) {
  BAIDU_SCOPED_LOCK(mutex_);

  state_map_.erase(fh);
}

OpenFileMemo::OpenFileMemo() {
  CHECK(bthread_mutex_init(&mutex_, nullptr) == 0) << "init mutex fail.";
}
OpenFileMemo::~OpenFileMemo() {
  CHECK(bthread_mutex_destroy(&mutex_) == 0) << "destroy mutex fail.";
}

bool OpenFileMemo::IsOpened(Ino ino) {
  BAIDU_SCOPED_LOCK(mutex_);

  auto iter = file_map_.find(ino);
  return iter != file_map_.end();
}

void OpenFileMemo::Open(Ino ino) {
  BAIDU_SCOPED_LOCK(mutex_);

  auto iter = file_map_.find(ino);
  if (iter != file_map_.end()) {
    iter->second.ref_count++;
    return;
  }

  State state;
  state.ref_count = 1;
  file_map_[ino] = state;
}

bool OpenFileMemo::Close(Ino ino) {
  BAIDU_SCOPED_LOCK(mutex_);

  auto iter = file_map_.find(ino);
  if (iter == file_map_.end()) return false;

  CHECK_GT(iter->second.ref_count, 0);
  if (--iter->second.ref_count != 0) return false;
  file_map_.erase(iter);
  return true;
}

DataStorage::DataStorage() {
  CHECK(bthread_mutex_init(&mutex_, nullptr) == 0) << "init mutex fail.";
}

DataStorage::~DataStorage() {
  CHECK(bthread_mutex_destroy(&mutex_) == 0) << "destroy mutex fail.";
}

DataStorage::DataBufferPtr DataStorage::GetDataBuffer(Ino ino) {
  BAIDU_SCOPED_LOCK(mutex_);

  DataBufferPtr buffer;
  auto it = data_map_.find(ino);
  if (it == data_map_.end()) {
    buffer = std::make_shared<DataBuffer>();
    data_map_[ino] = buffer;
  } else {
    buffer = it->second;
  }

  CHECK(buffer != nullptr) << "data buffer is nullptr.";

  return buffer;
}

Status DataStorage::Read(Ino ino, off_t off, size_t size, char* buf,
                         size_t& rsize) {
  DataBufferPtr buffer = GetDataBuffer(ino);

  if (off >= buffer->data.size()) {
    return Status::Internal(pb::error::EOUT_OF_RANGE, "offset is out of range");
  }

  rsize = std::min(size, buffer->data.size() - off);
  memcpy(buf, buffer->data.data() + off, rsize);

  return Status::OK();
}

Status DataStorage::Write(Ino ino, off_t off, const char* buf, size_t size) {
  DataBufferPtr buffer = GetDataBuffer(ino);
  std::string& data = buffer->data;

  if (off + size > data.size()) {
    data.resize(off + size);
  }

  memcpy(data.data() + off, buf, size);

  return Status::OK();
}
bool DataStorage::GetLength(Ino ino, size_t& length) {
  BAIDU_SCOPED_LOCK(mutex_);

  auto it = data_map_.find(ino);
  if (it == data_map_.end()) {
    return false;
  }

  length = it->second->data.size();

  return true;
}

Status FileChunkMap::NewSliceId(uint64_t* id) {
  *id = slice_id_generator_.fetch_add(1, std::memory_order_relaxed);
  return Status::OK();
}

Status FileChunkMap::Read(Ino ino, uint64_t index, std::vector<Slice>* slices) {
  auto& shard = GetShard(ino);
  std::lock_guard lock(shard.mu);

  auto it = shard.chunk_map.find(ino);
  if (it == shard.chunk_map.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found chunk");
  }

  const auto slice_it = it->second.slices.find(index);
  if (slice_it == it->second.slices.end()) {
    slices->clear();
    return Status::OK();
  }
  *slices = slice_it->second;

  return Status::OK();
}

Status FileChunkMap::Write(Ino ino, uint64_t index,
                           const std::vector<Slice>& slices) {
  auto& shard = GetShard(ino);
  std::lock_guard lock(shard.mu);
  auto& dest = shard.chunk_map[ino].slices[index];
  dest.insert(dest.end(), slices.begin(), slices.end());

  return Status::OK();
}

void FileChunkMap::Remove(Ino ino) {
  auto& shard = GetShard(ino);
  std::lock_guard lock(shard.mu);
  shard.chunk_map.erase(ino);
}

void FileChunkMap::Truncate(Ino ino, uint64_t new_length, uint64_t chunk_size) {
  auto& shard = GetShard(ino);
  std::lock_guard lock(shard.mu);
  auto it = shard.chunk_map.find(ino);
  if (it == shard.chunk_map.end()) return;

  auto& chunks = it->second.slices;
  const uint64_t keep_chunk = new_length / chunk_size;
  const uint64_t keep_pos = new_length % chunk_size;
  chunks.erase(keep_pos ? chunks.upper_bound(keep_chunk)
                        : chunks.lower_bound(keep_chunk),
               chunks.end());
  if (keep_pos == 0) return;
  auto tail = chunks.find(keep_chunk);
  if (tail == chunks.end()) return;
  // Mask the discarded suffix even if a later grow covers the whole chunk.
  Slice zero;
  zero.pos = static_cast<int32_t>(keep_pos);
  zero.len = static_cast<int32_t>(chunk_size - keep_pos);
  tail->second.push_back(zero);
}

MemoryMetaSystem::MemoryMetaSystem(std::string fs_name)
    : fs_name_(std::move(fs_name)) {
  CHECK(bthread_mutex_init(&mutex_, nullptr) == 0) << "init mutex fail.";
}

MemoryMetaSystem::~MemoryMetaSystem() {
  CHECK(bthread_mutex_destroy(&mutex_) == 0) << "destroy mutex fail.";
}

static Status SetDaosStorageInfo(pb::mds::FsInfo& fs_info) {
  blockaccess::DaosOptions opts;
  opts.fs_id = fs_info.fs_id();
  opts.fs_name = fs_info.fs_name();
  opts.sys = FLAGS_vfs_memory_fs_daos_sys;
  opts.pool = FLAGS_vfs_memory_fs_daos_pool;
  opts.pool_uuid = FLAGS_vfs_memory_fs_daos_pool_uuid;
  opts.container = FLAGS_vfs_memory_fs_daos_container;
  opts.container_uuid = FLAGS_vfs_memory_fs_daos_container_uuid;
  opts.rp_oclass = FLAGS_vfs_memory_fs_daos_rp_oclass;
  opts.ec_oclass = FLAGS_vfs_memory_fs_daos_ec_oclass;
  opts.ec_cell_sz = FLAGS_vfs_memory_fs_daos_ec_cell_sz;
  opts.obj_shards = FLAGS_vfs_memory_fs_daos_shards;
  opts.dkey_buckets = FLAGS_vfs_memory_fs_daos_buckets;
  opts.exclusive_container = FLAGS_vfs_memory_fs_daos_exclusive;
  opts.rd_lvl = FLAGS_vfs_memory_fs_daos_rd_lvl;
  opts.csum = FLAGS_vfs_memory_fs_daos_csum;
  if (opts.fs_id == 0 || FLAGS_vfs_memory_fs_daos_rd_fac < -1) {
    return Status::InvalidParam("invalid DAOS fs_id or rd_fac");
  }
  if (FLAGS_vfs_memory_fs_daos_rd_fac >= 0) {
    opts.rd_fac = FLAGS_vfs_memory_fs_daos_rd_fac;
    opts.rd_fac_set = true;
  }

  if (FLAGS_vfs_memory_fs_daos_provision) {
    DINGOFS_RETURN_NOT_OK(
        blockaccess::ProvisionDaosContainerForCreateFs(&opts, nullptr));
  } else {
    uuid_t uuid;
    if (uuid_parse(opts.container_uuid.c_str(), uuid) != 0 ||
        (!opts.pool_uuid.empty() &&
         uuid_parse(opts.pool_uuid.c_str(), uuid) != 0)) {
      return Status::InvalidParam("invalid DAOS container or pool UUID");
    }
    std::string error;
    if (!blockaccess::NormalizeAndValidateDaosLayout(&opts, &error)) {
      return Status::InvalidParam(error);
    }
    // Only provisioning can resolve AUTO against the pool topology.
    if (blockaccess::IsDaosEcOclassAuto(opts.ec_oclass)) {
      return Status::InvalidParam("DAOS attach requires an EC class or NONE");
    }
  }
  fs_info.set_fs_type(pb::mds::FsType::DAOS);
  meta::Helper::SetDaosInfo(opts, fs_info.mutable_extra()->mutable_daos_info());
  return Status::OK();
}

static Status GenFsInfo(const std::string& fs_name, pb::mds::FsInfo& fs_info) {
  fs_info.set_fs_id(FLAGS_vfs_memory_fs_id);
  fs_info.set_fs_name(!fs_name.empty() ? fs_name : FLAGS_vfs_memory_fs_name);
  fs_info.set_block_size(kDefaultBlockSize);
  fs_info.set_chunk_size(kDefaultChunkSize);
  fs_info.set_owner("dengzihui");
  fs_info.set_capacity(INT64_MAX);
  fs_info.set_recycle_time_hour(24);
  fs_info.set_uuid(utils::GenerateUUID());

  fs_info.set_status(pb::mds::FsStatus::NORMAL);

  if (FLAGS_vfs_memory_fs_storage_type == "daos") {
    return SetDaosStorageInfo(fs_info);
  }
  if (FLAGS_vfs_memory_fs_storage_type != "s3") {
    return Status::InvalidParam("vfs_memory_fs_storage_type must be s3 or daos");
  }
  fs_info.set_fs_type(pb::mds::FsType::S3);
  auto* s3_info = fs_info.mutable_extra()->mutable_s3_info();
  s3_info->set_ak(FLAGS_vfs_memory_fs_s3_ak);
  s3_info->set_sk(FLAGS_vfs_memory_fs_s3_sk);
  s3_info->set_endpoint(FLAGS_vfs_memory_fs_s3_endpoint);
  s3_info->set_bucketname(FLAGS_vfs_memory_fs_s3_bucket);

  return Status::OK();
}

// root inode mode: S_IFDIR | 01777
static MemoryMetaSystem::PBInode GenInode(uint32_t fs_id, Ino ino,
                                          pb::mds::FileType type) {
  MemoryMetaSystem::PBInode inode;
  inode.set_ino(ino);
  inode.set_fs_id(fs_id);
  inode.set_mode(S_IFDIR | S_IRUSR | S_IWUSR | S_IRGRP | S_IXUSR | S_IWGRP |
                 S_IXGRP | S_IROTH | S_IWOTH | S_IXOTH);
  inode.set_uid(0);
  inode.set_gid(0);
  inode.set_rdev(0);
  inode.set_type(type);

  uint64_t now_timestamp = CurrentTimestamp();

  inode.set_atime(now_timestamp);
  inode.set_mtime(now_timestamp);
  inode.set_ctime(now_timestamp);

  if (type == pb::mds::FileType::DIRECTORY) {
    inode.set_length(4096);
    inode.set_nlink(2);
  } else {
    inode.set_length(0);
    inode.set_nlink(1);
  }

  return inode;
}

static MemoryMetaSystem::PBDentry GenDentry(uint32_t fs_id, Ino parent_ino,
                                            Ino ino, const std::string& name,
                                            pb::mds::FileType type) {
  MemoryMetaSystem::PBDentry dentry;
  dentry.set_ino(ino);
  dentry.set_name(name);
  dentry.set_parent(parent_ino);
  dentry.set_fs_id(fs_id);
  dentry.set_type(type);

  return dentry;
}

Status MemoryMetaSystem::Init(bool /*skip_mount*/) {
  // create fs
  pb::mds::FsInfo info;
  DINGOFS_RETURN_NOT_OK(GenFsInfo(fs_name_, info));
  fs_info_ = std::move(info);

  // create root inode
  auto inode =
      GenInode(fs_info_.fs_id(), kRootIno, pb::mds::FileType::DIRECTORY);

  // create root dentry
  auto pb_dentry = GenDentry(fs_info_.fs_id(), 0, inode.ino(), "/",
                             pb::mds::FileType::DIRECTORY);

  Dentry dentry;
  dentry.dentry = pb_dentry;

  LOG(INFO) << fmt::format("root ino: {}", inode.ShortDebugString());

  AddInode(inode);
  AddDentry(dentry);

  return Status::OK();
}

void MemoryMetaSystem::Stop(bool /*skip_unmount*/) {}

bool MemoryMetaSystem::Dump(ContextSPtr ctx, Json::Value& value) {
  // Implement your dump logic here
  return true;
}

bool MemoryMetaSystem::Dump(const DumpOption& options, Json::Value& value) {
  // Implement your dump logic here
  return true;
}

bool MemoryMetaSystem::Load(ContextSPtr ctx, const Json::Value& value) {
  // Implement your load logic here
  return true;
}

static FileType ToFileType(pb::mds::FileType type) {
  switch (type) {
    case pb::mds::FileType::FILE:
      return FileType::kFile;

    case pb::mds::FileType::DIRECTORY:
      return FileType::kDirectory;

    case pb::mds::FileType::SYM_LINK:
      return FileType::kSymlink;

    default:
      CHECK(false) << "unknown file type: " << type;
  }
}

static Attr ToAttr(const pb::mds::Inode& inode) {
  Attr attr;
  attr.ino = inode.ino();
  attr.length = inode.length();
  attr.atime = inode.atime();
  attr.mtime = inode.mtime();
  attr.ctime = inode.ctime();
  attr.uid = inode.uid();
  attr.gid = inode.gid();
  attr.mode = inode.mode();
  attr.nlink = inode.nlink();
  attr.type = ToFileType(inode.type());
  attr.rdev = inode.rdev();

  return attr;
}

Status MemoryMetaSystem::Lookup(ContextSPtr ctx, Ino parent,
                                const std::string& name, Attr* attr) {
  PBDentry dentry;
  if (!GetChildDentry(parent, name, dentry)) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found dentry");
  }

  PBInode inode;
  if (!GetInode(dentry.ino(), inode)) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found dentry");
  }

  *attr = ToAttr(inode);

  return Status::OK();
}

Status MemoryMetaSystem::MkNod(ContextSPtr ctx, Ino parent,
                               const std::string& name, uint32_t uid,
                               uint32_t gid, uint32_t mode, uint64_t rdev,
                               Attr* attr) {
  return CreateFile(parent, name, uid, gid, mode, rdev, /*open=*/false, attr);
}

Status MemoryMetaSystem::CreateFile(Ino parent, const std::string& name,
                                    uint32_t uid, uint32_t gid, uint32_t mode,
                                    uint64_t rdev, bool open, Attr* attr) {
  uint32_t fs_id = fs_info_.fs_id();

  BAIDU_SCOPED_LOCK(mutex_);
  auto it = dentry_map_.find(parent);
  if (it == dentry_map_.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found parent dentry");
  }
  auto& children = it->second.children;
  if (children.count(name)) {
    return Status::Exist(pb::error::EEXISTED, "file exists");
  }

  Ino ino = GenIno();
  auto inode = GenInode(fs_id, ino, pb::mds::FileType::FILE);
  inode.set_mode(S_IFREG | mode);
  inode.set_uid(uid);
  inode.set_gid(gid);
  inode.set_rdev(rdev);

  auto& shard = GetInodeShard(ino);
  std::unique_lock lock(shard.mu);
  shard.inodes.emplace(ino, inode);
  if (open) open_file_memo_.Open(ino);
  children.emplace(
      name, GenDentry(fs_id, parent, ino, name, pb::mds::FileType::FILE));

  *attr = ToAttr(inode);

  return Status::OK();
}

Status MemoryMetaSystem::Open(ContextSPtr ctx, Ino ino, int flags, uint64_t fh,
                              bool*) {
  auto& shard = GetInodeShard(ino);
  std::unique_lock write_lock(shard.mu, std::defer_lock);
  std::shared_lock read_lock(shard.mu, std::defer_lock);
  if (flags & O_TRUNC) {
    write_lock.lock();
  } else {
    read_lock.lock();
  }
  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }
  if (it->second.type() == pb::mds::FileType::DIRECTORY) {
    return Status::IsDirectory("cannot open directory as file");
  }
  if (flags & O_TRUNC) {
    file_chunk_map_.Truncate(ino, 0, fs_info_.chunk_size());
    const uint64_t now = CurrentTimestamp();
    it->second.set_length(0);
    it->second.set_mtime(now);
    it->second.set_ctime(now);
  }
  open_file_memo_.Open(ino);
  return Status::OK();
}

Status MemoryMetaSystem::Create(ContextSPtr ctx, Ino parent,
                                const std::string& name, uint32_t uid,
                                uint32_t gid, uint32_t mode, int flags,
                                Attr* attr, uint64_t fh) {
  return CreateFile(parent, name, uid, gid, mode, 0, /*open=*/true, attr);
}

bool MemoryMetaSystem::TryFlushLocal(ContextSPtr, Ino, uint64_t, Status* out) {
  *out = Status::OK();
  return true;
}

Status MemoryMetaSystem::Flush(ContextSPtr ctx, Ino ino, uint64_t fh) {
  return Status::OK();
}

Status MemoryMetaSystem::Close(ContextSPtr ctx, Ino ino, uint64_t fh) {
  auto& shard = GetInodeShard(ino);
  std::unique_lock lock(shard.mu);
  if (!open_file_memo_.Close(ino)) return Status::OK();
  auto it = shard.inodes.find(ino);
  if (it != shard.inodes.end() && it->second.nlink() == 0) {
    file_chunk_map_.Remove(ino);
    shard.inodes.erase(it);
  }

  return Status::OK();
}

bool MemoryMetaSystem::TryReadSliceLocal(ContextSPtr ctx, Ino ino,
                                         uint64_t index, uint64_t fh,
                                         std::vector<Slice>* slices,
                                         uint64_t* version, Status* out) {
  *out = ReadSlice(ctx, ino, index, fh, slices, *version);
  return true;
}

Status MemoryMetaSystem::ReadSlice(ContextSPtr ctx, Ino ino, uint64_t index,
                                   uint64_t fh, std::vector<Slice>* slices,
                                   uint64_t& version) {
  version = 0;
  Status status = file_chunk_map_.Read(ino, index, slices);
  if (!status.IsNotFound()) return status;

  // A sparse file can grow without ever allocating a chunk.
  const auto& shard = GetInodeShard(ino);
  std::shared_lock lock(shard.mu);
  if (!shard.inodes.count(ino)) return status;
  slices->clear();
  return Status::OK();
}

bool MemoryMetaSystem::TryNewSliceIdLocal(uint64_t* id) {
  return file_chunk_map_.NewSliceId(id).ok();
}

Status MemoryMetaSystem::NewSliceId(ContextSPtr ctx, Ino ino, uint64_t* id) {
  return file_chunk_map_.NewSliceId(id);
}

Status MemoryMetaSystem::WriteSlice(ContextSPtr ctx, Ino ino, uint64_t index,
                                    uint64_t fh,
                                    const std::vector<Slice>& slices) {
  const uint64_t chunk_start = index * fs_info_.chunk_size();
  uint64_t new_max_length = 0;
  for (const auto& slice : slices) {
    new_max_length =
        std::max(new_max_length,
                 chunk_start + static_cast<uint64_t>(slice.pos) + slice.len);
  }

  auto& shard = GetInodeShard(ino);
  std::unique_lock lock(shard.mu);
  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }
  DINGOFS_RETURN_NOT_OK(file_chunk_map_.Write(ino, index, slices));
  auto& inode = it->second;
  const uint64_t now = CurrentTimestamp();
  inode.set_mtime(now);
  inode.set_ctime(now);
  inode.set_length(std::max(inode.length(), new_max_length));
  return Status::OK();
}

Status MemoryMetaSystem::Write(ContextSPtr ctx, Ino ino, const char* buf,
                               uint64_t offset, uint64_t size, uint64_t fh) {
  const uint64_t end = size > UINT64_MAX - offset ? UINT64_MAX : offset + size;
  auto& shard = GetInodeShard(ino);
  {
    std::shared_lock lock(shard.mu);
    auto it = shard.inodes.find(ino);
    if (it == shard.inodes.end()) {
      return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
    }
    if (end <= it->second.length()) return Status::OK();
  }

  // Publish logical EOF for the next append before WriteSlice runs.
  std::unique_lock lock(shard.mu);
  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }
  if (end > it->second.length()) it->second.set_length(end);
  return Status::OK();
}

Status MemoryMetaSystem::MkDir(ContextSPtr ctx, Ino parent,
                               const std::string& name, uint32_t uid,
                               uint32_t gid, uint32_t mode, Attr* attr) {
  uint32_t fs_id = fs_info_.fs_id();

  BAIDU_SCOPED_LOCK(mutex_);
  auto it = dentry_map_.find(parent);
  if (it == dentry_map_.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found parent dentry");
  }
  auto& children = it->second.children;
  if (children.count(name)) {
    return Status::Exist(pb::error::EEXISTED, "dir exists");
  }

  Ino ino = GenIno();
  auto inode = GenInode(fs_id, ino, pb::mds::FileType::DIRECTORY);
  inode.set_mode(S_IFDIR | mode);
  inode.set_uid(uid);
  inode.set_gid(gid);

  auto pb_dentry =
      GenDentry(fs_id, parent, ino, name, pb::mds::FileType::DIRECTORY);

  AddInode(inode);
  dentry_map_[ino].dentry = pb_dentry;
  children.emplace(name, std::move(pb_dentry));

  *attr = ToAttr(inode);

  return Status::OK();
}

Status MemoryMetaSystem::RmDir(ContextSPtr ctx, Ino parent,
                               const std::string& name) {
  return RemoveChild(parent, name, /*directory=*/true);
}

Status MemoryMetaSystem::OpenDir(ContextSPtr ctx, Ino ino, uint64_t fh,
                                 bool& need_cache) {
  auto dir_iterator = std::make_shared<DirIterator>(this, ino);
  auto status = dir_iterator->Seek();
  if (!status.ok()) {
    LOG(ERROR) << fmt::format("[meta.dummy] OpenDir ino({}) fail, error: {}.",
                              ino, status.ToString());
    return status;
  }

  dir_iterator_manager_.Put(fh, dir_iterator);

  return Status::OK();
}

Status MemoryMetaSystem::ReadDir(ContextSPtr ctx, Ino, uint64_t fh,
                                 uint64_t offset, bool with_attr,
                                 ReadDirHandler handler, uint32_t& count) {
  auto dir_iterator = dir_iterator_manager_.Get(fh);
  CHECK(dir_iterator != nullptr) << "dir_iterator is null";

  std::lock_guard<std::mutex> lock(dir_iterator->Mutex());

  while (dir_iterator->Valid(offset)) {
    DirEntry entry = dir_iterator->GetValueAt(offset++, with_attr);
    if (!handler(entry, offset)) break;
    ++count;
  }

  return Status::OK();
}

Status MemoryMetaSystem::ReleaseDir(ContextSPtr ctx, Ino, uint64_t fh) {
  dir_iterator_manager_.Delete(fh);
  return Status::OK();
}

Status MemoryMetaSystem::Link(ContextSPtr ctx, Ino ino, Ino new_parent,
                              const std::string& new_name, Attr* attr) {
  BAIDU_SCOPED_LOCK(mutex_);
  auto parent_it = dentry_map_.find(new_parent);
  if (parent_it == dentry_map_.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found parent dentry");
  }
  auto& children = parent_it->second.children;
  if (children.count(new_name)) {
    return Status::Exist(pb::error::EEXISTED, "file exists");
  }

  auto& shard = GetInodeShard(ino);
  std::unique_lock lock(shard.mu);
  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }
  auto& inode = it->second;
  if (inode.type() == pb::mds::FileType::DIRECTORY) {
    return Status::IsDirectory("cannot link directory");
  }
  if (inode.type() != pb::mds::FileType::FILE) {
    return Status::Internal(pb::error::ENOT_FILE, "not file type");
  }

  inode.set_nlink(inode.nlink() + 1);
  *attr = ToAttr(inode);
  children.emplace(new_name, GenDentry(fs_info_.fs_id(), new_parent, ino,
                                       new_name, inode.type()));
  return Status::OK();
}

Status MemoryMetaSystem::Unlink(ContextSPtr ctx, Ino parent,
                                const std::string& name) {
  return RemoveChild(parent, name, /*directory=*/false);
}

Status MemoryMetaSystem::Symlink(ContextSPtr ctx, Ino parent,
                                 const std::string& name, uint32_t uid,
                                 uint32_t gid, const std::string& link,
                                 Attr* attr) {
  BAIDU_SCOPED_LOCK(mutex_);
  auto parent_it = dentry_map_.find(parent);
  if (parent_it == dentry_map_.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found parent dentry");
  }
  auto& children = parent_it->second.children;
  if (children.count(name)) {
    return Status::Exist(pb::error::EEXISTED, "file exists");
  }

  auto pb_dentry = GenDentry(fs_info_.fs_id(), parent, GenIno(), name,
                             pb::mds::FileType::SYM_LINK);
  auto inode =
      GenInode(fs_info_.fs_id(), pb_dentry.ino(), pb::mds::FileType::SYM_LINK);
  inode.set_mode(S_IFLNK | 0777);
  inode.set_uid(uid);
  inode.set_gid(gid);
  inode.set_symlink(link);

  AddInode(inode);
  children.emplace(name, std::move(pb_dentry));

  *attr = ToAttr(inode);

  return Status::OK();
}

Status MemoryMetaSystem::ReadLink(ContextSPtr ctx, Ino ino, std::string* link) {
  PBInode inode;
  if (!GetInode(ino, inode)) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }

  if (inode.type() != pb::mds::FileType::SYM_LINK) {
    return Status::Internal(pb::error::ENOT_SYMLINK, "not symlink type");
  }

  *link = inode.symlink();

  return Status::OK();
}

bool MemoryMetaSystem::TryGetAttrLocal(ContextSPtr ctx, Ino ino, Attr* attr) {
  const auto& shard = GetInodeShard(ino);
  std::shared_lock lock(shard.mu);
  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) return false;
  *attr = ToAttr(it->second);
  return true;
}

Status MemoryMetaSystem::GetAttr(ContextSPtr ctx, Ino ino, Attr* attr) {
  const auto& shard = GetInodeShard(ino);
  std::shared_lock lock(shard.mu);
  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }

  VLOG(9) << fmt::format("ino: {}", it->second.ShortDebugString());

  *attr = ToAttr(it->second);

  return Status::OK();
}

Status MemoryMetaSystem::SetAttr(ContextSPtr ctx, Ino ino, int set,
                                 const Attr& attr, Attr* out_attr) {
  auto& shard = GetInodeShard(ino);
  std::unique_lock lock(shard.mu);
  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }
  auto& inode = it->second;
  if (set & kSetAttrMode) inode.set_mode(attr.mode);
  if (set & kSetAttrUid) inode.set_uid(attr.uid);
  if (set & kSetAttrGid) inode.set_gid(attr.gid);
  if (set & (kSetAttrKillSuid | kSetAttrKillPriv)) {
    inode.set_mode(inode.mode() & ~S_ISUID);
  }
  if (set & (kSetAttrKillSgid | kSetAttrKillPriv)) {
    inode.set_mode(inode.mode() & ~S_ISGID);
  }

  const uint64_t now = CurrentTimestamp();
  if (set & kSetAttrAtime) {
    inode.set_atime(attr.atime);
  } else if (set & kSetAttrAtimeNow) {
    inode.set_atime(now);
  }
  if (set & kSetAttrMtime) {
    inode.set_mtime(attr.mtime);
  } else if (set & kSetAttrMtimeNow) {
    inode.set_mtime(now);
  }
  inode.set_ctime((set & kSetAttrCtime) ? attr.ctime : now);

  if (set & kSetAttrSize) {
    if (attr.length < inode.length()) {
      file_chunk_map_.Truncate(ino, attr.length, fs_info_.chunk_size());
    }
    inode.set_length(attr.length);
  }
  *out_attr = ToAttr(inode);

  return Status::OK();
}

Status MemoryMetaSystem::Fallocate(ContextSPtr /*ctx*/, Ino ino, int mode,
                                   uint64_t offset, uint64_t length) {
  // Supported: plain allocate (0), KEEP_SIZE (0x01), PUNCH_HOLE (0x02),
  // ZERO_RANGE (0x10) and valid combinations.
  constexpr int kSupported = 0x01 | 0x02 | 0x10;
  if ((mode & ~kSupported) != 0) {
    return Status::NotSupport(
        fmt::format("fallocate mode({}) not supported", mode));
  }
  if (length == 0) return Status::OK();

  if (length > std::numeric_limits<uint64_t>::max() - offset) {
    return Status::InvalidParam("fallocate range overflow");
  }
  const bool zero_range = (mode & 0x10) != 0;
  const bool punch_hole = (mode & 0x02) != 0;
  const bool keep_size = (mode & 0x01) != 0;
  if (punch_hole && !keep_size) {
    return Status::InvalidParam("PUNCH_HOLE requires KEEP_SIZE");
  }

  auto& shard = GetInodeShard(ino);
  std::unique_lock lock(shard.mu);
  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }
  auto& inode = it->second;
  const uint64_t end = offset + length;
  bool modified = false;
  if (punch_hole || zero_range) {
    const uint64_t chunk_size = fs_info_.chunk_size();
    const uint64_t limit = keep_size ? std::min(inode.length(), end) : end;
    modified = offset < limit;
    for (uint64_t cursor = offset; cursor < limit;) {
      const uint64_t pos = cursor % chunk_size;
      const uint64_t delta = std::min(limit - cursor, chunk_size - pos);
      Slice zero;
      zero.pos = static_cast<int32_t>(pos);
      zero.len = static_cast<int32_t>(delta);
      DINGOFS_RETURN_NOT_OK(
          file_chunk_map_.Write(ino, cursor / chunk_size, {zero}));
      cursor += delta;
    }
  }

  if (!keep_size && end > inode.length()) {
    inode.set_length(end);
    modified = true;
  }
  if (modified) {
    const uint64_t now = CurrentTimestamp();
    inode.set_mtime(now);
    inode.set_ctime(now);
  }

  return Status::OK();
}

Status MemoryMetaSystem::GetXattr(ContextSPtr ctx, Ino ino,
                                  const std::string& name, std::string* value) {
  PBInode inode;
  if (!GetInode(ino, inode)) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }

  const auto& xattrs = inode.xattrs();
  auto it = xattrs.find(name);
  if (it != xattrs.end()) {
    *value = it->second;
  }

  return Status::OK();
}

Status MemoryMetaSystem::SetXattr(ContextSPtr ctx, Ino ino,
                                  const std::string& name,
                                  const std::string& value, int flags) {
  PBInode inode;
  if (!GetInode(ino, inode)) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }

  UpdateXAttr(ino, name, value);

  return Status::OK();
}

Status MemoryMetaSystem::RemoveXattr(ContextSPtr ctx, Ino ino,
                                     const std::string& name) {
  PBInode inode;
  if (!GetInode(ino, inode)) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }

  RemoveXAttr(ino, name);

  return Status::OK();
}

Status MemoryMetaSystem::ListXattr(ContextSPtr ctx, Ino ino,
                                   std::vector<std::string>* xattrs) {
  PBInode inode;
  if (!GetInode(ino, inode)) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found inode");
  }

  for (const auto& [name, value] : inode.xattrs()) {
    xattrs->push_back(name);
  }

  return Status::OK();
}

Status MemoryMetaSystem::Rename(ContextSPtr ctx, Ino old_parent,
                                const std::string& old_name, Ino new_parent,
                                const std::string& new_name) {
  return Status::Internal(pb::error::ENOT_SUPPORT, "not support");
}

Status MemoryMetaSystem::StatFs(ContextSPtr ctx, Ino ino, FsStat* fs_stat) {
  fs_stat->max_bytes = 500 * 1000 * 1000 * 1000ul;
  fs_stat->used_bytes = 20 * 1000 * 1000 * 1000ul;
  fs_stat->used_inodes = 100;
  fs_stat->max_inodes = 10000;

  return Status::OK();
}

static StoreType ToStoreType(pb::mds::FsType fs_type) {
  switch (fs_type) {
    case pb::mds::FsType::S3:
      return StoreType::kS3;

    case pb::mds::FsType::RADOS:
      return StoreType::kRados;

    case pb::mds::FsType::LOCALFILE:
      return StoreType::kLocalFile;

    case pb::mds::FsType::DAOS:
      return StoreType::kDaos;

    default:
      CHECK(false) << "unknown fs type: " << pb::mds::FsType_Name(fs_type);
  }
}

static S3Info ToS3Info(const pb::mds::S3Info& s3_info) {
  S3Info ret;
  ret.ak = s3_info.ak();
  ret.sk = s3_info.sk();
  ret.endpoint = s3_info.endpoint();
  ret.bucket_name = s3_info.bucketname();
  return ret;
}

static RadosInfo ToRadosInfo(const pb::mds::RadosInfo& rados_info) {
  RadosInfo result;
  result.user_name = rados_info.user_name();
  result.key = rados_info.key();
  result.mon_host = rados_info.mon_host();
  result.pool_name = rados_info.pool_name();
  result.cluster_name = rados_info.cluster_name();
  return result;
}

Status MemoryMetaSystem::GetFsInfo(ContextSPtr, FsInfo* fs_info) {
  fs_info->name = fs_info_.fs_name();
  fs_info->id = fs_info_.fs_id();
  fs_info->chunk_size = fs_info_.chunk_size();
  fs_info->block_size = fs_info_.block_size();
  fs_info->uuid = fs_info_.uuid();
  fs_info->status = meta::Helper::ToFsStatus(fs_info_.status());
  fs_info->create_time_s = fs_info_.create_time_s();
  fs_info->trash_days = fs_info_.trash_days();

  fs_info->storage_info.store_type = ToStoreType(fs_info_.fs_type());
  if (fs_info->storage_info.store_type == StoreType::kS3) {
    CHECK(fs_info_.extra().has_s3_info())
        << "fs type is S3, but s3 info is not set";
    fs_info->storage_info.s3_info = ToS3Info(fs_info_.extra().s3_info());

  } else if (fs_info->storage_info.store_type == StoreType::kRados) {
    CHECK(fs_info_.extra().has_rados_info())
        << "fs type is Rados, but rados info is not set";

    fs_info->storage_info.rados_info =
        ToRadosInfo(fs_info_.extra().rados_info());

  } else if (fs_info->storage_info.store_type == StoreType::kLocalFile) {
    CHECK(fs_info_.extra().has_file_info())
        << "fs type is LocalFile, but file info is not set";

    fs_info->storage_info.file_info.path = fs_info_.extra().file_info().path();

  } else if (fs_info->storage_info.store_type == StoreType::kDaos) {
    CHECK(fs_info_.extra().has_daos_info())
        << "fs type is Daos, but daos info is not set";

    fs_info->storage_info.daos_info =
        meta::Helper::ToDaosInfo(fs_info_.extra().daos_info());

  } else {
    LOG(ERROR) << fmt::format("unknown fs type: {}.",
                              pb::mds::FsType_Name(fs_info_.fs_type()));

    return Status::InvalidParam("unknown fs type");
  }

  return Status::OK();
}

void MemoryMetaSystem::AddDentry(const Dentry& dentry) {
  BAIDU_SCOPED_LOCK(mutex_);

  dentry_map_[dentry.dentry.ino()] = dentry;
}

Status MemoryMetaSystem::RemoveChild(Ino parent, const std::string& name,
                                     bool directory) {
  BAIDU_SCOPED_LOCK(mutex_);
  auto parent_it = dentry_map_.find(parent);
  if (parent_it == dentry_map_.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found parent dentry");
  }
  auto& children = parent_it->second.children;
  auto child = children.find(name);
  if (child == children.end()) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found child dentry");
  }

  const Ino ino = child->second.ino();
  if (directory) {
    auto dir = dentry_map_.find(ino);
    if (dir == dentry_map_.end()) {
      return Status::NotDirectory("not directory");
    }
    if (!dir->second.children.empty()) {
      return Status::NotEmpty(pb::error::ENOT_EMPTY, "not empty dentry");
    }
    dentry_map_.erase(dir);
  } else if (dentry_map_.count(ino)) {
    return Status::NoPermitted("cannot unlink directory");
  }

  children.erase(child);
  // An empty directory loses both its parent entry and its own "." link.
  DecOrDeleteInodeNlink(ino, directory ? 2 : 1);
  return Status::OK();
}

bool MemoryMetaSystem::GetChildDentry(uint64_t parent_ino,
                                      const std::string& name,
                                      PBDentry& dentry) {
  BAIDU_SCOPED_LOCK(mutex_);

  auto it = dentry_map_.find(parent_ino);
  if (it == dentry_map_.end()) {
    return false;
  }

  auto child_it = it->second.children.find(name);
  if (child_it == it->second.children.end()) {
    return false;
  }

  dentry = child_it->second;

  return true;
}

bool MemoryMetaSystem::GetAllChildDentry(uint64_t parent_ino,
                                         std::vector<DirEntry>& dir_entries) {
  BAIDU_SCOPED_LOCK(mutex_);

  auto it = dentry_map_.find(parent_ino);
  if (it == dentry_map_.end()) {
    return false;
  }

  for (auto& [name, pb_dentry] : it->second.children) {
    DirEntry entry;
    entry.name = name;
    entry.ino = pb_dentry.ino();

    dir_entries.push_back(entry);
  }

  return true;
}

void MemoryMetaSystem::AddInode(const PBInode& inode) {
  auto& shard = GetInodeShard(inode.ino());
  std::unique_lock lock(shard.mu);

  shard.inodes[inode.ino()] = inode;
}

bool MemoryMetaSystem::GetInode(Ino ino, PBInode& inode) {
  const auto& shard = GetInodeShard(ino);
  std::shared_lock lock(shard.mu);

  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return false;
  }

  inode = it->second;

  return true;
}

void MemoryMetaSystem::DecOrDeleteInodeNlink(Ino ino, uint32_t count) {
  auto& shard = GetInodeShard(ino);
  std::unique_lock lock(shard.mu);

  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return;
  }

  auto& inode = it->second;

  inode.set_nlink(inode.nlink() > count ? inode.nlink() - count : 0);
  if (inode.nlink() == 0 && !open_file_memo_.IsOpened(ino)) {
    file_chunk_map_.Remove(ino);
    shard.inodes.erase(it);
  }
}

void MemoryMetaSystem::UpdateXAttr(Ino ino, const std::string& name,
                                   const std::string& value) {
  auto& shard = GetInodeShard(ino);
  std::unique_lock lock(shard.mu);

  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return;
  }

  auto& inode = it->second;
  auto* mut_xattr = inode.mutable_xattrs();
  auto xattr_it = mut_xattr->find(name);
  if (xattr_it != mut_xattr->end()) {
    xattr_it->second = value;
  } else {
    inode.mutable_xattrs()->insert({name, value});
  }
}

void MemoryMetaSystem::RemoveXAttr(Ino ino, const std::string& name) {
  auto& shard = GetInodeShard(ino);
  std::unique_lock lock(shard.mu);

  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return;
  }

  auto& inode = it->second;
  auto* mut_xattr = inode.mutable_xattrs();
  auto xattr_it = mut_xattr->find(name);
  if (xattr_it != mut_xattr->end()) {
    mut_xattr->erase(xattr_it);
  }
}

void MemoryMetaSystem::UpdateInodeLength(Ino ino, size_t length) {
  auto& shard = GetInodeShard(ino);
  std::unique_lock lock(shard.mu);

  auto it = shard.inodes.find(ino);
  if (it == shard.inodes.end()) {
    return;
  }

  auto& inode = it->second;
  if (length != inode.length()) {
    inode.set_length(length);
  }
}

Status DirIterator::Seek() {
  std::vector<DirEntry> entries;
  if (!meta_system_->GetAllChildDentry(ino_, entries)) {
    return Status::NotFound(pb::error::ENOT_FOUND, "not found directory");
  }
  SetDirEntries(std::move(entries));
  return Status::OK();
}

DirEntry DirIterator::GetValueAt(uint64_t offset, bool with_attr) {
  CHECK(Valid(offset)) << "offset out of range";

  auto entry = dir_entries_[offset];

  if (with_attr) {
    MemoryMetaSystem::PBInode inode;
    if (meta_system_->GetInode(entry.ino, inode)) {
      entry.attr = ToAttr(inode);
    }
  }

  return entry;
}

void DirIterator::SetDirEntries(std::vector<DirEntry>&& dir_entries) {
  dir_entries_ = std::move(dir_entries);
}

DirIteratorManager::DirIteratorManager() {
  CHECK(bthread_mutex_init(&mutex_, nullptr) == 0) << "init mutex fail.";
}

DirIteratorManager::~DirIteratorManager() {
  CHECK(bthread_mutex_destroy(&mutex_) == 0) << "destroy mutex fail.";
}

void DirIteratorManager::Put(uint64_t fh, DirIteratorSPtr dir_iterator) {
  BAIDU_SCOPED_LOCK(mutex_);

  dir_iterator_map_[fh] = dir_iterator;
}

DirIteratorSPtr DirIteratorManager::Get(uint64_t fh) {
  BAIDU_SCOPED_LOCK(mutex_);

  auto it = dir_iterator_map_.find(fh);
  if (it != dir_iterator_map_.end()) {
    return it->second;
  }
  return nullptr;
}

void DirIteratorManager::Delete(uint64_t fh) {
  BAIDU_SCOPED_LOCK(mutex_);

  dir_iterator_map_.erase(fh);
}

bool MemoryMetaSystem::GetDescription(Json::Value& value) {
  // Implement your get description logic here
  return true;
}

}  // namespace memory
}  // namespace vfs
}  // namespace client
}  // namespace dingofs
