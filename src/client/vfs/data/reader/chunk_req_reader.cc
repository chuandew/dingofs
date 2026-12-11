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

#include "client/vfs/data/reader/chunk_req_reader.h"

#include <fmt/format.h>
#include <glog/logging.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "client/vfs/common/completion_lane.h"
#include "client/vfs/data/common/common.h"
#include "client/vfs/data/common/data_utils.h"
#include "client/vfs/data/reader/chunk_req.h"
#include "client/vfs/hub/vfs_hub.h"
#include "client/vfs/vfs_meta.h"
#include "common/block/block_handle.h"
#include "common/status.h"
#include "common/trace/context.h"

// A poller may complete its first request on any thread. Avoid bvar's
// per-thread registration in the completion callback.
static std::atomic<uint64_t> inflight_block_reads{0};
static bvar::PassiveStatus<uint64_t> vfs_block_rreq_inflighting(
    "vfs_block_rreq_inflighting",
    [](void*) { return inflight_block_reads.load(std::memory_order_relaxed); },
    nullptr);

namespace dingofs {
namespace client {
namespace vfs {

std::string BlockCacheReadReq::UUID() const {
  return fmt::format("rreq-{}-breq-{}", req_id, req_index);
}

std::string BlockCacheReadReq::ToString() const {
  std::string key_str =
      block_req.key.has_value() ? block_req.key->StoreKey() : "hole";
  return fmt::format("(uuid: {}, block_key: {}, block_req: {})", UUID(),
                     key_str, block_req.ToString());
}

ChunkReqReader::ChunkReqReader(VFSHub* hub, const ChunkReq& req)
    : hub_(hub),
      chunk_(hub->GetFsInfo().id, req.ino, req.index,
             hub->GetFsInfo().chunk_size, hub->GetFsInfo().block_size),
      req_(req) {}

std::vector<BlockReadReq> ChunkReqReader::GetBlockReadReqs(
    const std::vector<SliceReadReq>& slice_reqs) {
  std::vector<BlockReadReq> block_reqs;

  for (const auto& slice_req : slice_reqs) {
    VLOG(6) << fmt::format("{} Read slice_req: {}", UUID(),
                           slice_req.ToString());

    if (slice_req.slice.has_value() && slice_req.slice.value().id != 0) {
      std::vector<BlockReadReq> reqs = ConvertSliceReadReqToBlockReadReqs(
          slice_req, chunk_.fs_id, chunk_.ino, chunk_.chunk_size,
          chunk_.block_size, chunk_.chunk_start);

      block_reqs.insert(block_reqs.end(), std::make_move_iterator(reqs.begin()),
                        std::make_move_iterator(reqs.end()));
    } else {
      block_reqs.insert(block_reqs.end(),
                        BlockReadReq{
                            .file_offset = slice_req.file_offset,
                            .block_offset = 0,
                            .len = static_cast<int32_t>(slice_req.len),
                            .key = std::nullopt,
                        });
    }
  }

  return block_reqs;
}

void ChunkReqReader::OnAllBlocksComplete(ReaderSharedState* shared) {
  // On success each block already filled its own sub-window of the request
  // slot in place, so there is nothing to gather here.
  Status final_status;
  for (const Status& result : shared->block_results) {
    if (result.ok()) continue;
    if (final_status.ok() || !result.IsNotFound()) final_status = result;
    if (!result.IsNotFound()) break;
  }
  if (!final_status.ok()) {
    LOG(ERROR) << fmt::format("{} Data block read failed: {}, req: {}", UUID(),
                              final_status.ToString(), req_.ToString());
    final_status = Status::IoError(
        fmt::format("data block read failed: {}", final_status.ToString()));
  }

  StatusCallback cb;
  {
    std::lock_guard<std::mutex> lg(mtx_);
    cb.swap(cb_);
  }

  delete shared;
  VLOG(4) << fmt::format("{} ChunkReqReader Read End", UUID());

  // The callback may release the reader.
  cb(std::move(final_status));
}

void ChunkReqReader::OnBlockReadComplete(ReaderSharedState* shared,
                                         BlockCacheReadReq* req, Status s) {
  shared->block_results[req->req_index] = std::move(s);
  ArriveBlock(shared);
}

void ChunkReqReader::ArriveBlock(ReaderSharedState* shared) {
  if (shared->remaining.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
  if (hub_->GetBlockStore()->GetCallbackDomain() ==
      blockaccess::CallbackDomain::kPollerSensitive) {
    auto* lane = hub_->GetCompletionLane();
    // Independent requests on a hot inode can complete on different shards.
    if (lane && lane->PostAny(chunk_.ino, req_.req_id,
                              [this, shared] { OnAllBlocksComplete(shared); }))
      return;
  }
  OnAllBlocksComplete(shared);
}

void ChunkReqReader::ProcessBlockCacheReadReq(
    ContextSPtr ctx, ReaderSharedState* shared,
    BlockCacheReadReq* block_cache_req) {
  auto span = hub_->GetTraceManager()->StartChildSpanFromContext(
      "ChunkReqReader::ProcessBlockCacheReadReq", ctx);
  ContextSPtr span_ctx = SpanScope::GetContext(span, ctx);

  // check block is hole (no data)
  if (block_cache_req->block_req.IsHole()) {
    VLOG(6) << fmt::format("{} Read hole block, block_req: {}", UUID(),
                           block_cache_req->block_req.ToString());

    // hole block, no need to read from block cache, just fill zero in place
    std::memset(block_cache_req->dst.data(), 0, block_cache_req->dst.len);
    OnBlockReadComplete(shared, block_cache_req, Status::OK());
  } else {
    inflight_block_reads.fetch_add(1, std::memory_order_relaxed);

    auto callback = [this, shared, block_cache_req](Status s) {
      inflight_block_reads.fetch_sub(1, std::memory_order_relaxed);
      OnBlockReadComplete(shared, block_cache_req, std::move(s));
    };

    const auto& key = block_cache_req->block_req.key.value();
    RangeReq req;
    req.handle = BlockHandle(block_cache_req->fs_id, key);
    req.offset = block_cache_req->block_req.block_offset;
    req.length = block_cache_req->block_req.len;
    req.dst = block_cache_req->dst;

    hub_->GetBlockStore()->RangeAsync(span_ctx, req, std::move(callback));
  }
}

void ChunkReqReader::ReadAsync(ContextSPtr ctx,
                               const std::vector<Slice>& slices,
                               ReadBufView dst, StatusCallback cb) {
  VLOG(4) << fmt::format("{} ChunkReqReader Read req: {}", UUID(),
                         req_.ToString());
  CHECK_GE(chunk_.chunk_end, req_.frange.End());
  CHECK_NOTNULL(dst.base);

  auto span = hub_->GetTraceManager()->StartChildSpanFromContext(
      "ChunkReqReader::ReadAsync", ctx);
  {
    std::lock_guard<std::mutex> lg(mtx_);
    cb_.swap(cb);
  }

  std::vector<SliceReadReq> slice_reqs =
      ProcessReadRequest(slices, req_.frange, chunk_.chunk_start);

  std::vector<BlockReadReq> block_reqs = GetBlockReadReqs(slice_reqs);

  std::vector<BlockCacheReadReqUPtr> block_cache_reqs;
  block_cache_reqs.reserve(block_reqs.size());

  uint32_t block_req_index = 0;
  size_t slot_off = 0;  // cumulative offset into the slot (= block order)
  for (auto& block_req : block_reqs) {
    VLOG(6) << fmt::format("{} Read block_key: {}, block_req: {}", UUID(),
                           block_req.key ? block_req.key->StoreKey() : "hole",
                           block_req.ToString());

    block_cache_reqs.emplace_back(
        std::make_unique<BlockCacheReadReq>(BlockCacheReadReq{
            .req_id = req_.req_id,
            .req_index = block_req_index++,
            .fs_id = chunk_.fs_id,
            .ino = chunk_.ino,
            .block_req = block_req,
            .dst = ReadBufView{dst.base, dst.offset + slot_off,
                               static_cast<size_t>(block_req.len)}}));
    slot_off += static_cast<size_t>(block_req.len);
  }

  auto* shared = new ReaderSharedState(std::move(block_cache_reqs));
  shared->read_span = span;
  ContextSPtr span_ctx = SpanScope::GetContext(span, ctx);
  for (const auto& req : shared->block_cache_reqs) {
    ProcessBlockCacheReadReq(span_ctx, shared, req.get());
  }
  ArriveBlock(shared);
}
}  // namespace vfs

}  // namespace client

}  // namespace dingofs
