// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#include "client/vfs/blockstore/direct_block_store.h"

#include <algorithm>
#include <type_traits>
#include <utility>

#include "client/vfs/common/completion_lane.h"
#include "client/vfs/hub/vfs_hub.h"
#include "common/blockaccess/io_buffer_payload.h"
#include "common/options/cache.h"
#include "utils/scoped_cleanup.h"

namespace dingofs::client::vfs {

// A worker may complete before AsyncGet/AsyncPut returns. Only a callback
// actually running inline needs the lane. Scope the marker to each submission.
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
  uint32_t notfound_tried = 0;

  // Each thread tracks its own active submit. An earlier submit may still be
  // unwinding when a retry starts on another thread.
  inline static thread_local const DirectContext* submitting = nullptr;

  static void Submit(std::shared_ptr<Base> ctx) {
    auto* self = static_cast<DirectContext*>(ctx.get());
    auto* previous = std::exchange(submitting, self);
    SCOPED_CLEANUP({ submitting = previous; });
    if constexpr (std::is_same_v<Base, blockaccess::GetObjectAsyncContext>) {
      self->owner->block_accesser_->AsyncGet(self->origin_key, std::move(ctx));
    } else {
      self->owner->block_accesser_->AsyncPut(self->origin_key, std::move(ctx));
    }
  }

  void RetryOrFinish(const std::shared_ptr<Base>& ctx, uint32_t max_tries,
                     uint32_t notfound_max_tries = 0) {
    const auto& s = ctx->status;
    const bool missing = s.IsNotFound();
    const uint32_t attempt = missing ? ++notfound_tried : ++ctx->retry;
    if ((!missing && !blockaccess::IsRetriableStorageStatus(s)) ||
        attempt >= (missing ? notfound_max_tries : max_tries)) {
      return Finish(s);
    }

    auto* exec = owner->hub_->GetReadCleanupExecutor();
    if (exec && !owner->stopping_.load(std::memory_order_acquire)) {
      const int delay =
          std::min(50 << std::min(attempt - 1, 5u), missing ? 100 : 1000);
      if (exec->Schedule(
              [this, ctx] {
                if (owner->stopping_.load(std::memory_order_acquire)) {
                  return Finish(Status::Abort("direct block store stopping"));
                }
                ctx->status = Status::OK();
                Submit(ctx);
              },
              delay))
        return;
    }
    Finish(owner->stopping_.load(std::memory_order_acquire)
               ? Status::Abort("direct block store stopping")
               : s);
  }

  void Finish(Status s);
};

struct DirectBlockStore::DirectGetContext
    : DirectContext<blockaccess::GetObjectAsyncContext> {
  using DirectContext::DirectContext;

  void Complete(const blockaccess::GetObjectAsyncContextSPtr& ctx) {
    if (BAIDU_UNLIKELY(!status.ok())) {
      actual_len = 0;
      return RetryOrFinish(ctx, blockcache::FLAGS_storage_get_max_tries,
                           blockcache::FLAGS_storage_get_notfound_max_tries);
    }
    if (actual_len != len) {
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

  void Complete(const blockaccess::PutObjectAsyncContextSPtr& ctx) {
    if (BAIDU_LIKELY(status.ok())) return Finish(Status::OK());
    RetryOrFinish(ctx, blockcache::FLAGS_storage_put_max_tries);
  }
};

template <typename Base>
void DirectBlockStore::DirectContext<Base>::Finish(Status s) {
  if constexpr (std::is_same_v<Base, blockaccess::PutObjectAsyncContext>) {
    // payload is an immutable view over data across all attempts.
    static_cast<DirectPutContext*>(this)->data = IOBuffer();
  }
  auto cb = std::move(user_cb);
  if (submitting == this) {
    owner->DeliverAsync(shard, std::move(s), std::move(cb),
                        /*release_inflight=*/true);
  } else {
    auto* store = owner;
    SCOPED_CLEANUP({ store->inflight_ops_.Leave(); });
    cb(std::move(s));
  }
}

Status DirectBlockStore::Start() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  stopping_.store(false, std::memory_order_release);
  inflight_ops_.Open();
  return Status::OK();
}

void DirectBlockStore::Shutdown() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  stopping_.store(true, std::memory_order_release);
  inflight_ops_.CloseAndWait();
}

void DirectBlockStore::DeliverAsync(uint64_t shard_key, Status s,
                                    StatusCallback cb, bool release_inflight) {
  auto* lane = hub_->GetCompletionLane();
  std::function<void()> deliver = [gate = release_inflight ? &inflight_ops_
                                                           : nullptr,
                                   s = std::move(s),
                                   cb = std::move(cb)]() mutable {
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
    static_cast<DirectGetContext*>(completed.get())->Complete(completed);
  };
  DirectGetContext::Submit(ctx);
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
    static_cast<DirectPutContext*>(completed.get())->Complete(completed);
  };
  DirectPutContext::Submit(ctx);
}

void DirectBlockStore::PrefetchAsync(ContextSPtr, PrefetchReq req,
                                     StatusCallback callback) {
  const auto shard = req.handle.Hash();
  if (Admit(shard, callback))
    DeliverAsync(shard, Status::OK(), std::move(callback),
                 /*release_inflight=*/true);
}

void DirectBlockStore::DeleteAsync(ContextSPtr, DeleteReq req,
                                   StatusCallback callback) {
  const auto shard = req.handle.Hash();
  if (Admit(shard, callback))
    DeliverAsync(shard, Status::OK(), std::move(callback),
                 /*release_inflight=*/true);
}

}  // namespace dingofs::client::vfs
