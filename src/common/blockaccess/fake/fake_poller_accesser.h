// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#ifndef DINGOFS_COMMON_BLOCKACCESS_FAKE_FAKE_POLLER_ACCESSER_H_
#define DINGOFS_COMMON_BLOCKACCESS_FAKE_FAKE_POLLER_ACCESSER_H_

#include <atomic>
#include <chrono>
#include <mutex>

#include "common/blockaccess/fake/fake_accesser.h"

namespace dingofs::blockaccess {

// Shares the stateless synchronous fake operations. All accepted asynchronous
// operations complete on one of the fixed poller shards.
class FakePollerAccesser final : public FakeAccesser {
 public:
  explicit FakePollerAccesser(int num_threads = 4, uint32_t latency_us = 0);
  ~FakePollerAccesser() override;

  CallbackDomain GetCallbackDomain() const override {
    return CallbackDomain::kPollerSensitive;
  }
  bool Init() override;
  bool Destroy() override;
  void AsyncPut(const std::string&, PutObjectAsyncContextSPtr ctx) override;
  void AsyncGet(const std::string&, GetObjectAsyncContextSPtr ctx) override;
  void AsyncDelete(const std::string&,
                   DeleteObjectAsyncContextSPtr ctx) override;
  void AsyncBatchDelete(const std::list<std::string>&,
                        BatchDeleteObjectAsyncContextSPtr ctx) override;

 private:
  struct Shard;
  void Submit(std::function<void(Status)> complete);
  void Run(size_t index);
  int64_t TotalPosters() const;
  void StopPollers();

  const size_t num_shards_;
  const std::chrono::microseconds latency_;
  std::unique_ptr<Shard[]> shards_;
  std::atomic<size_t> rr_{0};
  std::atomic<bool> running_{false};
  // Workers may exit only after the last admitted poster has linked its task.
  std::atomic<bool> stop_workers_{false};
  std::mutex lifecycle_mu_;
};

}  // namespace dingofs::blockaccess

#endif  // DINGOFS_COMMON_BLOCKACCESS_FAKE_FAKE_POLLER_ACCESSER_H_
