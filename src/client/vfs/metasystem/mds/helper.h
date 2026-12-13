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

#ifndef DINGOFS_SRC_CLIENT_VFS_META_HELPER_H_
#define DINGOFS_SRC_CLIENT_VFS_META_HELPER_H_

#include <cstdint>
#include <string>
#include <vector>

#include "client/vfs/vfs_meta.h"
#include "glog/logging.h"
#include "json/value.h"
#include "mds/common/type.h"

namespace dingofs {
namespace client {
namespace vfs {
namespace meta {

class Helper {
 public:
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

  static FsStatus ToFsStatus(pb::mds::FsStatus fs_status) {
    switch (fs_status) {
      case pb::mds::FsStatus::INIT:
        return FsStatus::kInit;

      case pb::mds::FsStatus::NORMAL:
        return FsStatus::kNormal;

      case pb::mds::FsStatus::DELETED:
        return FsStatus::kDeleted;

      case pb::mds::FsStatus::RECYCLING:
        return FsStatus::kRecycling;

      default:
        CHECK(false) << "unknown fs status: "
                     << pb::mds::FsStatus_Name(fs_status);
    }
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

  static pb::mds::FileType ToFileType(FileType type) {
    switch (type) {
      case FileType::kFile:
        return pb::mds::FileType::FILE;

      case FileType::kDirectory:
        return pb::mds::FileType::DIRECTORY;

      case FileType::kSymlink:
        return pb::mds::FileType::SYM_LINK;

      default:
        CHECK(false) << "unknown file type: " << type;
    }
  }

  static Attr ToAttr(const mds::AttrEntry& inode) {
    Attr out_attr;

    out_attr.ino = inode.ino();
    out_attr.mode = inode.mode();
    out_attr.nlink = inode.nlink();
    out_attr.uid = inode.uid();
    out_attr.gid = inode.gid();
    out_attr.length = inode.length();
    out_attr.rdev = inode.rdev();
    out_attr.atime = inode.atime();
    out_attr.mtime = inode.mtime();
    out_attr.ctime = inode.ctime();
    out_attr.type = ToFileType(inode.type());
    out_attr.flags = inode.flags();

    for (const auto& parent : inode.parents()) {
      out_attr.parents.push_back(parent);
    }

    for (const auto& [key, value] : inode.xattrs()) {
      out_attr.xattrs.emplace_back(key, value);
    }

    out_attr.version = inode.version();

    return out_attr;
  }

  static mds::AttrEntry ToAttr(const Attr& attr) {
    mds::AttrEntry out_attr;

    out_attr.set_ino(attr.ino);
    out_attr.set_mode(attr.mode);
    out_attr.set_nlink(attr.nlink);
    out_attr.set_uid(attr.uid);
    out_attr.set_gid(attr.gid);
    out_attr.set_length(attr.length);
    out_attr.set_rdev(attr.rdev);
    out_attr.set_atime(attr.atime);
    out_attr.set_mtime(attr.mtime);
    out_attr.set_ctime(attr.ctime);
    out_attr.set_type(ToFileType(attr.type));
    out_attr.set_flags(attr.flags);

    for (const auto& parent : attr.parents) {
      out_attr.add_parents(parent);
    }

    for (const auto& [key, value] : attr.xattrs) {
      (*out_attr.mutable_xattrs())[key] = value;
    }

    out_attr.set_version(attr.version);

    return out_attr;
  }

  static DirEntry ToDirEntry(const pb::mds::ReadDirResponse::Entry& entry) {
    DirEntry out_entry;
    out_entry.name = entry.name();
    out_entry.ino = entry.ino();
    out_entry.attr = ToAttr(entry.inode());

    return out_entry;
  }

  static Slice ToSlice(const mds::SliceEntry& slice) {
    Slice out_slice;

    out_slice.id = slice.id();
    out_slice.pos = slice.pos();
    out_slice.size = slice.size();
    out_slice.off = slice.off();
    out_slice.len = slice.len();

    return out_slice;
  }

  static mds::SliceEntry ToSlice(const Slice& slice) {
    pb::mds::Slice out_slice;

    out_slice.set_id(slice.id);
    out_slice.set_pos(slice.pos);
    out_slice.set_size(slice.size);
    out_slice.set_off(slice.off);
    out_slice.set_len(slice.len);

    return out_slice;
  }

  static S3Info ToS3Info(const pb::mds::S3Info& s3_info) {
    S3Info result;
    result.ak = s3_info.ak();
    result.sk = s3_info.sk();
    result.endpoint = s3_info.endpoint();
    result.bucket_name = s3_info.bucketname();
    return result;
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

  static LocalFileInfo ToLocalFileInfo(
      const pb::mds::LocalFileInfo& local_file_info) {
    LocalFileInfo result;
    result.path = local_file_info.path();
    return result;
  }

  static void SetDaosInfo(const blockaccess::DaosOptions& opts,
                          pb::mds::DaosInfo* d) {
    d->set_sys_name(opts.sys);
    d->set_pool(opts.pool);
    d->set_pool_uuid(opts.pool_uuid);
    d->set_container(opts.container);
    d->set_container_uuid(opts.container_uuid);
    d->set_exclusive_container(opts.exclusive_container);
    d->set_layout_version(opts.layout_version);
    d->set_otype(opts.otype);
    d->set_obj_shards(opts.obj_shards);
    d->set_dkey_buckets(opts.dkey_buckets);
    d->set_rp_oclass(opts.rp_oclass);
    d->set_ec_oclass(opts.ec_oclass);
    d->set_ec_cell_sz(opts.ec_cell_sz);
    d->set_full_stripe_bytes(opts.full_stripe_bytes);
    if (opts.rd_fac_set) {
      d->set_rd_fac(opts.rd_fac);
    } else {
      d->clear_rd_fac();
    }
    d->set_rd_lvl(opts.rd_lvl);
    d->set_csum(opts.csum);
    d->set_csum_chunk_size(opts.csum_chunk_size);
    d->set_csum_server_verify(opts.csum_server_verify);
  }

  static DaosInfo ToDaosInfo(const pb::mds::DaosInfo& d) {
    DaosInfo r;
    r.sys_name = d.sys_name();
    r.pool = d.pool();
    r.pool_uuid = d.pool_uuid();
    r.container = d.container();
    r.container_uuid = d.container_uuid();
    if (d.has_exclusive_container())
      r.exclusive_container = d.exclusive_container();
    if (d.layout_version() > 0) r.layout_version = d.layout_version();
    if (!d.otype().empty()) r.otype = d.otype();
    if (d.obj_shards() > 0) r.obj_shards = d.obj_shards();
    if (d.dkey_buckets() > 0) r.dkey_buckets = d.dkey_buckets();
    if (!d.rp_oclass().empty()) r.rp_oclass = d.rp_oclass();
    if (!d.ec_oclass().empty()) r.ec_oclass = d.ec_oclass();
    if (d.ec_cell_sz() > 0) r.ec_cell_sz = d.ec_cell_sz();
    r.full_stripe_bytes = d.full_stripe_bytes();
    r.rd_fac_set = d.has_rd_fac();
    if (r.rd_fac_set) r.rd_fac = d.rd_fac();
    if (d.rd_lvl() > 0) r.rd_lvl = d.rd_lvl();
    if (!d.csum().empty()) r.csum = d.csum();
    if (d.csum_chunk_size() > 0) r.csum_chunk_size = d.csum_chunk_size();
    if (d.has_csum_server_verify())
      r.csum_server_verify = d.csum_server_verify();
    return r;
  }

  // Cap FsStat.max_bytes using physical backend available bytes (e.g. DAOS
  // SCM/NVMe pool space) so StatFs / `df -h` reflects min(quota, physical).
  // Clamps empty+exhausted (phys_max == 0) to 1 byte so MDSMetaSystem::StatFs
  // does not interpret 0 as "unlimited (INT64_MAX)".
  static void ApplyBackendAvailToFsStat(uint64_t backend_avail_bytes,
                                        FsStat* fs_stat) {
    if (fs_stat == nullptr) return;
    constexpr int64_t kMaxSafeStatBytes = (1LL << 60);
    const int64_t used = std::max<int64_t>(0, fs_stat->used_bytes);
    const int64_t phys_avail =
        backend_avail_bytes > static_cast<uint64_t>(kMaxSafeStatBytes)
            ? kMaxSafeStatBytes
            : static_cast<int64_t>(backend_avail_bytes);
    const int64_t phys_max =
        (phys_avail > kMaxSafeStatBytes - used) ? kMaxSafeStatBytes
                                                : (used + phys_avail);
    if (fs_stat->max_bytes <= 0 || fs_stat->max_bytes > phys_max) {
      fs_stat->max_bytes = std::max<int64_t>(1, phys_max);
    }
  }

  static mds::DeltaSliceEntry ToDeltaSliceEntry(
      uint64_t chunk_index, const std::vector<Slice>& slices) {
    mds::DeltaSliceEntry delta_slice_entry;

    delta_slice_entry.set_chunk_index(chunk_index);
    for (const auto& slice : slices) {
      *delta_slice_entry.add_slices() = Helper::ToSlice(slice);
    }

    return delta_slice_entry;
  }

  static uint64_t CalLength(const std::vector<Slice>& slices) {
    uint64_t length = 0;
    for (const auto& slice : slices) {
      length = std::max(length,
                        static_cast<uint64_t>(slice.pos) + slice.len);
    }

    return length;
  };

  static std::string ToString(const std::vector<Slice>& slices) {
    std::string result;
    for (uint32_t i = 0; i < slices.size(); ++i) {
      result += std::to_string(slices[i].id);
      if (i != slices.size() - 1) result += ",";
    }

    return result;
  }

  static std::vector<uint64_t> GetSliceIds(const std::vector<Slice>& slices) {
    std::vector<uint64_t> slice_ids;
    slice_ids.reserve(slices.size());
    for (const auto& slice : slices) {
      slice_ids.push_back(slice.id);
    }
    return slice_ids;
  }

  static std::vector<uint64_t> GetSliceIds(
      const std::vector<mds::SliceEntry>& slices) {
    std::vector<uint64_t> slice_ids;
    slice_ids.reserve(slices.size());
    for (const auto& slice : slices) {
      slice_ids.push_back(slice.id());
    }
    return slice_ids;
  }

  static Json::Value DumpSlice(const Slice& slice) {
    Json::Value item = Json::objectValue;
    item["id"] = slice.id;
    item["pos"] = slice.pos;
    item["size"] = slice.size;
    item["off"] = slice.off;
    item["len"] = slice.len;

    return item;
  }

  static Slice LoadSlice(const Json::Value& value) {
    Slice slice;
    slice.id = value["id"].asUInt64();
    slice.pos = value["pos"].asInt();
    slice.size = value["size"].asInt();
    slice.off = value["off"].asInt();
    slice.len = value["len"].asInt();

    return slice;
  }
};

}  // namespace meta
}  // namespace vfs
}  // namespace client
}  // namespace dingofs

#endif  // DINGOFS_SRC_CLIENT_VFS_META_HELPER_H_