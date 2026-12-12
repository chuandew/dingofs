// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#ifndef DINGOFS_CLIENT_VFS_BLOCKSTORE_DIRECT_BLOCK_STORE_H_
#define DINGOFS_CLIENT_VFS_BLOCKSTORE_DIRECT_BLOCK_STORE_H_

#include "client/vfs/blockstore/block_store.h"
#include "common/blockaccess/block_accesser.h"
#include "utils/drain_gate.h"

namespace dingofs::client::vfs {

class VFSHub;

class DirectBlockStore final : public BlockStore {
 public:
  DirectBlockStore(VFSHub* hub, blockaccess::BlockAccesser* block_accesser)
      : hub_(hub), block_accesser_(block_accesser) {}
  blockaccess::CallbackDomain GetCallbackDomain() const override {
    return block_accesser_->GetCallbackDomain();
  }

  Status Start() override;
  void Shutdown() override;
  void RangeAsync(ContextSPtr ctx, RangeReq req,
                  StatusCallback callback) override;
  void PutAsync(ContextSPtr ctx, PutReq req, StatusCallback callback) override;
  void PrefetchAsync(ContextSPtr ctx, PrefetchReq req,
                     StatusCallback callback) override;
  void DeleteAsync(ContextSPtr ctx, DeleteReq req,
                   StatusCallback callback) override;
  bool EnableCache() const override { return false; }

 private:
  template <typename Base>
  struct DirectContext;
  struct DirectGetContext;
  struct DirectPutContext;

  bool Admit(uint64_t shard_key, StatusCallback& cb);
  void DeliverAsync(uint64_t shard_key, Status s, StatusCallback cb,
                    bool release_inflight);

  VFSHub* const hub_;
  blockaccess::BlockAccesser* const block_accesser_;
  std::atomic<bool> stopping_{true};
  utils::DrainGate inflight_ops_;
  std::mutex lifecycle_mu_;
};

}  // namespace dingofs::client::vfs

#endif  // DINGOFS_CLIENT_VFS_BLOCKSTORE_DIRECT_BLOCK_STORE_H_
