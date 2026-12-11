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
    EXPECT_TRUE(store.Shutdown().ok());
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
  DirectBlockStore store{&hub, "uuid", &prefix};
  BlockHandle block{981, BlockKey(1032, 2, 8)};
};

TEST_F(DirectBlockStoreTest, StoreKeyMatchesBucketedFilename) {
  const BlockKey key(1234567, 2, 4096);
  EXPECT_EQ(key.StoreKey(), fmt::format("{}/{}/{}/{}", BlockKey::kStoreDir, 1,
                                        1234, key.Filename()));
}

TEST_F(DirectBlockStoreTest, PrefixAndSegmentedPayloadSurviveSubmission) {
  EXPECT_FALSE(store.EnableCache());
  EXPECT_EQ(store.GetBlockCache(), nullptr);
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
      auto closing =
          std::async(std::launch::async, [&] { return store.Shutdown(); });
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
      EXPECT_TRUE(closing.get().ok());
    }
  }
}

TEST(DirectBlockStoreConfigTest, RejectsEachIncompatibleFlagBeforeMount) {
  gflags::FlagSaver restore;
  FLAGS_vfs_direct_block_store = true;
  FLAGS_vfs_use_fake_block_store = false;
  blockaccess::FLAGS_use_fake_block_access = false;
  cache::FLAGS_enable_cache = false;
  cache::FLAGS_cache_store = "disk";
  cache::FLAGS_cache_group.clear();
  cache::FLAGS_enable_stage = false;
  FLAGS_vfs_data_writeback = false;
  FLAGS_vfs_data_writeback_suffix.clear();
  blockaccess::FLAGS_io_max_inflight_async_bytes = 0;
  auto rejected = [](auto& flag, auto invalid, const char* message) {
    auto saved = flag;
    flag = invalid;
    VFSHubImpl hub({}, {});
    Status s = hub.Start(true);
    EXPECT_TRUE(s.IsInvalidParam()) << s.ToString();
    EXPECT_THAT(s.ToString(), ::testing::HasSubstr(message));
    flag = saved;
  };
  rejected(FLAGS_vfs_use_fake_block_store, true, "vfs_use_fake_block_store");
  rejected(blockaccess::FLAGS_use_fake_block_access, true,
           "use_fake_block_access");
  rejected(cache::FLAGS_enable_cache, true, "enable_cache");
  rejected(cache::FLAGS_cache_group, "group", "cache_group");
  rejected(cache::FLAGS_enable_stage, true, "enable_stage");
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
