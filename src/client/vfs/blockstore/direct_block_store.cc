// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#include "client/vfs/blockstore/direct_block_store.h"

#include <thread>
#include <utility>

#include "client/vfs/common/completion_lane.h"
#include "client/vfs/hub/vfs_hub.h"
#include "common/blockaccess/io_buffer_payload.h"
#include "utils/scoped_cleanup.h"

namespace dingofs::client::vfs {

// A worker may complete before AsyncGet/AsyncPut returns. Only a callback
// actually running inline needs the lane. Keep the marker with the request.
template <typename Base>
struct DirectBlockStore::DirectContext : Base {
  template <typename... Args>
  DirectContext(DirectBlockStore* owner, uint64_t shard, StatusCallback cb,
                Args&&... args)
      : Base(std::forward<Args>(args)...),
        owner(owner),
        shard(shard),
        user_cb(std::move(cb)) {}

  DirectBlockStore* const owner;
  const uint64_t shard;
  StatusCallback user_cb;
  const std::thread::id submitter = std::this_thread::get_id();
  std::atomic<bool> submitting{true};

  bool IsInline() const {
    return submitting.load(std::memory_order_relaxed) &&
           submitter == std::this_thread::get_id();
  }

  void Finish(Status s) {
    auto cb = std::move(user_cb);
    if (IsInline()) {
      owner->DeliverAsync(shard, std::move(s), std::move(cb),
                          /*release_inflight=*/true);
    } else {
      auto* store = owner;
      SCOPED_CLEANUP({ store->inflight_ops_.Leave(); });
      cb(std::move(s));
    }
  }
};

struct DirectBlockStore::DirectGetContext
    : DirectContext<blockaccess::GetObjectAsyncContext> {
  using DirectContext::DirectContext;

  void Complete() {
    if (status.ok() && actual_len != len) {
      Finish(Status::IoError(
          fmt::format("short read key={}, expected={}, actual={}", origin_key,
                      len, actual_len)));
    } else {
      Finish(status);
    }
  }
};

struct DirectBlockStore::DirectPutContext
    : DirectContext<blockaccess::PutObjectAsyncContext> {
  using DirectContext::DirectContext;
  IOBuffer data;

  void Complete() {
    // The user callback can immediately recycle the backing pages.
    data = IOBuffer();
    Finish(status);
  }
};

Status DirectBlockStore::Start() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  inflight_ops_.Open();
  return Status::OK();
}

Status DirectBlockStore::Shutdown() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  inflight_ops_.CloseAndWait();
  return Status::OK();
}

void DirectBlockStore::DeliverAsync(uint64_t shard_key, Status s,
                                    StatusCallback cb, bool release_inflight) {
  auto* lane = hub_->GetCompletionLane();
  auto deliver = [gate = release_inflight ? &inflight_ops_ : nullptr,
                  s = std::move(s), cb = std::move(cb)]() mutable {
    SCOPED_CLEANUP({
      if (gate) gate->Leave();
    });
    cb(std::move(s));
  };
  if (!lane || !lane->Post(shard_key, deliver)) deliver();
}

bool DirectBlockStore::Admit(uint64_t shard_key, StatusCallback& cb) {
  if (!inflight_ops_.TryEnter()) {
    DeliverAsync(shard_key, Status::Stop("direct block store stopping"),
                 std::move(cb), /*release_inflight=*/false);
    return false;
  }
  return true;
}

void DirectBlockStore::RangeAsync(ContextSPtr, RangeReq req,
                                  StatusCallback callback) {
  const auto shard = req.handle.Hash();
  if (!Admit(shard, callback)) return;
  if (req.length == 0) {
    DeliverAsync(shard, Status::OK(), std::move(callback),
                 /*release_inflight=*/true);
    return;
  }
  if (req.offset < 0 || req.length < 0 || !req.dst.base ||
      static_cast<uint64_t>(req.length) > req.dst.len) {
    DeliverAsync(shard,
                 Status::InvalidParam("invalid block range or destination"),
                 std::move(callback), /*release_inflight=*/true);
    return;
  }

  auto ctx = std::make_shared<DirectGetContext>(
      this, shard, std::move(callback), req.handle.StoreKey());
  ctx->buf = reinterpret_cast<char*>(req.dst.data());
  ctx->offset = req.offset;
  ctx->len = static_cast<size_t>(req.length);
  ctx->cb = +[](const blockaccess::GetObjectAsyncContextSPtr& completed) {
    static_cast<DirectGetContext*>(completed.get())->Complete();
  };
  block_accesser_->AsyncGet(ctx->origin_key, ctx);
  ctx->submitting.store(false, std::memory_order_relaxed);
}

void DirectBlockStore::PutAsync(ContextSPtr, PutReq req,
                                StatusCallback callback) {
  const auto shard = req.handle.Hash();
  if (!Admit(shard, callback)) return;
  if (!req.data.Size()) {
    DeliverAsync(shard, Status::InvalidParam("empty block payload"),
                 std::move(callback), /*release_inflight=*/true);
    return;
  }
  auto ctx = std::make_shared<DirectPutContext>(
      this, shard, std::move(callback), req.handle.StoreKey(),
      blockaccess::ToPutPayload(req.data));
  ctx->data = std::move(req.data);
  ctx->cb = +[](const blockaccess::PutObjectAsyncContextSPtr& completed) {
    static_cast<DirectPutContext*>(completed.get())->Complete();
  };
  block_accesser_->AsyncPut(ctx->origin_key, ctx);
  ctx->submitting.store(false, std::memory_order_relaxed);
}

void DirectBlockStore::PrefetchAsync(ContextSPtr, PrefetchReq req,
                                     StatusCallback callback) {
  const auto shard = req.handle.Hash();
  if (Admit(shard, callback))
    DeliverAsync(shard, Status::OK(), std::move(callback),
                 /*release_inflight=*/true);
}

}  // namespace dingofs::client::vfs
