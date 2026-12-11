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

#include <functional>
#include <mutex>

#include "client/vfs/common/blocking_lane.h"
#include "common/status.h"

namespace dingofs::client::vfs {

class CleanupExecutor {
 public:
  explicit CleanupExecutor(int num_threads = 4);

  void Start() { workers_.Start(); }
  bool PostClose(std::function<Status()> fn);
  Status DrainAndStopIoPhase();
  bool PostMemoryCleanup(std::function<void()> fn);
  void Stop() { workers_.Stop(); }
  bool IsOnCleanupExecutor() const { return workers_.IsOnBlockingLane(); }

 private:
  std::mutex mutex_;
  Status first_error_;
  BlockingLane workers_;  // Joins close tasks before first_error_ is destroyed.
};

}  // namespace dingofs::client::vfs

#endif  // DINGOFS_CLIENT_VFS_COMMON_CLEANUP_EXECUTOR_H_
