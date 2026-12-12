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

#include "client/vfs/common/cleanup_executor.h"

#include <limits>
#include <utility>

namespace dingofs::client::vfs {

CleanupExecutor::CleanupExecutor(int num_threads)
    : workers_(num_threads, std::numeric_limits<size_t>::max(), "vfs_cleanup") {
}

bool CleanupExecutor::PostIoTask(std::function<void()> fn) {
  return workers_.PostIoProducer(std::move(fn));
}

bool CleanupExecutor::PostClose(std::function<Status()> fn,
                                bool already_reported) {
  std::lock_guard<std::mutex> lock(mutex_);
  const bool enqueued_during_shutdown = capturing_shutdown_errors_;
  return workers_.PostIoProducer(
      [this, fn = std::move(fn), already_reported, enqueued_during_shutdown] {
        Status status = fn();
        if (status.ok()) return;
        historical_error_count_.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> guard(mutex_);
        if ((enqueued_during_shutdown ||
             (!already_reported && capturing_shutdown_errors_)) &&
            shutdown_first_error_.ok()) {
          shutdown_first_error_ = std::move(status);
        }
      });
}

void CleanupExecutor::BeginShutdownCapture() {
  std::lock_guard<std::mutex> lock(mutex_);
  capturing_shutdown_errors_ = true;
  shutdown_first_error_ = Status::OK();
}

Status CleanupExecutor::DrainAndStopIoPhase() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    capturing_shutdown_errors_ = true;
  }
  workers_.DrainIoProducers();
  std::lock_guard<std::mutex> lock(mutex_);
  return shutdown_first_error_;
}

bool CleanupExecutor::PostMemoryCleanup(std::function<void()> fn) {
  return workers_.PostMetadata(std::move(fn));
}

}  // namespace dingofs::client::vfs
