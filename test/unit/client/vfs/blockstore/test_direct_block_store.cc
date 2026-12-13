// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#include <future>
#include <thread>

#include "client/vfs/blockstore/direct_block_store.h"
#include "client/vfs/common/completion_lane.h"
#include "common/blockaccess/prefix_block_accesser.h"
#include "common/options/cache.h"
#include "common/options/client.h"
#include "test/unit/client/vfs/mock/mock_vfs_hub.h"
#include "test/unit/common/blockaccess/mock/mock_accesser.h"

namespace dingofs::client::vfs {
namespace {
using namespace std::chrono_literals;
using ::testing::_;
using ::testing::Return;
using ::testing::SaveArg;

class PollerMock : public blockaccess::MockBlockAccesser {
 public:
  blockaccess::CallbackDomain GetCallbackDomain() const override {
    return blockaccess::CallbackDomain::kPollerSensitive;
  }
};

class DirectBlockStoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    lane.Start();
    ON_CALL(hub, GetCompletionLane()).WillByDefault(Return(&lane));
    ASSERT_TRUE(store.Start().ok());
  }

  void TearDown() override {
    store.Shutdown();
    lane.Stop();
  }

  // The callback must have run on the lane when this future becomes ready.
  StatusCallback OnLane(std::promise<Status>& done) {
    return [this, &done](Status s) {
      EXPECT_TRUE(lane.IsOnCompletionLane());
      done.set_value(std::move(s));
    };
  }

  ::testing::NiceMock<test::MockVFSHub> hub;
  CompletionLane lane{2};
  PollerMock* backend = new PollerMock;
  blockaccess::PrefixBlockAccesser prefix{"myfs",
                                          std::unique_ptr<PollerMock>(backend)};
  DirectBlockStore store{&hub, &prefix};
  BlockHandle block{981, BlockKey(1032, 2, 8)};
};

class RetryTimer final : public Executor {
 public:
  bool Start() override { return true; }
  bool Stop() override { return true; }
  bool Execute(std::function<void()>) override { return false; }
  bool Schedule(std::function<void()> task, int delay_ms) override {
    EXPECT_FALSE(pending);
    delay = delay_ms;
    if (reject) return false;
    pending = std::move(task);
    return true;
  }
  int ThreadNum() const override { return 1; }
  int TaskNum() const override { return pending ? 1 : 0; }
  std::string Name() const override { return "retry"; }

  void Fire() {
    ASSERT_TRUE(pending);
    std::exchange(pending, {})();
  }
  std::function<void()> pending;
  int delay = 0;
  bool reject = false;
};

// Inject one failed submission. Successful retries go through the real
// BlockAccesserImpl completion wrapper on a fake poller, without a DAOS pool.
class DaosFaultAccesser final : public blockaccess::BlockAccesserImpl {
 public:
  using BlockAccesserImpl::BlockAccesserImpl;

  void AsyncGet(const std::string& key,
                blockaccess::GetObjectAsyncContextSPtr op) override {
    if (!FailFirst(op)) BlockAccesserImpl::AsyncGet(key, std::move(op));
  }

  void AsyncPut(const std::string& key,
                blockaccess::PutObjectAsyncContextSPtr op) override {
    if (!FailFirst(op)) BlockAccesserImpl::AsyncPut(key, std::move(op));
  }

  Status error;
  int attempts = 0;

 private:
  template <typename Op>
  bool FailFirst(const Op& op) {
    EXPECT_EQ(op->max_retries, 0u);
    EXPECT_FALSE(op->backend_retried);
    if (++attempts != 1) return false;
    op->status = error;
    op->cb(op);
    return true;
  }
};

