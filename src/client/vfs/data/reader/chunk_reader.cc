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

#include "client/vfs/data/reader/chunk_reader.h"

#include <fmt/format.h>
#include <glog/logging.h>

#include <functional>
#include <sstream>
#include <utility>
#include <vector>

#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/helper.h"
#include "client/vfs/data/reader/chunk_read_op.h"
#include "client/vfs/hub/vfs_hub.h"
#include "client/vfs/vfs_meta.h"
#include "common/options/client.h"
#include "common/status.h"
#include "common/trace/context.h"
#include "common/trace/trace_manager.h"

namespace dingofs {
namespace client {
namespace vfs {

namespace {

std::string SlicesToString(const std::vector<Slice>& slices) {
  std::ostringstream oss;
  oss << "[";
  for (size_t i = 0; i < slices.size(); ++i) {
    oss << Slice2Str(slices[i]);
    if (i < slices.size() - 1) {
      oss << ", ";
    }
  }
  oss << "]";
  return oss.str();
}

}  // namespace

ChunkReader::ChunkReader(VFSHub* hub, uint64_t fh, const ChunkReq& req)
    : hub_(hub), fh_(fh), req_(req) {}

Status ChunkReader::GetSlices(VFSHub* hub, uint64_t fh, const ChunkReq& req,
                              ContextSPtr ctx, ChunkSlices* chunk_slices) {
  auto span = hub->GetTraceManager()->StartChildSpanFromContext(
      "ChunkReader::GetSlices", ctx);
  DINGOFS_RETURN_NOT_OK(hub->GetMetaSystem()->ReadSlice(
      SpanScope::GetContext(span, ctx), req.ino, req.index, fh,
      &chunk_slices->slices, chunk_slices->version));
  VLOG(9) << fmt::format("{} GetSlices, version: {}, slice_num: {}, slices: {}",
                         req.UUID(), chunk_slices->version,
                         chunk_slices->slices.size(),
                         SlicesToString(chunk_slices->slices));
  return Status::OK();
}

void ChunkReader::ReadWithMetadata(VFSHub* hub, uint64_t fh,
                                   const ChunkReq& req, ContextSPtr ctx,
                                   ReadBufView dst, StatusCallback cb) {
  ChunkSlices chunk_slices;
  Status s = GetSlices(hub, fh, req, ctx, &chunk_slices);
  if (!s.ok()) {
    LOG(WARNING) << fmt::format("{} Failed GetSlices, status: {}", req.UUID(),
                                s.ToString());
    return cb(std::move(s));
  }
  StartChunkRead(std::move(ctx), hub, req, chunk_slices.slices, dst,
                 std::move(cb));
}

void ChunkReader::ReadAsync(ContextSPtr ctx, ReadBufView dst, StatusCallback cb,
                            ExecHint hint) {
  auto span = hub_->GetTraceManager()->StartChildSpanFromContext(
      "ChunkReader::ReadAsync", ctx);
  auto span_ctx = SpanScope::GetContext(span, ctx);
  ChunkSlices local;
  Status meta_status;
  if (hub_->GetMetaSystem()->TryReadSliceLocal(span_ctx, req_.ino, req_.index,
                                               fh_, &local.slices,
                                               &local.version, &meta_status)) {
    if (!meta_status.ok()) return cb(std::move(meta_status));
    return StartChunkRead(std::move(span_ctx), hub_, req_, local.slices, dst,
                          std::move(cb));
  }

  if (FLAGS_vfs_inline_submit && hint == ExecHint::kInlineSubmit) {
    if (auto* lane = hub_->GetBlockingLane();
        lane && !lane->IsOnBlockingLane()) {
      auto on_reject = cb;
      std::function<void()> task = [hub = hub_, fh = fh_, req = req_,
                                    span_ctx = std::move(span_ctx), dst,
                                    cb = std::move(cb)]() mutable {
        ReadWithMetadata(hub, fh, req, std::move(span_ctx), dst, std::move(cb));
      };
      switch (lane->TryPostIoProducer(task)) {
        case BlockingLane::PostResult::kAccepted:
          return;
        case BlockingLane::PostResult::kQueueFull:
          if (auto* read_exec = hub_->GetReadExecutor()) {
            if (read_exec->TryExecute(std::move(task))) return;
          }
          break;
        case BlockingLane::PostResult::kStopping:
          break;
      }
      task = nullptr;
      return on_reject(Status::Abort("metadata lane unavailable"));
    }
  }
  ReadWithMetadata(hub_, fh_, req_, std::move(span_ctx), dst, std::move(cb));
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
