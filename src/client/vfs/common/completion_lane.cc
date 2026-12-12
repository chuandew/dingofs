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

#include "client/vfs/common/completion_lane.h"

#include <pthread.h>

#include <algorithm>
#include <string>
#include <thread>
#include <utility>

#include "utils/concurrent/mpsc_worker_queue.h"

namespace dingofs::client::vfs {
namespace {
constexpr int kSpinPauses = 256;
thread_local const CompletionLane* current_lane = nullptr;
thread_local size_t current_shard = 0;
}  // namespace

struct alignas(64) CompletionLane::Shard {
  MpscWorkerQueue<std::function<void()>> queue;
  std::atomic<int64_t> pending_tasks{0};
  std::thread worker;
  alignas(64) std::atomic<int64_t> posters{0};
};

CompletionLane::CompletionLane(int num_shards)
    : num_shards_(std::max(1, num_shards)),
      shards_(std::make_unique<Shard[]>(num_shards_)) {}

CompletionLane::~CompletionLane() { Stop(); }

void CompletionLane::Start() {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (phase_.load() == Phase::kRunning) return;
  phase_.store(Phase::kRunning);
  for (size_t i = 0; i < num_shards_; ++i) {
    shards_[i].worker = std::thread(&CompletionLane::Run, this, i);
  }
}

bool CompletionLane::IsStopping() const {
  return phase_.load() != Phase::kRunning;
}

bool CompletionLane::IsOnCompletionLane() const { return current_lane == this; }

bool CompletionLane::IsOnShard(uint64_t key) const {
  return current_lane == this && current_shard == key % num_shards_;
}

bool CompletionLane::Post(uint64_t key, std::function<void()>& fn) {
  return Enqueue(key % num_shards_, fn, false);
}

bool CompletionLane::PostAny(uint64_t affinity_key, uint64_t spread_key,
                             std::function<void()>& fn) {
  const size_t preferred = affinity_key % num_shards_;
  const bool idle =
      shards_[preferred].pending_tasks.load(std::memory_order_relaxed) == 0;
  return Enqueue(idle ? preferred : spread_key % num_shards_, fn, false);
}

bool CompletionLane::PostContinuation(uint64_t key, std::function<void()>& fn) {
  return Enqueue(key % num_shards_, fn, true);
}

bool CompletionLane::Enqueue(size_t index, std::function<void()>& fn,
                             bool continuation) {
  auto& shard = shards_[index];
  shard.posters.fetch_add(1, std::memory_order_seq_cst);
  Phase phase = phase_.load(std::memory_order_seq_cst);
  bool accepted = phase == Phase::kRunning;
  if (phase == Phase::kDraining && continuation) {
    // Serialize late admission with the final empty-to-stopped transition.
    std::lock_guard<std::mutex> lock(drain_mutex_);
    accepted = phase_.load() == Phase::kDraining;
  }
  if (accepted) {
    shard.pending_tasks.fetch_add(1, std::memory_order_acq_rel);
    shard.queue.Push(std::move(fn));
  }
  shard.posters.fetch_sub(1, std::memory_order_release);
  return accepted;
}

int64_t CompletionLane::TotalPosters() const {
  int64_t total = 0;
  for (size_t i = 0; i < num_shards_; ++i) total += shards_[i].posters.load();
  return total;
}

int64_t CompletionLane::TotalPendingTasks() const {
  int64_t total = 0;
  for (size_t i = 0; i < num_shards_; ++i) {
    total += shards_[i].pending_tasks.load();
  }
  return total;
}

void CompletionLane::NotifyDrain() {
  std::lock_guard<std::mutex> lock(drain_mutex_);
  drained_.notify_one();
}

void CompletionLane::Run(size_t index) {
  current_lane = this;
  current_shard = index;
  auto name = "vfs_comp_" + std::to_string(index % 100);
  pthread_setname_np(pthread_self(), name.c_str());
  auto& shard = shards_[index];
  for (;;) {
    if (auto* fn = shard.queue.PopWithSpin(kSpinPauses)) {
      (*fn)();
      *fn = nullptr;
      // Paired with Stop publishing kDraining before scanning the counters.
      if (shard.pending_tasks.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
          phase_.load(std::memory_order_seq_cst) == Phase::kDraining) {
        NotifyDrain();
      }
      continue;
    }
    if (phase_.load() == Phase::kStopped) break;
    shard.queue.Wait([&] { return phase_.load() != Phase::kStopped; });
  }
  current_lane = nullptr;
}

void CompletionLane::Stop() {
  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  if (phase_.load() == Phase::kStopped) return;
  {
    std::unique_lock<std::mutex> lock(drain_mutex_);
    phase_.store(Phase::kDraining, std::memory_order_seq_cst);
    while (TotalPosters() != 0 || TotalPendingTasks() != 0) {
      if (TotalPendingTasks() != 0) {
        drained_.wait(lock, [&] { return TotalPendingTasks() == 0; });
      } else {
        // Only a short Post is in flight. Its final decrement is its last
        // access to the lane, so it never has to acquire the drain mutex.
        lock.unlock();
        std::this_thread::yield();
        lock.lock();
      }
    }
    phase_.store(Phase::kStopped, std::memory_order_seq_cst);
  }
  for (size_t i = 0; i < num_shards_; ++i) {
    auto& shard = shards_[i];
    shard.queue.Wake();
    shard.worker.join();
  }
}

}  // namespace dingofs::client::vfs
