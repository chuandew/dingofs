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

#include "client/vfs/data/writer/task/chunk_flush_task.h"

#include <butil/compiler_specific.h>
#include <fmt/format.h>
#include <glog/logging.h>

#include <atomic>
#include <cstdint>
#include <mutex>

#include "common/status.h"

namespace dingofs {
namespace client {
namespace vfs {

void ChunkFlushTask::SliceFlushed(uint64_t slice_seq, const SliceWriter* slice,
                                  Status s) {
  CHECK(slice->IsFlushCompleted());
  if (BAIDU_UNLIKELY(!s.ok())) {
    LOG(WARNING) << fmt::format(
        "{} SliceFlushed Fail flush slice_seq: {} in chunk_flush_task: {}, "
        "status: {}",
        UUID(), slice_seq, ToString(), s.ToString());
    std::lock_guard<std::mutex> lock(mutex_);
    if (status_.ok()) status_ = std::move(s);
  }

  Arrive();
}

void ChunkFlushTask::Arrive() {
  if (flusing_slice_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    // Completion may release the last owner of this task.
    auto cb = std::move(cb_);
    cb(status_);
  }
}

void ChunkFlushTask::RunAsync(StatusCallback cb, ExecHint hint) {
  VLOG(4) << fmt::format("{} Start chunk_flush_task: {} flush_slices size: {}",
                         UUID(), ToString(), flush_slices_.size());

  cb_ = std::move(cb);
  status_ = Status::OK();
  // The extra arrival keeps inline completions from finishing during
  // submission.
  flusing_slice_.store(flush_slices_.size() + 1, std::memory_order_release);

  for (const auto& [seq, slice] : flush_slices_) {
    VLOG(4) << fmt::format("{} will flush slice_seq: {}, slice: {}", UUID(),
                           seq, slice->UUID());

    slice->FlushAsync(
        [this, seq = seq, raw_slice = slice.get()](Status s) {
          SliceFlushed(seq, raw_slice, std::move(s));
        },
        hint);
  }
  Arrive();
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
