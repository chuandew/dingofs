/*
 * Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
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

#ifndef DINGOFS_CLIENT_VFS_COMMON_COMPLETION_LANE_H_
#define DINGOFS_CLIENT_VFS_COMMON_COMPLETION_LANE_H_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

namespace dingofs::client::vfs {

class CompletionLane {
 public:
  explicit CompletionLane(int num_shards = 16);
  ~CompletionLane();

  void Start();
  // Posting consumes fn only on success, leaving it callable on rejection.
  bool Post(uint64_t shard_key, std::function<void()>& fn);
  bool Post(uint64_t shard_key, std::function<void()>&& fn) {
    return Post(shard_key, fn);
  }
  bool PostAny(uint64_t affinity_key, uint64_t spread_key,
               std::function<void()>& fn);
  bool PostAny(uint64_t affinity_key, uint64_t spread_key,
               std::function<void()>&& fn) {
    return PostAny(affinity_key, spread_key, fn);
  }
  bool PostContinuation(uint64_t shard_key, std::function<void()>& fn);
  bool PostContinuation(uint64_t shard_key, std::function<void()>&& fn) {
    return PostContinuation(shard_key, fn);
  }
  void Stop();

  bool IsOnCompletionLane() const;
  bool IsOnShard(uint64_t key) const;
  bool IsStopping() const;
  size_t NumShards() const { return num_shards_; }
  int64_t PendingTasks() const { return TotalPendingTasks(); }

 private:
  struct Shard;
  enum class Phase { kRunning, kDraining, kStopped };

  bool Enqueue(size_t index, std::function<void()>& fn, bool continuation);
  void Run(size_t index);
  void NotifyDrain();
  int64_t TotalPosters() const;
  int64_t TotalPendingTasks() const;

  const size_t num_shards_;
  std::unique_ptr<Shard[]> shards_;
  std::atomic<Phase> phase_{Phase::kStopped};
  std::mutex lifecycle_mutex_;
  std::mutex drain_mutex_;
  std::condition_variable drained_;
};

}  // namespace dingofs::client::vfs

#endif  // DINGOFS_CLIENT_VFS_COMMON_COMPLETION_LANE_H_
