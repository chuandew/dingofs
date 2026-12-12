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

#include "client/vfs/metasystem/mds/id_cache.h"

#include <fmt/format.h>
#include <gflags/gflags.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <utility>

#include "client/vfs/metasystem/mds/mds_client.h"
#include "common/logging.h"
#include "common/trace/context.h"

namespace dingofs {
namespace client {
namespace vfs {
namespace meta {

DEFINE_uint32(vfs_id_cache_batch_size, 100000, "id cache batch size");

IdCache::IdCache(const std::string& name, MDSClient& mds_client,
                 uint32_t batch_size)
    : IdCache(name,
              [&mds_client](uint32_t size, uint64_t* id) {
                auto context = std::make_shared<Context>("");
                return mds_client.NewSliceId(context, size, id);
              },
              batch_size) {}

IdCache::IdCache(std::string name, AllocateFn allocate_fn, uint32_t batch_size)
    : name_(std::move(name)),
      allocate_fn_(std::move(allocate_fn)),
      batch_size_(batch_size) {}

bool IdCache::TryTakeCachedIds(uint32_t num, uint64_t& id) {
  std::lock_guard<std::mutex> lk(cache_mutex_);
  if (num > last_alloc_id_ - next_id_) return false;
  id = next_id_;
  next_id_ += num;
  return true;
}

bool IdCache::TryGenIDLocal(uint64_t& id) { return TryTakeCachedIds(1, id); }

bool IdCache::GenID(uint64_t& id) { return GenID(1, id); }

bool IdCache::GenID(uint32_t num, uint64_t& id) {
  if (num == 0) {
    LOG(ERROR) << fmt::format("[meta.idcache.{}] num must be positive.", name_);
    return false;
  }

  if (!TryTakeCachedIds(num, id) && !RefillAndTakeIds(num, id)) return false;

  LOG_DEBUG << fmt::format("[meta.idcache.{}] alloc id({}) num({}).", name_, id,
                           num);
  return true;
}

bool IdCache::RefillAndTakeIds(uint32_t num, uint64_t& id) {
  std::lock_guard<bthread::Mutex> rpc_lk(rpc_mutex_);
  if (TryTakeCachedIds(num, id)) return true;

  uint64_t alloc_start = 0;
  const uint32_t alloc_size = std::max(num, batch_size_);
  Status status = allocate_fn_(alloc_size, &alloc_start);
  if (!status.ok()) {
    LOG(ERROR) << fmt::format("[meta.idcache.{}] allocate id fail, {}.", name_,
                              status.ToString());
    return false;
  }

  if (alloc_start == 0 ||
      alloc_size > std::numeric_limits<uint64_t>::max() - alloc_start) {
    LOG(ERROR) << fmt::format(
        "[meta.idcache.{}] invalid allocation: "
        "start({}) size({}).",
        name_, alloc_start, alloc_size);
    return false;
  }

  std::lock_guard<std::mutex> lk(cache_mutex_);
  id = alloc_start;
  const uint64_t new_rem = alloc_size - num;
  const uint64_t old_rem = last_alloc_id_ - next_id_;
  if (new_rem > old_rem) {
    next_id_ = alloc_start + num;
    last_alloc_id_ = alloc_start + alloc_size;
  }
  return true;
}

}  // namespace meta
}  // namespace vfs
}  // namespace client
}  // namespace dingofs