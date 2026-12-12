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

#ifndef DINGOFS_CLIENT_VFS_COMMON_BLOCKING_LANE_H_
#define DINGOFS_CLIENT_VFS_COMMON_BLOCKING_LANE_H_

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace dingofs::client::vfs {

class BlockingLane {
 public:
  explicit BlockingLane(int num_threads = 64, size_t max_io_pending = 4096);
  ~BlockingLane();

  int NumThreads() const { return num_threads_; }
  void Start();
  enum class PostResult { kAccepted, kQueueFull, kStopping };
  // Only accepted tasks transfer ownership to the lane.
  PostResult TryPostIoProducer(std::function<void()>& fn);
  bool PostIoProducer(std::function<void()> fn) {
    return TryPostIoProducer(fn) == PostResult::kAccepted;
  }
  bool PostMetadata(std::function<void()> fn) { return PostPostCommit(fn); }
  // Rejected tasks remain available for inline fallback.
  bool PostPostCommit(std::function<void()>& fn);
  bool PostPostCommit(std::function<void()>&& fn) { return PostPostCommit(fn); }
  void DrainIoProducers();
  void Stop();
  bool IsOnBlockingLane() const;

 private:
  friend class CleanupExecutor;
  BlockingLane(int num_threads, size_t max_io_pending, const char* name);
  void Run();

  const int num_threads_;
  const size_t max_io_pending_;
  const char* const name_;
  std::mutex lifecycle_mutex_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::condition_variable io_drained_;
  std::deque<std::function<void()>> io_queue_;
  std::deque<std::function<void()>> meta_queue_;
  size_t active_io_ = 0;
  bool io_stopped_ = true;
  bool meta_stopped_ = true;
  std::vector<std::thread> workers_;
};

}  // namespace dingofs::client::vfs

#endif  // DINGOFS_CLIENT_VFS_COMMON_BLOCKING_LANE_H_
