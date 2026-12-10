// Copyright (c) 2026 dingodb.com, Inc.
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <future>
#include <set>
#include <thread>

#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/completion_lane.h"
#include "client/vfs/data/reader/chunk_reader.h"
#include "client/vfs/data/reader/file_reader.h"
#include "client/vfs/data/writer/file_writer.h"
#include "test/unit/client/vfs/test_base.h"
#include "utils/scoped_cleanup.h"

namespace dingofs::client::vfs {
namespace {
using namespace std::chrono_literals;
using testing::_;
using testing::Return;
constexpr int kBlock = 4096;
constexpr Ino kIno = 42;

class LocalMetadata : public test::MockMetaSystem {
 public:
  bool TryNewSliceIdLocal(Ino, uint64_t* id) override {
    if (!ids_cached) return false;
    *id = next_id.fetch_add(1);
    return true;
  }
  bool IsWriteSliceBlocking() const override { return blocking; }
  MOCK_METHOD(bool, TryReadSliceLocal,
              (ContextSPtr, Ino, uint64_t, uint64_t, std::vector<Slice>*,
               uint64_t*, Status*),
              (override));
  std::atomic<uint64_t> next_id{1};
  bool ids_cached = true;
  bool blocking = false;
};

class PollerStore : public test::MockBlockStore {
 public:
  blockaccess::CallbackDomain GetCallbackDomain() const override {
    return blockaccess::CallbackDomain::kPollerSensitive;
  }
};
}  // namespace

class RtcDataPathTest : public test::VFSTestBase {
 protected:
  void SetUp() override {
    FLAGS_vfs_inline_submit = true;
    FLAGS_vfs_inline_completion = true;
    auto meta = std::make_unique<testing::NiceMock<LocalMetadata>>();
    meta_ = meta.get();
    meta_wrapper_ = std::make_unique<MetaWrapper>(std::move(meta));
    ON_CALL(*mock_hub_, GetMetaSystem())
        .WillByDefault(Return(meta_wrapper_.get()));
    ON_CALL(*mock_hub_, GetFsInfo())
        .WillByDefault(Return(test::MakeTestFsInfo(1 << 20, kBlock)));
    ON_CALL(*mock_hub_, GetTraceManager()).WillByDefault(Return(&trace_));
  }

  // Observe the batch boundary under the same mutex as writer admission.
  bool WaitForWriters(ChunkWriter& writer, size_t count) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    do {
      {
        std::lock_guard<std::mutex> lock(writer.writer_mutex_);
        if (writer.writers_.size() == count) return true;
      }
      std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
  }

  gflags::FlagSaver flags_;
  LocalMetadata* meta_;
  TraceManager trace_;
};

TEST_F(RtcDataPathTest, SingleBlockFileFlushCompletesOnCaller) {
  EXPECT_CALL(*mock_hub_, GetWriteBackgroundExecutor()).Times(0);
  EXPECT_CALL(*mock_hub_, GetFlushExecutor()).Times(0);
  EXPECT_CALL(*mock_hub_, GetCBExecutor()).Times(0);
  EXPECT_CALL(*meta_, NewSliceId).Times(0);
  const auto caller = std::this_thread::get_id();
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](auto, auto, StatusCallback cb) {
        EXPECT_EQ(std::this_thread::get_id(), caller);
        cb(Status::OK());
      });
  EXPECT_CALL(*meta_, WriteSlice)
      .WillOnce([&](auto, auto, auto, auto, const auto& slices) {
        EXPECT_EQ(std::this_thread::get_id(), caller);
        EXPECT_EQ(slices.size(), 1);
        return Status::OK();
      });
  auto* writer = new FileWriter(mock_hub_, kIno);
  writer->AcquireRef();
  uint64_t written = 0;
  ASSERT_TRUE(writer->Write(ctx_, "x", 1, 0, &written).ok());
  EXPECT_TRUE(writer->Flush().ok());
  EXPECT_TRUE(writer->TryFastCleanCheck());
  writer->ReleaseRef();
}

