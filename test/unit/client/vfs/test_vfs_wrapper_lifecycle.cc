/*
 * Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <vector>

#include "client/vfs/vfs_wrapper.h"
#include "common/const.h"
#include "common/options/client.h"

namespace dingofs {
namespace client {

using ::testing::_;
using ::testing::Invoke;
using ::testing::Return;

namespace {

class MockLifecycleVFS : public vfs::VFS {
 public:
  MOCK_METHOD(Status, Start, (bool), (override));
  MOCK_METHOD(void, OnQuiescing, (), (override));
  MOCK_METHOD(Status, Stop, (bool), (override));
  MOCK_METHOD(bool, Dump, (ContextSPtr, Json::Value&), (override));
  MOCK_METHOD(bool, Load, (ContextSPtr, const Json::Value&), (override));
  MOCK_METHOD(Status, Lookup, (ContextSPtr, Ino, const std::string&, Attr*),
              (override));
  MOCK_METHOD(Status, GetAttr, (ContextSPtr, Ino, Attr*), (override));
  MOCK_METHOD(Status, SetAttr, (ContextSPtr, Ino, int, const Attr&, Attr*),
              (override));
  MOCK_METHOD(Status, Fallocate, (ContextSPtr, Ino, int, uint64_t, uint64_t),
              (override));
  MOCK_METHOD(Status, CopyFileRange,
              (ContextSPtr, Ino, uint64_t, uint64_t, Ino, uint64_t, uint64_t,
               uint64_t, uint32_t, uint64_t*),
              (override));
  MOCK_METHOD(Status, ReadLink, (ContextSPtr, Ino, std::string*), (override));
  MOCK_METHOD(Status, MkNod,
              (ContextSPtr, Ino, const std::string&, uint32_t, uint32_t,
               uint32_t, uint64_t, Attr*),
              (override));
  MOCK_METHOD(Status, Unlink, (ContextSPtr, Ino, const std::string&),
              (override));
  MOCK_METHOD(Status, Symlink,
              (ContextSPtr, Ino, const std::string&, uint32_t, uint32_t,
               const std::string&, Attr*),
              (override));
  MOCK_METHOD(Status, Rename,
              (ContextSPtr, Ino, const std::string&, Ino, const std::string&),
              (override));
  MOCK_METHOD(Status, Link, (ContextSPtr, Ino, Ino, const std::string&, Attr*),
              (override));
  MOCK_METHOD(Status, Open, (ContextSPtr, Ino, int, uint64_t*, bool*),
              (override));
  MOCK_METHOD(Status, Create,
              (ContextSPtr, Ino, const std::string&, uint32_t, uint32_t,
               uint32_t, int, uint64_t*, Attr*),
              (override));
  MOCK_METHOD(Status, Read,
              (ContextSPtr, Ino, DataBuffer*, uint64_t, uint64_t, uint64_t,
               uint64_t*),
              (override));
  MOCK_METHOD(Status, Write,
              (ContextSPtr, Ino, const char*, uint64_t, uint64_t, uint64_t,
               uint64_t*),
              (override));
  MOCK_METHOD(Status, Flush, (ContextSPtr, Ino, uint64_t), (override));
  MOCK_METHOD(Status, Release, (ContextSPtr, Ino, uint64_t), (override));
  MOCK_METHOD(Status, Fsync, (ContextSPtr, Ino, int, uint64_t), (override));
  MOCK_METHOD(Status, SetXattr,
              (ContextSPtr, Ino, const std::string&, const std::string&, int),
              (override));
  MOCK_METHOD(Status, GetXattr,
              (ContextSPtr, Ino, const std::string&, std::string*), (override));
  MOCK_METHOD(Status, RemoveXattr, (ContextSPtr, Ino, const std::string&),
              (override));
  MOCK_METHOD(Status, ListXattr, (ContextSPtr, Ino, std::vector<std::string>*),
              (override));
  MOCK_METHOD(Status, MkDir,
              (ContextSPtr, Ino, const std::string&, uint32_t, uint32_t,
               uint32_t, Attr*),
              (override));
  MOCK_METHOD(Status, OpenDir, (ContextSPtr, Ino, uint64_t*, bool&),
              (override));
  MOCK_METHOD(Status, ReadDir,
              (ContextSPtr, Ino, uint64_t, uint64_t, bool, ReadDirHandler,
               uint32_t&),
              (override));
  MOCK_METHOD(Status, ReleaseDir, (ContextSPtr, Ino, uint64_t), (override));
  MOCK_METHOD(Status, RmDir, (ContextSPtr, Ino, const std::string&),
              (override));
  MOCK_METHOD(Status, StatFs, (ContextSPtr, Ino, FsStat*), (override));
  MOCK_METHOD(Status, Ioctl,
              (ContextSPtr, Ino, uint32_t, unsigned int, unsigned, const void*,
               size_t, char*, size_t),
              (override));
  MOCK_METHOD(uint64_t, GetFsId, (), (override));
  MOCK_METHOD(double, GetAttrTimeout, (const FileType&), (override));
  MOCK_METHOD(double, GetEntryTimeout, (const FileType&), (override));
  MOCK_METHOD(uint64_t, GetMaxNameLength, (), (override));
  MOCK_METHOD(TraceManager*, GetTraceManager, (), (override));
  MOCK_METHOD(Status, GetInfo, (std::string*), (override));
};

}  // namespace

class VFSWrapperLifecycleTest : public ::testing::Test {
 protected:
  void SetUp() override {
    previous_access_logging_ = FLAGS_vfs_access_logging;
    FLAGS_vfs_access_logging = false;
    auto core = std::make_unique<MockLifecycleVFS>();
    core_ = core.get();
    wrapper_.vfs_ = std::move(core);
    wrapper_.lifecycle_state_ = VFSWrapper::LifecycleState::kRunning;
    wrapper_.UpdateAdmitBitLocked();
    wrapper_.fs_id_ = 10;
    wrapper_.max_name_length_ = 255;
    wrapper_.attr_timeout_ = 1.0;
    wrapper_.entry_timeout_ = 2.0;
    wrapper_.immutable_values_published_.store(true, std::memory_order_release);
  }

  void TearDown() override {
    FLAGS_vfs_access_logging = previous_access_logging_;
  }

  void InitMetrics() {
    wrapper_.client_op_metric_ =
        std::make_unique<metrics::client::ClientOpMetric>();
  }
  auto& Metrics() { return *wrapper_.client_op_metric_; }
  auto Lease() { return wrapper_.TryAcquireOperation(); }
  bool DrainWaiting() {
    std::lock_guard<std::mutex> lock(wrapper_.lifecycle_mutex_);
    return wrapper_.handover_admit_paused_;
  }
  uint64_t ActiveOperations() const { return wrapper_.ActiveOperations(); }
  VFSWrapper wrapper_;
  MockLifecycleVFS* core_{nullptr};
  bool previous_access_logging_{true};
};

TEST_F(VFSWrapperLifecycleTest, HandoverDrainPausesAndResumesAdmission) {
  auto lease = Lease();
  ASSERT_TRUE(lease);
  EXPECT_TRUE(
      wrapper_.WaitHandoverDrain(std::chrono::steady_clock::now()).IsTimeout());
  EXPECT_TRUE(Lease());
  lease.reset();
  EXPECT_TRUE(
      wrapper_.WaitHandoverDrain(std::chrono::steady_clock::now()).ok());
  EXPECT_FALSE(Lease());
  wrapper_.ResumeHandoverAdmit();
  EXPECT_TRUE(Lease());
}

TEST_F(VFSWrapperLifecycleTest, CancelWakesHandoverDrain) {
  auto lease = Lease();
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  auto drain = std::async(std::launch::async,
                          [&] { return wrapper_.WaitHandoverDrain(deadline); });
  while (!DrainWaiting() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  EXPECT_TRUE(DrainWaiting());
  EXPECT_FALSE(Lease());
  wrapper_.CancelHandoverDrain();
  EXPECT_TRUE(drain.get().IsStop());
  EXPECT_TRUE(Lease());
  EXPECT_TRUE(wrapper_.WaitHandoverDrain(deadline).IsStop());
}

TEST_F(VFSWrapperLifecycleTest, ConcurrentLeasesDrainResumeAndStop) {
  using namespace std::chrono_literals;
  std::atomic<bool> done{false};
  std::atomic<unsigned> started{0};
  std::vector<std::thread> workers;
  for (int i = 0; i < 4; ++i) {
    workers.emplace_back([&] {
      EXPECT_TRUE(Lease());
      ++started;
      while (!done.load(std::memory_order_relaxed)) {
        auto lease = Lease();
        std::this_thread::yield();
      }
    });
  }

  while (started.load() != workers.size()) std::this_thread::yield();

  for (int i = 0; i < 8; ++i) {
    auto held = Lease();
    EXPECT_TRUE(held);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    auto drain = std::async(std::launch::async, [&] {
      return wrapper_.WaitHandoverDrain(deadline);
    });
    while (!DrainWaiting() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::yield();
    EXPECT_TRUE(DrainWaiting());
    held.reset();
    EXPECT_EQ(drain.wait_until(deadline), std::future_status::ready);
    EXPECT_TRUE(drain.get().ok());
    EXPECT_EQ(ActiveOperations(), 0u);
    EXPECT_FALSE(Lease());
    wrapper_.ResumeHandoverAdmit();
  }

  EXPECT_CALL(*core_, Stop(false)).WillOnce([&](bool) {
    EXPECT_EQ(ActiveOperations(), 0u);
    return Status::OK();
  });
  EXPECT_TRUE(wrapper_.Stop().ok());
  done.store(true, std::memory_order_relaxed);
  for (auto& worker : workers) worker.join();
  EXPECT_FALSE(Lease());
  EXPECT_EQ(ActiveOperations(), 0u);
}

TEST_F(VFSWrapperLifecycleTest, OnQuiescingReleasesParkedOperationBeforeDrain) {
  auto lease = Lease();
  EXPECT_CALL(*core_, OnQuiescing()).WillOnce([&] {
    EXPECT_FALSE(Lease());
    lease.reset();
  });
  EXPECT_CALL(*core_, Stop(false)).WillOnce(Return(Status::OK()));
  EXPECT_TRUE(wrapper_.Stop(false).ok());
}

TEST_F(VFSWrapperLifecycleTest, AsyncReadLeaseLivesThroughReply) {
  InitMetrics();
  TraceManager trace;
  ON_CALL(*core_, GetTraceManager()).WillByDefault(Return(&trace));
  EXPECT_CALL(*core_, Read(_, 42, _, 1, 0, 2, _))
      .WillOnce(Return(Status::OK()));
  std::optional<VFSWrapper::AsyncOpToken> token;
  DataBuffer data;
  wrapper_.ReadAsync(Context{}, 42, &data, 1, 0, 2, nullptr,
                     [&](Status s, uint64_t bytes, auto result) {
                       EXPECT_TRUE(s.ok());
                       token.emplace(std::move(result));
                     });
  ASSERT_TRUE(token);
  EXPECT_TRUE(
      wrapper_.WaitHandoverDrain(std::chrono::steady_clock::now()).IsTimeout());
  token->Finish(Status::OK(), 0, 0);
  token->Finish(Status::OK(), 0, 0);
  EXPECT_TRUE(
      wrapper_.WaitHandoverDrain(std::chrono::steady_clock::now()).IsTimeout());
  token.reset();
  EXPECT_TRUE(
      wrapper_.WaitHandoverDrain(std::chrono::steady_clock::now()).ok());
}

TEST_F(VFSWrapperLifecycleTest, AsyncStatusLeaseLivesThroughReply) {
  InitMetrics();
  TraceManager trace;
  EXPECT_CALL(*core_, GetTraceManager()).WillRepeatedly(Return(&trace));
  EXPECT_CALL(*core_, Flush(_, 42, 2)).WillOnce(Return(Status::OK()));
  EXPECT_CALL(*core_, Fsync(_, 42, 1, 2)).WillOnce(Return(Status::OK()));
  EXPECT_CALL(*core_, Release(_, 42, 2)).WillOnce(Return(Status::OK()));
  using Submit = std::function<void(VFSWrapper::StatusReply)>;
  const std::vector<Submit> operations{
      [&](auto cb) { wrapper_.FlushAsync({}, 42, 2, std::move(cb)); },
      [&](auto cb) { wrapper_.FsyncAsync({}, 42, 1, 2, std::move(cb)); },
      [&](auto cb) { wrapper_.ReleaseAsync({}, 42, 2, std::move(cb)); }};
  for (const auto& submit : operations) {
    std::optional<VFSWrapper::AsyncOpToken> token;
    submit([&](Status s, auto result) {
      EXPECT_TRUE(s.ok());
      token.emplace(std::move(result));
    });
    ASSERT_TRUE(token);
    auto drain = [&] {
      return wrapper_.WaitHandoverDrain(std::chrono::steady_clock::now());
    };
    EXPECT_TRUE(drain().IsTimeout());
    token->Finish(Status::OK(), 0, 0);
    token->Finish(Status::OK(), 0, 0);
    EXPECT_TRUE(drain().IsTimeout());
    token.reset();
    EXPECT_TRUE(drain().ok());
    submit([](Status s, auto) { EXPECT_TRUE(s.IsStop()); });
    wrapper_.ResumeHandoverAdmit();
  }
  EXPECT_CALL(*core_, Stop(false)).WillOnce(Return(Status::OK()));
  ASSERT_TRUE(wrapper_.Stop().ok());
  for (const auto& submit : operations) {
    bool rejected = false;
    submit([&](Status s, auto) { rejected = s.IsStop(); });
    EXPECT_TRUE(rejected);
  }
}

TEST_F(VFSWrapperLifecycleTest, AsyncStatusInternalInodeMetrics) {
  InitMetrics();
  TraceManager trace;
  EXPECT_CALL(*core_, GetTraceManager()).WillRepeatedly(Return(&trace));
  EXPECT_CALL(*core_, Flush(_, kStatsIno, 2)).WillOnce(Return(Status::OK()));
  EXPECT_CALL(*core_, Fsync(_, kStatsIno, 0, 2)).WillOnce(Return(Status::OK()));
  EXPECT_CALL(*core_, Release(_, kStatsIno, 2)).WillOnce(Return(Status::OK()));
  auto failed_reply = [](Status s, auto token) {
    token.Finish(s, 0, -1);
    token.Finish(s, 0, -1);
  };
  wrapper_.FlushAsync({}, kStatsIno, 2, failed_reply);
  wrapper_.FsyncAsync({}, kStatsIno, 0, 2, failed_reply);
  wrapper_.ReleaseAsync({}, kStatsIno, 2, failed_reply);
  EXPECT_EQ(Metrics().opFlush.ecount.get_value(), 0u);
  EXPECT_EQ(Metrics().opFsync.ecount.get_value(), 1u);
  EXPECT_EQ(Metrics().opRelease.ecount.get_value(), 0u);
  EXPECT_EQ(Metrics().opAll.ecount.get_value(), 1u);
}

TEST_F(VFSWrapperLifecycleTest, StopWaitsForAdmittedOperation) {
  std::promise<void> entered;
  std::promise<void> release;
  auto release_future = release.get_future();
  std::atomic<bool> core_stopped{false};

  EXPECT_CALL(*core_, GetInfo(_)).WillOnce(Invoke([&](std::string*) {
    entered.set_value();
    release_future.wait();
    return Status::OK();
  }));
  EXPECT_CALL(*core_, Stop(false)).WillOnce(Invoke([&](bool) {
    core_stopped.store(true);
    return Status::OK();
  }));

  std::thread operation([&] {
    std::string info;
    EXPECT_TRUE(wrapper_.GetInfo(&info).ok());
  });
  ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(5)),
            std::future_status::ready);

  auto stop_future =
      std::async(std::launch::async, [&] { return wrapper_.Stop(false); });
  EXPECT_EQ(stop_future.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);
  EXPECT_FALSE(core_stopped.load());

  release.set_value();
  operation.join();
  EXPECT_TRUE(stop_future.get().ok());
  EXPECT_TRUE(core_stopped.load());
}

TEST_F(VFSWrapperLifecycleTest, ConcurrentStopRunsCoreStopOnce) {
  std::promise<void> stop_entered;
  std::promise<void> release_stop;
  auto release_future = release_stop.get_future();

  EXPECT_CALL(*core_, Stop(false)).WillOnce(Invoke([&](bool) {
    stop_entered.set_value();
    release_future.wait();
    return Status::OK();
  }));

  auto first =
      std::async(std::launch::async, [&] { return wrapper_.Stop(false); });
  ASSERT_EQ(stop_entered.get_future().wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  auto second =
      std::async(std::launch::async, [&] { return wrapper_.Stop(false); });

  EXPECT_EQ(second.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);
  release_stop.set_value();
  EXPECT_TRUE(first.get().ok());
  EXPECT_TRUE(second.get().ok());
}

TEST_F(VFSWrapperLifecycleTest, StoppedSessionRejectsBeforeCoreAccess) {
  EXPECT_CALL(*core_, Stop(false)).WillOnce(Return(Status::OK()));
  ASSERT_TRUE(wrapper_.Stop(false).ok());

  EXPECT_CALL(*core_, GetInfo(_)).Times(0);
  std::string info;
  Status status = wrapper_.GetInfo(&info);
  EXPECT_TRUE(status.IsStop());
  EXPECT_EQ(status.ToSysErrNo(), EIO);

  EXPECT_EQ(wrapper_.GetFsId(), 10u);
  EXPECT_EQ(wrapper_.GetMaxNameLength(), 255u);
  EXPECT_DOUBLE_EQ(wrapper_.GetAttrTimeout(kFile), 1.0);
  EXPECT_DOUBLE_EQ(wrapper_.GetEntryTimeout(kDirectory), 2.0);
}

}  // namespace client
}  // namespace dingofs
