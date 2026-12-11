// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#include <fcntl.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <thread>

#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/cleanup_executor.h"
#include "client/vfs/data/reader/file_reader.h"
#include "client/vfs/vfs_impl.h"
#include "common/const.h"
#include "test/unit/client/vfs/test_base.h"

namespace dingofs::client::vfs {
using namespace std::chrono_literals;
using testing::_;
using testing::Return;

class VFSAsyncFlushTest : public test::VFSTestBase {
 protected:
  static constexpr Ino kIno = 401;
  void SetUp() override {
    lane_.Start();
    cleanup_.Start();
    ON_CALL(*mock_hub_, GetTraceManager()).WillByDefault(Return(&trace_));
    ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane_));
    ON_CALL(*mock_hub_, GetCleanupExecutor()).WillByDefault(Return(&cleanup_));
    vfs_.reset(new VFSImpl(std::move(hub_uptr_)));
  }

  void TearDown() override {
    handle_manager_->Stop();
    cleanup_.Stop();
    lane_.Stop();
  }

  uint64_t Open(int flags) {
    uint64_t fh = 0;
    EXPECT_TRUE(vfs_->Open(ctx_, kIno, flags, &fh, nullptr).ok());
    return fh;
  }
  void Write(uint64_t fh) {
    uint64_t written = 0;
    EXPECT_TRUE(vfs_->Write(ctx_, kIno, "x", 1, 0, fh, &written).ok());
    EXPECT_EQ(written, 1);
  }
  template <class Submit>
  Status Await(Submit submit) {
    std::promise<Status> result;
    auto future = result.get_future();
    submit([&](Status s) { result.set_value(std::move(s)); });
    return future.get();
  }

  bool ReaderClosing(FileReader* reader) { return reader->closing_.load(); }

  // Pause the real write in metadata, then in the reader's invalidation lock.
  // Observe the exclusive claimant before letting either phase advance.
  void CheckWriteOrdering(std::function<void()> mutate) {
    auto fh = Open(O_RDWR);
    auto handle = handle_manager_->FindHandlerGuard(fh);
    auto* reader = handle->resources.reader;
    reader->ever_read_.store(true, std::memory_order_relaxed);
    std::unique_lock<std::mutex> hold_invalidation(reader->mutex_);
    std::promise<void> in_meta, release_meta;
    auto resume = release_meta.get_future();
    EXPECT_CALL(*mock_meta_system_, Write(_, kIno, _, 0, 1, fh))
        .WillOnce([&](auto&&...) {
          in_meta.set_value();
          resume.wait();
          return Status::OK();
        });

    auto write = std::async(std::launch::async, [&] { Write(fh); });
    in_meta.get_future().wait();
    auto exclusive = std::async(std::launch::async, mutate);
    const auto& shard = vfs_->write_barrier_.shards_[kIno & 63];
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!(shard.state.load() & InodeWriteBarrier::kExclusiveFlag) &&
           std::chrono::steady_clock::now() < deadline)
      std::this_thread::yield();
    EXPECT_EQ(shard.state.load(), InodeWriteBarrier::kExclusiveFlag + 1);
    // InvalidateByIno pins the reader before taking its mutex.
    auto refs = reader->refs_.load();
    release_meta.set_value();
    deadline = std::chrono::steady_clock::now() + 5s;
    while (reader->refs_.load() == refs &&
           std::chrono::steady_clock::now() < deadline)
      std::this_thread::yield();
    EXPECT_EQ(shard.state.load(), InodeWriteBarrier::kExclusiveFlag + 1);
    EXPECT_GT(reader->refs_.load(), refs);
    hold_invalidation.unlock();
    write.get();
    exclusive.get();
    EXPECT_EQ(shard.state.load(), 0u);
  }

  TraceManager trace_;
  BlockingLane lane_{1};
  CleanupExecutor cleanup_{1};
  std::unique_ptr<VFSImpl> vfs_;
};

TEST_F(VFSAsyncFlushTest, CleanDatasyncCompletesInline) {
  auto fh = Open(O_RDWR);
  EXPECT_CALL(*mock_block_store_, PutAsync).Times(0);
  EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
  EXPECT_CALL(*mock_hub_, GetBlockingLane()).Times(0);
  auto caller = std::this_thread::get_id();
  bool done = false;
  vfs_->FsyncAsync(ctx_, kIno, 1, fh, [&](Status s) {
    EXPECT_TRUE(s.ok());
    EXPECT_EQ(std::this_thread::get_id(), caller);
    done = true;
  });
  EXPECT_TRUE(done);
}

TEST_F(VFSAsyncFlushTest, DirtyDatasyncOnlyFlushesData) {
  auto fh = Open(O_RDWR);
  Write(fh);
  EXPECT_CALL(*mock_block_store_, PutAsync).Times(1);
  EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
  EXPECT_TRUE(
      Await([&](auto cb) { vfs_->FsyncAsync(ctx_, kIno, 1, fh, cb); }).ok());
}