TEST_F(RtcDataPathTest, CommitYieldsOneBatchToSameShard) {
  CompletionLane lane(1);
  lane.Start();
  ON_CALL(*mock_hub_, GetCompletionLane()).WillByDefault(Return(&lane));
  ChunkWriter writer(mock_hub_, kIno, 0);
  std::vector<std::string> events;  // accessed only on the single shard
  EXPECT_CALL(*meta_, WriteSlice)
      .WillOnce([&](auto, auto, auto, auto, const auto&) {
        events.emplace_back("commit 1");
        EXPECT_TRUE(
            lane.Post(kIno, [&] { events.emplace_back("other work"); }));
        EXPECT_TRUE(writer.Write(ctx_, "b", 1, 1).ok());
        writer.FlushAsync(
            [&](Status s) {
              EXPECT_TRUE(s.ok());
              events.emplace_back("callback 2");
            },
            ExecHint::kInlineSubmit);
        return Status::OK();
      })
      .WillOnce([&](auto, auto, auto, auto, const auto&) {
        events.emplace_back("commit 2");
        return Status::OK();
      });
  std::promise<void> first;
  ASSERT_TRUE(lane.Post(kIno, [&] {
    EXPECT_TRUE(writer.Write(ctx_, "a", 1, 0).ok());
    writer.FlushAsync(
        [&](Status s) {
          EXPECT_TRUE(s.ok());
          events.emplace_back("callback 1");
          first.set_value();
        },
        ExecHint::kInlineSubmit);
  }));
  EXPECT_EQ(first.get_future().wait_for(5s), std::future_status::ready);
  lane.Stop();
  EXPECT_THAT(events,
              testing::ElementsAre("commit 1", "callback 1", "other work",
                                   "commit 2", "callback 2"));
}

TEST_F(RtcDataPathTest, BlockingCommitDrainsAfterCompletionLaneStops) {
  BlockingLane blocking(1);
  CompletionLane completion(1);
  blocking.Start();
  completion.Start();
  meta_->blocking = true;
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&blocking));
  EXPECT_CALL(*mock_hub_, GetCompletionLane()).Times(0);
  ChunkWriter writer(mock_hub_, kIno, 0);
  std::promise<void> committing, resume, done;
  bool first_done = false;
  EXPECT_CALL(*meta_, WriteSlice)
      .WillOnce([&](auto, auto, auto, auto, const auto&) {
        EXPECT_TRUE(blocking.IsOnBlockingLane());
        committing.set_value();
        resume.get_future().wait();
        return Status::OK();
      })
      .WillOnce([&](auto, auto, auto, auto, const auto&) {
        EXPECT_TRUE(blocking.IsOnBlockingLane());
        EXPECT_TRUE(first_done);
        return Status::OK();
      });
  ASSERT_TRUE(completion.Post(kIno, [&] {
    EXPECT_TRUE(writer.Write(ctx_, "a", 1, 0).ok());
    writer.FlushAsync(
        [&](Status s) {
          EXPECT_TRUE(s.ok());
          EXPECT_TRUE(blocking.IsOnBlockingLane());
          first_done = true;
        },
        ExecHint::kInlineSubmit);
  }));
  committing.get_future().wait();
  completion.Stop();
  EXPECT_TRUE(writer.Write(ctx_, "b", 1, 1).ok());
  writer.FlushAsync(
      [&](Status s) {
        EXPECT_TRUE(s.ok());
        EXPECT_TRUE(blocking.IsOnBlockingLane());
        done.set_value();
      },
      ExecHint::kInlineSubmit);
  resume.set_value();
  EXPECT_EQ(done.get_future().wait_for(5s), std::future_status::ready);
  blocking.Stop();
}