TEST_F(DirectBlockStoreTest, DaosRetryOwnershipAndFatalErrors) {
  gflags::FlagSaver flags;
  blockaccess::FLAGS_use_fake_poller_accesser = true;
  blockcache::FLAGS_storage_put_max_tries = 2;
  blockcache::FLAGS_storage_get_max_tries = 2;
  blockcache::FLAGS_storage_get_notfound_max_tries = 2;
  blockaccess::BlockAccessOptions options{};
  options.type = blockaccess::AccesserType::kDaos;
  DaosFaultAccesser accesser(options);
  ASSERT_TRUE(accesser.Init().ok());
  DirectBlockStore direct(&hub, &accesser);
  ASSERT_TRUE(direct.Start().ok());
  EXPECT_EQ(direct.GetCallbackDomain(),
            blockaccess::CallbackDomain::kPollerSensitive);
  RetryTimer timer;
  ON_CALL(hub, GetReadCleanupExecutor()).WillByDefault(Return(&timer));

  auto check = [&](Status error, bool put, bool retry) {
    SCOPED_TRACE(error.ToString());
    accesser.error = error;
    accesser.attempts = 0;
    std::promise<Status> done;
    auto cb = [&](Status s) { done.set_value(std::move(s)); };
    uint8_t byte = 0;
    if (put) {
      direct.PutAsync(nullptr, {block, IOBuffer("abc", 3)}, cb);
    } else {
      direct.RangeAsync(nullptr, {block, 0, 1, {&byte, 0, 1}}, cb);
    }
    EXPECT_EQ(timer.TaskNum(), retry ? 1 : 0);
    if (timer.pending) timer.Fire();
    auto result = done.get_future().get();
    EXPECT_EQ(accesser.attempts, retry ? 2 : 1);
    EXPECT_EQ(result.ToString(), (retry ? Status::OK() : error).ToString());
  };
  for (bool put : {false, true}) {
    check(Status::NoSpace("full"), put, false);
    check(Status::NoPermission("denied"), put, false);
    check(Status::NoPermitted("forbidden"), put, false);
    check(Status::InvalidParam("invalid"), put, false);
    check(Status::Timeout("transient"), put, true);
    check(Status::NotFound("missing"), put, !put);
  }
  direct.Shutdown();
}

TEST_F(DirectBlockStoreTest, RetriesGetAndPutWithoutLosingPayload) {
  gflags::FlagSaver flags;
  blockcache::FLAGS_storage_put_max_tries = 2;
  blockcache::FLAGS_storage_get_max_tries = 2;
  RetryTimer timer;
  ON_CALL(hub, GetReadCleanupExecutor()).WillByDefault(Return(&timer));
  const auto key = "myfs/" + block.StoreKey();
  EXPECT_CALL(*backend, AsyncPut(key, _))
      .WillOnce([](auto, auto op) {
        op->status = Status::IoError("retry");
        op->cb(op);
      })
      .WillOnce([](auto, auto op) {
        EXPECT_TRUE(op->status.ok());
        EXPECT_EQ(std::string(op->payload.Segments()[0].data, 3), "abc");
        op->cb(op);
      });
  std::promise<Status> wrote, read;
  store.PutAsync(nullptr, {block, IOBuffer("abc", 3)}, OnLane(wrote));
  EXPECT_EQ(timer.delay, 50);
  timer.Fire();
  ASSERT_TRUE(wrote.get_future().get().ok());

  EXPECT_CALL(*backend, AsyncGet(key, _))
      .WillOnce([](auto, auto op) {
        op->status = Status::Timeout("retry");
        op->cb(op);
      })
      .WillOnce([](auto, auto op) {
        op->actual_len = 1;
        op->buf[0] = 'x';
        op->cb(op);
      });
  uint8_t byte = 0;
  store.RangeAsync(nullptr, {block, 0, 1, {&byte, 0, 1}}, OnLane(read));
  std::thread worker([&] { timer.Fire(); });
  worker.join();
  ASSERT_TRUE(read.get_future().get().ok());
  EXPECT_EQ(byte, 'x');
  EXPECT_FALSE(timer.pending);
}

