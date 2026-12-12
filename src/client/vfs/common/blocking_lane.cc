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

#include "client/vfs/common/blocking_lane.h"

#include <pthread.h>

#include <algorithm>
#include <utility>

namespace dingofs::client::vfs {
namespace {
thread_local const BlockingLane* current_lane = nullptr;
}

BlockingLane::BlockingLane(int num_threads, size_t max_io_pending)
    : BlockingLane(num_threads, max_io_pending, "vfs_block") {}

BlockingLane::BlockingLane(int num_threads, size_t max_io_pending,
                           const char* name)
    : num_threads_(std::max(1, num_threads)),
      max_io_pending_(max_io_pending),
      name_(name) {}

BlockingLane::~BlockingLane() { Stop(); }

void BlockingLane::Start() {
  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  std::lock_guard<std::mutex> lock(mutex_);
  if (!workers_.empty()) return;
  io_stopped_ = meta_stopped_ = false;
  for (int i = 0; i < num_threads_; ++i) {
    workers_.emplace_back(&BlockingLane::Run, this);
  }
}

BlockingLane::PostResult BlockingLane::TryPostIoProducer(
    std::function<void()>& fn) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (io_stopped_) return PostResult::kStopping;
  if (io_queue_.size() >= max_io_pending_) return PostResult::kQueueFull;
  io_queue_.push_back(std::move(fn));
  ready_.notify_one();
  return PostResult::kAccepted;
}

bool BlockingLane::PostPostCommit(std::function<void()>& fn) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (meta_stopped_) return false;
  meta_queue_.push_back(std::move(fn));
  ready_.notify_one();
  return true;
}

bool BlockingLane::IsOnBlockingLane() const { return current_lane == this; }

void BlockingLane::Run() {
  pthread_setname_np(pthread_self(), name_);
  current_lane = this;
  std::unique_lock<std::mutex> lock(mutex_);
  for (;;) {
    ready_.wait(lock, [&] {
      return !io_queue_.empty() || !meta_queue_.empty() || meta_stopped_;
    });
    if (meta_stopped_ && meta_queue_.empty()) break;
    bool io = !io_queue_.empty() && (io_stopped_ || meta_queue_.empty());
    auto& queue = io ? io_queue_ : meta_queue_;
    auto fn = std::move(queue.front());
    queue.pop_front();
    if (io) ++active_io_;
    lock.unlock();
    fn();
    fn = nullptr;
    lock.lock();
    if (io && --active_io_ == 0 && io_stopped_ && io_queue_.empty()) {
      io_drained_.notify_all();
    }
  }
  current_lane = nullptr;
}

void BlockingLane::DrainIoProducers() {
  std::unique_lock<std::mutex> lock(mutex_);
  io_stopped_ = true;
  io_drained_.wait(lock, [&] { return io_queue_.empty() && active_io_ == 0; });
}

void BlockingLane::Stop() {
  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  DrainIoProducers();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    meta_stopped_ = true;
    ready_.notify_all();
  }
  // Joining also waits for metadata tasks already removed from the queue.
  for (auto& worker : workers_) worker.join();
  workers_.clear();
}

}  // namespace dingofs::client::vfs