TEST_F(RtcDataPathTest, LaterNoSpaceStillSubmitsRegisteredBlockOffLock) {
  write_buf_mgr_.reset();
  write_buf_mgr_ = std::make_unique<WriteMemPool>(kBlock, kBlock);
  ON_CALL(*mock_hub_, GetWriteMemPool())
      .WillByDefault(Return(write_buf_mgr_.get()));
  ChunkWriter writer(mock_hub_, kIno, 0);
  std::string data(kBlock, 'a');
  std::promise<void> first_put, resume;
  StatusCallback pending;
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](auto, auto, StatusCallback cb) {
        first_put.set_value();
        resume.get_future().wait();
        cb(Status::OK());
      })
      .WillOnce(
          [&](auto, auto, StatusCallback cb) { pending = std::move(cb); });
  auto write = [&](int offset) {
    return writer.Write(ctx_, data.data(), kBlock, offset);
  };
  auto first = std::async(std::launch::async, write, 0);
  first_put.get_future().wait();
  auto second = std::async(std::launch::async, write, kBlock);
  auto third = std::async(std::launch::async, write, 2 * kBlock);
  EXPECT_TRUE(WaitForWriters(writer, 3));

  // Flush takes slice_mutex_ while the leader is still inside PutAsync.
  // Its first block was registered before releasing that mutex.
  std::promise<Status> flushed;
  auto result = flushed.get_future();
  auto concurrent = std::async(std::launch::async, [&] {
    writer.FlushAsync([&](Status s) { flushed.set_value(s); },
                      ExecHint::kInlineSubmit);
  });
  EXPECT_EQ(concurrent.wait_for(2s), std::future_status::ready);
  EXPECT_EQ(result.wait_for(0s), std::future_status::timeout);
  resume.set_value();
  concurrent.get();
  EXPECT_TRUE(first.get().ok());
  EXPECT_TRUE(second.get().ok());
  EXPECT_TRUE(third.get().IsNoSpace());
  EXPECT_TRUE(result.get().ok());
  ASSERT_TRUE(pending);
  bool done = false;
  writer.FlushAsync(
      [&](Status s) {
        EXPECT_TRUE(s.ok());
        done = true;
      },
      ExecHint::kInlineSubmit);
  EXPECT_FALSE(done);
  pending(Status::OK());
  EXPECT_TRUE(done);
  EXPECT_EQ(write_buf_mgr_->GetUsedBytes(), 0);
}

TEST_F(RtcDataPathTest, ConcurrentSingleInodeReadsUseAllCompletionShards) {
  constexpr int kShards = 4;
  constexpr int kReads = 2 + kShards;
  CompletionLane lane(kShards);
  lane.Start();
  ON_CALL(*mock_hub_, GetCompletionLane()).WillByDefault(Return(&lane));
  PollerStore store;
  ON_CALL(*mock_hub_, GetBlockStore()).WillByDefault(Return(&store));
  // Hold the block callbacks until all reads on this inode are outstanding.
  std::vector<StatusCallback> blocks;
  EXPECT_CALL(store, RangeAsync)
      .Times(kReads)
      .WillRepeatedly([&](auto, auto, StatusCallback cb) {
        blocks.push_back(std::move(cb));
      });
  std::vector<std::unique_ptr<ChunkReqReader>> readers;
  std::promise<void> release;
  auto gate = release.get_future();
  std::array<uint8_t, kReads> data{};
  std::array<std::thread::id, kReads> threads;
  for (int i = 0; i < kReads; ++i) {
    readers.push_back(std::make_unique<ChunkReqReader>(
        mock_hub_, ChunkReq(kIno, 0, 0, {0, 1})));
    readers.back()->ReadAsync(ctx_, {test::MakeSlice(1, 0, 1)},
                              {&data[i], 0, 1}, [&, i](Status s) {
                                EXPECT_TRUE(s.ok());
                                EXPECT_TRUE(lane.IsOnCompletionLane());
                                threads[i] = std::this_thread::get_id();
                                if (i == 1) gate.wait();
                              });
  }
  ASSERT_EQ(kReads, blocks.size());
  blocks[0](Status::OK());
  while (lane.PendingTasks() != 0) std::this_thread::yield();

  // The next idle read should reuse the first worker. Keep it busy while one
  // full cycle of request IDs is posted, independent of scheduler timing.
  for (int i = 1; i < kReads; ++i) blocks[i](Status::OK());
  release.set_value();
  lane.Stop();
  EXPECT_EQ(threads[0], threads[1]);
  std::set<std::thread::id> distinct(threads.begin() + 2, threads.end());
  EXPECT_EQ(kShards, distinct.size());
}