TEST_F(DirectBlockStoreTest, RetryBudgetsAndTerminalErrors) {
  gflags::FlagSaver flags;
  blockcache::FLAGS_storage_put_max_tries = 2;
  blockcache::FLAGS_storage_get_max_tries = 2;
  blockcache::FLAGS_storage_get_notfound_max_tries = 3;
  RetryTimer timer;
  ON_CALL(hub, GetReadCleanupExecutor()).WillByDefault(Return(&timer));
  uint8_t byte = 0;
  auto get = [&](Status error, int attempts) {
    int calls = 0;
    EXPECT_CALL(*backend, AsyncGet(_, _))
        .Times(attempts)
        .WillRepeatedly([&](auto, auto op) {
          ++calls;
          op->status = error;
          op->cb(op);
        });
    std::promise<Status> done;
    store.RangeAsync(nullptr, {block, 0, 1, {&byte, 0, 1}}, OnLane(done));
    for (int i = 1; i < attempts; ++i) {
      EXPECT_EQ(timer.delay, 50 * i);
      timer.Fire();
    }
    EXPECT_FALSE(timer.pending);
    EXPECT_EQ(calls, attempts);
    auto s = done.get_future().get();
    if (error.ok())
      EXPECT_TRUE(s.IsIoError());  // Short read.
    else
      EXPECT_EQ(s.ToString(), error.ToString());
  };
  get(Status::NotFound("missing"), 3);
  get(Status::Timeout("busy"), 2);
  get(Status::OK(), 1);
  get(Status::NotSupport("unsupported"), 1);
  EXPECT_CALL(*backend, AsyncPut(_, _))
      .WillOnce([](auto, auto op) {
        op->status = Status::IoError("first");
        op->cb(op);
      })
      .WillOnce([](auto, auto op) {
        op->status = Status::Timeout("last");
        op->cb(op);
      });
  std::promise<Status> done;
  store.PutAsync(nullptr, {block, IOBuffer("abc", 3)}, OnLane(done));
  timer.Fire();
  EXPECT_EQ(done.get_future().get().ToString(),
            Status::Timeout("last").ToString());
  timer.reject = true;
  get(Status::IoError("no timer"), 1);
}

TEST_F(DirectBlockStoreTest, ShutdownDrainsPendingRetryWithoutResubmitting) {
  gflags::FlagSaver flags;
  blockcache::FLAGS_storage_get_max_tries = 2;
  RetryTimer timer;
  ON_CALL(hub, GetReadCleanupExecutor()).WillByDefault(Return(&timer));
  EXPECT_CALL(*backend, AsyncGet(_, _)).WillOnce([](auto, auto op) {
    op->status = Status::IoError("retry");
    op->cb(op);
  });
  uint8_t byte = 0;
  std::promise<Status> done;
  store.RangeAsync(nullptr, {block, 0, 1, {&byte, 0, 1}},
                   [&](Status s) { done.set_value(std::move(s)); });
  ASSERT_TRUE(timer.pending);
  auto closing = std::async(std::launch::async, [&] { store.Shutdown(); });
  for (;;) {
    std::promise<Status> probe;
    store.PrefetchAsync(nullptr, {block}, OnLane(probe));
    if (probe.get_future().get().IsStop()) break;
  }
  EXPECT_EQ(closing.wait_for(0s), std::future_status::timeout);
  timer.Fire();
  EXPECT_TRUE(done.get_future().get().IsAbort());
  EXPECT_EQ(closing.wait_for(5s), std::future_status::ready);
}

TEST_F(DirectBlockStoreTest, StoreKeyMatchesBucketedFilename) {
  const BlockKey key(1234567, 2, 4096);
  EXPECT_EQ(key.StoreKey(), fmt::format("{}/{}/{}/{}", BlockKey::kStoreDir, 1,
                                        1234, key.Filename()));
}

