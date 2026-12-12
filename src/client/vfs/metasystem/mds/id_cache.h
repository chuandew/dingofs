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

#ifndef DINGOFS_SRC_CLIENT_VFS_META_MDS_ID_CACHE_H_
#define DINGOFS_SRC_CLIENT_VFS_META_MDS_ID_CACHE_H_

#include <bthread/mutex.h>
#include <gflags/gflags_declare.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "common/status.h"

namespace dingofs {
namespace client {
namespace vfs {
namespace meta {

DECLARE_uint32(vfs_id_cache_batch_size);

class MDSClient;

class IdCache {
 public:
  using AllocateFn = std::function<Status(uint32_t size, uint64_t* id)>;

  IdCache(const std::string& name, MDSClient& mds_client,
          uint32_t batch_size = FLAGS_vfs_id_cache_batch_size);
  IdCache(std::string name, AllocateFn allocate_fn,
          uint32_t batch_size = FLAGS_vfs_id_cache_batch_size);

  bool TryGenIDLocal(uint64_t& id);
  bool GenID(uint64_t& id);
  bool GenID(uint32_t num, uint64_t& id);

 private:
  bool TryTakeCachedIds(uint32_t num, uint64_t& id);
  bool RefillAndTakeIds(uint32_t num, uint64_t& id);

  const std::string name_;
  const AllocateFn allocate_fn_;
  const uint32_t batch_size_;

  // Only refillers take rpc_mutex_. Local callers can use the old range
  // while a larger allocation is in flight.
  bthread::Mutex rpc_mutex_;
  std::mutex cache_mutex_;
  uint64_t next_id_{0};
  uint64_t last_alloc_id_{0};
};

}  // namespace meta
}  // namespace vfs
}  // namespace client
}  // namespace dingofs

#endif  // DINGOFS_SRC_CLIENT_VFS_META_MDS_ID_CACHE_H_