TEST_F(RtcDataPathTest, PollerReadsMergeShortReadBeforeLastSuccess) {
  FLAGS_vfs_inline_completion = false;
  CompletionLane lane(1);
  lane.Start();
  ON_CALL(*mock_hub_, GetCompletionLane()).WillByDefault(Return(&lane));
  PollerStore store;
  ON_CALL(*mock_hub_, GetBlockStore()).WillByDefault(Return(&store));
  constexpr int len = 3 * kBlock;
  ChunkReqReader reader(mock_hub_, ChunkReq(kIno, 0, 0, {0, len}));
  std::vector<uint8_t> data(len);
  std::vector<Slice> slices{test::MakeSlice(1, 0, len)};
  for (bool inline_last : {true, false}) {
    std::promise<Status> done;
    auto result = done.get_future();
    StatusCallback last;
    EXPECT_CALL(store, RangeAsync)
        .WillOnce([](auto, auto, StatusCallback cb) {
          cb(Status::NotFound("missing"));
        })
        .WillOnce([](auto, auto, StatusCallback cb) {
          cb(Status::IoError("short read"));
        })
        .WillOnce([&](auto, auto, StatusCallback cb) {
          if (!inline_last) {
            last = std::move(cb);
            return;
          }
          cb(Status::OK());
          // Drain everything posted so far. Even a fast consumer must not
          // deliver the result before the submit loop drops its sentinel.
          std::promise<void> drained;
          EXPECT_TRUE(lane.Post(kIno, [&] { drained.set_value(); }));
          drained.get_future().wait();
          EXPECT_EQ(result.wait_for(0s), std::future_status::timeout);
        });
    reader.ReadAsync(ctx_, slices, {data.data(), 0, data.size()},
                     [&](Status s) {
                       EXPECT_TRUE(lane.IsOnCompletionLane());
                       done.set_value(s);
                     });
    if (!inline_last) {
      ASSERT_TRUE(last);
      EXPECT_EQ(result.wait_for(0s), std::future_status::timeout);
      last(Status::OK());
    }
    auto s = result.get();
    EXPECT_TRUE(s.IsIoError());
    EXPECT_THAT(s.ToString(), testing::HasSubstr("short read"));
  }
  lane.Stop();
}

TEST_F(RtcDataPathTest, PollerUploadHandsOffEvenWhenInlineCompletionDisabled) {
  FLAGS_vfs_inline_completion = false;
  CompletionLane lane(1);
  lane.Start();
  ON_CALL(*mock_hub_, GetCompletionLane()).WillByDefault(Return(&lane));
  PollerStore store;
  ON_CALL(*mock_hub_, GetBlockStore()).WillByDefault(Return(&store));
  StatusCallback finish;
  EXPECT_CALL(store, PutAsync).WillOnce([&](auto, auto, StatusCallback cb) {
    finish = std::move(cb);
  });
  SliceDataContext context(1, kIno, 0, 1 << 20, kBlock, kBlock);
  auto writer = std::make_shared<SliceWriter>(context, mock_hub_, 0);
  writer->StartPrepareSliceId();
  ASSERT_TRUE(writer->Write(ctx_, "x", 1, 0).ok());
  EXPECT_CALL(*mock_hub_, GetCBExecutor()).Times(0);
  std::promise<void> done;
  writer->FlushAsync(
      [&](Status s) {
        EXPECT_TRUE(lane.IsOnCompletionLane());
        EXPECT_TRUE(s.ok());
        done.set_value();
      },
      ExecHint::kInlineSubmit);
  ASSERT_TRUE(finish);
  finish(Status::OK());
  done.get_future().wait();
  lane.Stop();
}

TEST_F(RtcDataPathTest, SliceMetadataMissUsesBlockingLaneAndReportsRejection) {
  BlockingLane lane(1);
  lane.Start();
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane));
  EXPECT_CALL(*meta_, ReadSlice)
      .WillOnce([&](auto, auto, auto, auto, auto*, uint64_t&) {
        EXPECT_TRUE(lane.IsOnBlockingLane());
        return Status::NotFound("no chunk");
      });
  ChunkReader reader(mock_hub_, 1, ChunkReq(kIno, 0, 0, {0, 1}));
  uint8_t byte{};
  std::promise<Status> first;
  reader.ReadAsync(ctx_, {&byte, 0, 1}, [&](Status s) { first.set_value(s); });
  EXPECT_TRUE(first.get_future().get().IsNotFound());
  lane.DrainIoProducers();
  std::promise<Status> rejected;
  reader.ReadAsync(ctx_, {&byte, 0, 1},
                   [&](Status s) { rejected.set_value(s); });
  EXPECT_TRUE(rejected.get_future().get().IsAbort());
  lane.Stop();
}

TEST_F(RtcDataPathTest, InlineFlushAllocatesMissingSliceIdOnBlockingLane) {
  BlockingLane lane(1);
  lane.Start();
  meta_->ids_cached = false;
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane));
  EXPECT_CALL(*meta_, NewSliceId).WillOnce([&](auto, auto, uint64_t* id) {
    EXPECT_TRUE(lane.IsOnBlockingLane());
    *id = 123;
    return Status::OK();
  });
  SliceDataContext context(1, kIno, 0, 1 << 20, kBlock, kBlock);
  auto writer = std::make_shared<SliceWriter>(context, mock_hub_, 0);
  ASSERT_TRUE(writer->Write(ctx_, "x", 1, 0).ok());
  std::promise<Status> flushed;
  writer->FlushAsync([&](Status s) { flushed.set_value(s); },
                     ExecHint::kInlineSubmit);
  EXPECT_TRUE(flushed.get_future().get().ok());
  EXPECT_EQ(writer->SliceId(), 123);
  lane.Stop();
}