TEST_F(DirectBlockStoreTest, PrefixAndSegmentedPayloadSurviveSubmission) {
  EXPECT_FALSE(store.EnableCache());
  EXPECT_EQ(store.GetCallbackDomain(),
            blockaccess::CallbackDomain::kPollerSensitive);
  const auto key = "myfs/" + block.StoreKey();
  std::promise<Status> wrote;
  blockaccess::PutObjectAsyncContextSPtr put;
  EXPECT_CALL(*backend, AsyncPut(key, _)).WillOnce(SaveArg<1>(&put));
  auto owned = std::make_shared<std::string>("abcdefgh");
  std::weak_ptr<std::string> lifetime = owned;
  IOBuffer bytes;
  bytes.AppendUserData(owned->data(), 3, [owned](void*) {});
  bytes.AppendUserData(owned->data() + 3, 5, [owned](void*) {});
  const auto* original = owned->data();
  owned.reset();
  store.PutAsync(nullptr, {block, std::move(bytes), true}, [&](Status s) {
    EXPECT_TRUE(lifetime.expired());
    wrote.set_value(std::move(s));
  });
  ASSERT_TRUE(put);
  EXPECT_FALSE(lifetime.expired());
  EXPECT_EQ(put->origin_key, block.StoreKey());
  ASSERT_EQ(put->payload.SegmentCount(), 2u);
  EXPECT_EQ(put->payload.Segments()[0].data, original);
  EXPECT_EQ(put->payload.Segments()[1].data, original + 3);
  put->cb(put);
  EXPECT_TRUE(wrote.get_future().get().ok());
  put.reset();
  EXPECT_TRUE(lifetime.expired());

  uint8_t dst[6]{};
  EXPECT_CALL(*backend, AsyncGet(key, _)).WillOnce([&](const auto&, auto op) {
    EXPECT_EQ(op->origin_key, block.StoreKey());
    EXPECT_EQ(op->offset, 4);
    EXPECT_EQ(op->len, 3);
    EXPECT_EQ(op->buf, reinterpret_cast<char*>(dst + 1));
    std::memcpy(op->buf, "xyz", 3);
    op->actual_len = 3;
    op->cb(op);
  });
  std::promise<Status> read;
  store.RangeAsync(nullptr, {block, 4, 3, {dst, 1, 3}}, OnLane(read));
  EXPECT_TRUE(read.get_future().get().ok());
  EXPECT_EQ(std::string(reinterpret_cast<char*>(dst + 1), 3), "xyz");
}

TEST_F(DirectBlockStoreTest, ZeroLengthInvalidRangesAndPrefetchUseLane) {
  std::promise<Status> zero, invalid, too_small, empty_put, prefetch;
  uint8_t byte = 0;
  store.RangeAsync(nullptr, {block, 0, 0, {}}, OnLane(zero));
  store.RangeAsync(nullptr, {block, 0, 1, {}}, OnLane(invalid));
  store.RangeAsync(nullptr, {block, 0, 2, {&byte, 0, 1}}, OnLane(too_small));
  store.PutAsync(nullptr, {block, {}, false}, OnLane(empty_put));
  store.PrefetchAsync(nullptr, {block}, OnLane(prefetch));
  EXPECT_TRUE(zero.get_future().get().ok());
  EXPECT_TRUE(invalid.get_future().get().IsInvalidParam());
  EXPECT_TRUE(too_small.get_future().get().IsInvalidParam());
  EXPECT_TRUE(empty_put.get_future().get().IsInvalidParam());
  EXPECT_TRUE(prefetch.get_future().get().ok());
}

TEST_F(DirectBlockStoreTest, DeleteCompletesOnLaneAndHonorsShutdown) {
  std::promise<Status> deleted, stopped;
  store.DeleteAsync(nullptr, {block}, OnLane(deleted));
  EXPECT_TRUE(deleted.get_future().get().ok());
  store.Shutdown();
  store.DeleteAsync(nullptr, {block}, OnLane(stopped));
  EXPECT_TRUE(stopped.get_future().get().IsStop());
}