TEST_F(VFSAsyncFlushTest, FullFsyncAndFlushCommitDataBeforeMetadata) {
  auto fh = Open(O_RDWR);
  for (bool fsync : {true, false}) {
    Write(fh);
    testing::InSequence sequence;
    EXPECT_CALL(*mock_meta_system_, WriteSlice(_, kIno, _, _, _))
        .WillOnce(Return(Status::OK()));
    EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, fh))
        .WillOnce([&](auto&&...) {
          EXPECT_TRUE(lane_.IsOnBlockingLane());
          return Status::IoError("metadata");
        });
    EXPECT_TRUE(Await([&](auto cb) {
                  if (fsync)
                    vfs_->FsyncAsync(ctx_, kIno, 0, fh, cb);
                  else
                    vfs_->FlushAsync(ctx_, kIno, fh, cb);
                }).IsIoError());
  }
}

TEST_F(VFSAsyncFlushTest, InternalAndReadOnlyFlush) {
  auto fh = Open(O_RDONLY);
  EXPECT_CALL(*mock_block_store_, PutAsync).Times(0);
  EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
  EXPECT_CALL(*mock_meta_system_, TryFlushLocal(_, kIno, fh, _))
      .WillOnce(
          testing::DoAll(testing::SetArgPointee<3>(Status::OK()), Return(true)))
      .WillOnce(Return(false));
  for (auto ino : {kStatsIno, kIno}) {
    EXPECT_TRUE(
        Await([&](auto cb) { vfs_->FlushAsync(ctx_, ino, fh, cb); }).ok());
  }
  lane_.Stop();
  EXPECT_TRUE(
      Await([&](auto cb) { vfs_->FlushAsync(ctx_, kIno, fh, cb); }).IsAbort());
}

TEST_F(VFSAsyncFlushTest, ReleaseClosesReaderAndSessionEvenOnWritebackError) {
  for (bool fail : {true, false}) {
    auto fh = Open(O_RDWR);
    Write(fh);
    auto* reader = handle_manager_->FindHandlerGuard(fh)->resources.reader;
    {
      testing::InSequence sequence;
      EXPECT_CALL(*mock_meta_system_, WriteSlice(_, kIno, _, _, _))
          .WillOnce([&](auto&&...) {
            EXPECT_TRUE(ReaderClosing(reader));
            return fail ? Status::IoError("data") : Status::OK();
          });
      EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, &lane_))
          .WillOnce(Return(Status::Abort("close")));
    }
    auto s = Await([&](auto cb) {
      vfs_->ReleaseAsync(ctx_, kIno, fh, [&, cb](Status s) {
        EXPECT_FALSE(handle_manager_->FindHandlerForRelease(fh));
        EXPECT_EQ(writer_table_->Size(), 0u);
        cb(s);
      });
    });
    EXPECT_TRUE(fail ? s.IsIoError() : s.IsAbort());
  }
}

TEST_F(VFSAsyncFlushTest, ReleaseDetachedAndMissingHandle) {
  auto fh = Open(O_RDONLY);
  ASSERT_TRUE(handle_manager_->Stop().ok());
  EXPECT_CALL(*mock_meta_system_, TryAsyncClose).Times(0);
  for (int i = 0; i < 2; ++i) {
    EXPECT_TRUE(
        Await([&](auto cb) { vfs_->ReleaseAsync(ctx_, kIno, fh, cb); }).ok());
    EXPECT_FALSE(handle_manager_->FindHandlerForRelease(fh));
  }
}

TEST_F(VFSAsyncFlushTest, SetSizeWaitsForWriteInvalidation) {
  CheckWriteOrdering([&] {
    Attr attr{};
    EXPECT_TRUE(vfs_->SetAttr(ctx_, kIno, kSetAttrSize, attr, &attr).ok());
  });
}

TEST_F(VFSAsyncFlushTest, FallocateWaitsForWriteInvalidation) {
  CheckWriteOrdering(
      [&] { EXPECT_TRUE(vfs_->Fallocate(ctx_, kIno, 0, 0, 1).ok()); });
}

TEST_F(VFSAsyncFlushTest, CopyWaitsForDestinationWriteInvalidation) {
  CheckWriteOrdering([&] {
    uint64_t copied;
    EXPECT_TRUE(
        vfs_->CopyFileRange(ctx_, kIno - 1, 0, 0, kIno, 0, 0, 1, 0, &copied)
            .ok());
  });
}

TEST_F(VFSAsyncFlushTest, ConcurrentCopiesOrderAndDeduplicateShards) {
  EXPECT_CALL(*mock_meta_system_, CopyFileRange)
      .WillRepeatedly(Return(Status::OK()));
  std::promise<void> start;
  auto ready = start.get_future().share();
  auto copy = [&](Ino src, Ino dst) {
    ready.wait();
    for (int i = 0; i < 100; ++i) {
      uint64_t copied;
      EXPECT_TRUE(
          vfs_->CopyFileRange(ctx_, src, 0, 0, dst, 1, 0, 1, 0, &copied).ok());
    }
  };
  std::thread forward(copy, 63, 64), reverse(copy, 64, 63), same(copy, 64, 64),
      collision(copy, 64, 128);
  start.set_value();
  forward.join();
  reverse.join();
  same.join();
  collision.join();
}
}  // namespace dingofs::client::vfs