TEST_F(RtcDataPathTest, ForegroundPrecedesTailAndRefreshAlwaysUsesExecutor) {
  constexpr int len = 2 * kBlock;
  EXPECT_CALL(*meta_, GetAttr).WillOnce([](auto, auto, Attr* attr) {
    attr->length = len;
    return Status::OK();
  });
  EXPECT_CALL(*meta_, TryReadSliceLocal)
      .WillRepeatedly(
          [](auto, auto, auto, auto, auto* slices, auto* version, Status* s) {
            *slices = {test::MakeSlice(1, 0, len)};
            *version = 1;
            *s = Status::OK();
            return true;
          });
  EXPECT_CALL(*meta_, ReadSlice).Times(0);
  auto caller = std::this_thread::get_id();
  auto* reader = new FileReader(mock_hub_, 1, kIno);
  reader->AcquireRef();
  SCOPED_CLEANUP({
    reader->Close();
    reader->ReleaseRef();
  });
  StatusCallback foreground;
  std::promise<void> tail;
  EXPECT_CALL(*mock_hub_, GetReadExecutor()).Times(2);
  EXPECT_CALL(*mock_block_store_, RangeAsync)
      .WillOnce([&](auto, auto req, StatusCallback cb) {
        EXPECT_EQ(req.handle.StoreKey(), BlockKey(1, 0, kBlock).StoreKey());
        EXPECT_EQ(std::this_thread::get_id(), caller);
        foreground = std::move(cb);
      })
      .WillOnce([&](auto, auto req, StatusCallback cb) {
        EXPECT_EQ(req.handle.StoreKey(), BlockKey(1, 1, kBlock).StoreKey());
        EXPECT_NE(std::this_thread::get_id(), caller);
        cb(Status::OK());
        tail.set_value();
      })
      .WillOnce([&](auto, auto req, StatusCallback cb) {
        EXPECT_EQ(req.handle.StoreKey(), BlockKey(1, 0, kBlock).StoreKey());
        EXPECT_NE(std::this_thread::get_id(), caller);
        cb(Status::OK());
      });
  std::promise<Status> done;
  DataBuffer out;
  reader->ReadAsync(ctx_, &out, kBlock, 0, nullptr, [&](Status s, uint64_t n) {
    EXPECT_EQ(n, kBlock);
    done.set_value(s);
  });
  ASSERT_TRUE(foreground);
  tail.get_future().wait();
  reader->Invalidate(0, kBlock);
  foreground(Status::OK());
  EXPECT_TRUE(done.get_future().get().ok());
  read_executor_->Stop();
}

TEST_F(RtcDataPathTest, StopWakesWhenWriterAndFlushDrain) {
  ChunkWriter writer(mock_hub_, kIno, 0);
  std::string data(kBlock, 'x');
  std::promise<void> submitting, resume, stopping;
  StatusCallback finish;
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](auto, auto, StatusCallback cb) {
        finish = std::move(cb);
        submitting.set_value();
        resume.get_future().wait();
      });
  auto write = std::async(std::launch::async, [&] {
    return writer.Write(ctx_, data.data(), kBlock, 0);
  });
  submitting.get_future().wait();
  std::promise<Status> flushed;
  writer.FlushAsync([&](Status s) { flushed.set_value(s); },
                    ExecHint::kInlineSubmit);
  auto stop = std::async(std::launch::async, [&] {
    stopping.set_value();
    return writer.Stop();
  });
  stopping.get_future().wait();
  EXPECT_EQ(stop.wait_for(5ms), std::future_status::timeout);
  resume.set_value();
  EXPECT_TRUE(write.get().ok());
  EXPECT_EQ(stop.wait_for(5ms), std::future_status::timeout);
  auto start = std::chrono::steady_clock::now();
  finish(Status::OK());
  EXPECT_EQ(stop.wait_for(50ms), std::future_status::ready);
  EXPECT_TRUE(stop.get().ok());
  EXPECT_LT(std::chrono::steady_clock::now() - start, 50ms);
  EXPECT_TRUE(flushed.get_future().get().ok());
}
}  // namespace dingofs::client::vfs