TEST_F(DirectBlockStoreTest, EarlierBlockShortReadSurvivesLaterFullCompletion) {
  blockaccess::GetObjectAsyncContextSPtr short_op, full_op;
  EXPECT_CALL(*backend, AsyncGet(_, _))
      .WillOnce(SaveArg<1>(&short_op))
      .WillOnce(SaveArg<1>(&full_op));
  uint8_t dst[8]{};
  std::promise<Status> short_read, full_read;
  store.RangeAsync(nullptr, {block, 0, 4, {dst, 0, 4}},
                   [&](Status s) { short_read.set_value(s); });
  BlockHandle second{981, BlockKey(1032, 3, 8)};
  store.RangeAsync(nullptr, {second, 0, 4, {dst, 4, 4}},
                   [&](Status s) { full_read.set_value(s); });
  short_op->actual_len = 3;
  short_op->cb(short_op);
  full_op->actual_len = 4;
  full_op->cb(full_op);
  auto s = short_read.get_future().get();
  EXPECT_TRUE(s.IsIoError());
  EXPECT_THAT(s.ToString(),
              ::testing::HasSubstr("short read key=" + block.StoreKey() +
                                   ", expected=4, actual=3"));
  EXPECT_TRUE(full_read.get_future().get().ok());
}

TEST_F(DirectBlockStoreTest,
       InlineErrorHopsAndEarlyWorkerCompletionStaysOnWorker) {
  EXPECT_CALL(*backend, AsyncPut(_, _)).WillOnce([](const auto&, auto op) {
    op->status = Status::IoError("inline failure");
    op->cb(op);
  });
  std::promise<Status> failure;
  store.PutAsync(nullptr, {block, IOBuffer("a", 1)}, OnLane(failure));
  EXPECT_TRUE(failure.get_future().get().IsIoError());

  std::thread::id poller;
  EXPECT_CALL(*backend, AsyncGet(_, _)).WillOnce([&](const auto&, auto op) {
    std::thread worker([&] {
      poller = std::this_thread::get_id();
      op->actual_len = op->len;
      op->cb(op);
    });
    worker.join();
  });
  uint8_t byte = 0;
  std::promise<std::thread::id> delivery;
  store.RangeAsync(nullptr, {block, 0, 1, {&byte, 0, 1}}, [&](Status s) {
    EXPECT_TRUE(s.ok());
    delivery.set_value(std::this_thread::get_id());
  });
  EXPECT_EQ(delivery.get_future().get(), poller);
}

