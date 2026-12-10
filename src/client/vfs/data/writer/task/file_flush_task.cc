/*
 * Copyright (c) 2025 dingodb.com, Inc. All Rights Reserved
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

#include "client/vfs/data/writer/task/file_flush_task.h"

#include <butil/compiler_specific.h>
#include <fmt/format.h>
#include <glog/logging.h>

#include <atomic>
#include <cstdint>

#include "client/vfs/data/writer/chunk_writer.h"
#include "common/callback.h"

namespace dingofs {
namespace client {
namespace vfs {

void FileFlushTask::ChunkFlushed(int64_t chunk_index, Status status) {
  if (BAIDU_UNLIKELY(!status.ok())) {
    LOG(WARNING) << fmt::format(
        "{} ChunkFlushed Failed to flush chunk_index: {}, status: {}", UUID(),
        chunk_index, status.ToString());
    std::lock_guard<std::mutex> lock(mutex_);
    if (status_.ok()) status_ = std::move(status);
  }

  Arrive();
}

void FileFlushTask::Arrive() {
  if (flusing_chunk_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    // Completion may release the last owner of this task.
    auto cb = std::move(cb_);
    cb(status_);
  }
}

void FileFlushTask::RunAsync(StatusCallback cb, ExecHint hint) {
  VLOG(4) << fmt::format("{} Start file_flush_task: {}", UUID(), ToString());

  cb_ = std::move(cb);
  status_ = Status::OK();
  // The extra arrival keeps inline completions from finishing during
  // submission.
  flusing_chunk_.store(chunk_writers_.size() + 1, std::memory_order_release);

  for (const auto& [chunk_index, chunk_writer] : chunk_writers_) {
    VLOG(4) << fmt::format("{} Flushing chunk_index: {}", UUID(), chunk_index);

    CHECK_NOTNULL(chunk_writer);

    chunk_writer->FlushAsync(
        [this, chunk_index = chunk_index](Status status) {
          ChunkFlushed(chunk_index, std::move(status));
        },
        hint);
  }
  Arrive();
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
