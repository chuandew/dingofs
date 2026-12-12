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

#ifndef DINGOFS_CLIENT_VFS_COMMON_CLEANUP_EXECUTOR_H_
#define DINGOFS_CLIENT_VFS_COMMON_CLEANUP_EXECUTOR_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>

#include "client/vfs/common/blocking_lane.h"
#include "common/status.h"

namespace dingofs::client::vfs {

class CleanupExecutor {
 public:
  explicit CleanupExecutor(int num_threads = 4);

  void Start() { workers_.Start(); }
  bool PostIoTask(std::function<void()> fn);
  bool PostClose(std::function<Status()> fn, bool already_reported = false);
  // Ignore previously reported errors from closes queued before capture.
  void BeginShutdownCapture();
  uint64_t HistoricalErrorCount() const {
    return historical_error_count_.load(std::memory_order_relaxed);
  }
  Status DrainAndStopIoPhase();
  bool PostMemoryCleanup(std::function<void()> fn);
  void Stop() { workers_.Stop(); }
  bool IsOnCleanupExecutor() const { return workers_.IsOnBlockingLane(); }

 private:
  std::mutex mutex_;
  bool capturing_shutdown_errors_{false};
  Status shutdown_first_error_;
  std::atomic<uint64_t> historical_error_count_{0};
  BlockingLane workers_;  // Join close tasks before destroying their state.
};

}  // namespace dingofs::client::vfs

#endif  // DINGOFS_CLIENT_VFS_COMMON_CLEANUP_EXECUTOR_H_