TEST_F(DirectBlockStoreTest, ShutdownRejectsNewWorkAndWaitsForCallbackReturn) {
  // A blocked inline callback occupies one lane shard. Use the other to
  // observe rejection, proving Shutdown has closed admission.
  BlockHandle probe{981, BlockKey(1032, 5, 8)};
  ASSERT_NE(probe.Hash() % lane.NumShards(), block.Hash() % lane.NumShards());

  for (bool inline_completion : {false, true}) {
    for (bool is_put : {false, true}) {
      SCOPED_TRACE(::testing::Message()
                   << "inline=" << inline_completion << " put=" << is_put);
      ASSERT_TRUE(store.Start().ok());
      std::thread poller;
      auto complete = [&](auto op) {
        if (inline_completion) {
          op->cb(op);
        } else {
          poller = std::thread([op] { op->cb(op); });
        }
      };
      std::promise<void> entered, release;
      auto released = release.get_future();
      auto callback = [&](Status s) {
        EXPECT_TRUE(s.ok());
        EXPECT_EQ(lane.IsOnCompletionLane(), inline_completion);
        entered.set_value();
        released.wait();
      };
      uint8_t dst = 0;
      if (is_put) {
        EXPECT_CALL(*backend, AsyncPut(_, _))
            .WillOnce([&](const auto&, auto op) { complete(op); });
        store.PutAsync(nullptr, {block, IOBuffer("a", 1)}, callback);
      } else {
        EXPECT_CALL(*backend, AsyncGet(_, _))
            .WillOnce([&](const auto&, auto op) {
              op->actual_len = op->len;
              complete(op);
            });
        store.RangeAsync(nullptr, {block, 0, 1, {&dst, 0, 1}}, callback);
      }
      entered.get_future().wait();
      auto closing = std::async(std::launch::async, [&] { store.Shutdown(); });
      Status result;
      do {
        std::promise<Status> prefetch;
        store.PrefetchAsync(nullptr, {probe}, OnLane(prefetch));
        result = prefetch.get_future().get();
      } while (result.ok());
      EXPECT_TRUE(result.IsStop());
      std::promise<Status> put, read;
      store.PutAsync(nullptr, {probe, IOBuffer("a", 1)}, OnLane(put));
      store.RangeAsync(nullptr, {probe, 0, 0, {}}, OnLane(read));
      EXPECT_TRUE(put.get_future().get().IsStop());
      EXPECT_TRUE(read.get_future().get().IsStop());
      EXPECT_EQ(closing.wait_for(10ms), std::future_status::timeout);
      release.set_value();
      if (poller.joinable()) poller.join();
      closing.get();
    }
  }
}

TEST(DirectBlockStoreConfigTest, RejectsEachIncompatibleFlagBeforeMount) {
  gflags::FlagSaver restore;
  FLAGS_vfs_direct_block_store = true;
  FLAGS_vfs_use_fake_block_store = false;
  blockaccess::FLAGS_use_fake_block_access = false;
  blockcache::FLAGS_enable_cache = false;
  blockcache::FLAGS_cache_store = "disk";
  blockcache::FLAGS_cache_group.clear();
  blockcache::FLAGS_enable_stage = false;
  FLAGS_vfs_data_writeback = false;
  FLAGS_vfs_data_writeback_suffix.clear();
  blockaccess::FLAGS_io_max_inflight_async_bytes = 0;
  auto rejected = [](auto& flag, auto invalid, const char* message) {
    auto saved = flag;
    flag = invalid;
    TraceManager trace;
    VFSHubImpl hub({}, {}, trace);
    Status s = hub.Start(true);
    EXPECT_TRUE(s.IsInvalidParam()) << s.ToString();
    EXPECT_THAT(s.ToString(), ::testing::HasSubstr(message));
    flag = saved;
  };
  rejected(FLAGS_vfs_use_fake_block_store, true, "vfs_use_fake_block_store");
  rejected(blockaccess::FLAGS_use_fake_block_access, true,
           "use_fake_block_access");
  rejected(blockcache::FLAGS_enable_cache, true, "enable_cache");
  rejected(blockcache::FLAGS_cache_group, "group", "cache_group");
  rejected(blockcache::FLAGS_enable_stage, true, "enable_stage");
  rejected(FLAGS_vfs_data_writeback, true, "vfs_data_writeback");
  rejected(FLAGS_vfs_data_writeback_suffix, ".bin",
           "vfs_data_writeback_suffix");
  rejected(blockaccess::FLAGS_iops_total_limit, 1, "IOPS");
  rejected(blockaccess::FLAGS_iops_read_limit, 1, "IOPS");
  rejected(blockaccess::FLAGS_iops_write_limit, 1, "IOPS");
  rejected(blockaccess::FLAGS_io_bandwidth_total_mb, 1, "bandwidth");
  rejected(blockaccess::FLAGS_io_bandwidth_read_mb, 1, "bandwidth");
  rejected(blockaccess::FLAGS_io_bandwidth_write_mb, 1, "bandwidth");
  rejected(blockaccess::FLAGS_io_max_inflight_async_bytes, 1, "inflight");
}
}  // namespace
}  // namespace dingofs::client::vfs
