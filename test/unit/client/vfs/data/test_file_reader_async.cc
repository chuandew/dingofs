/*
 * Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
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

#include <bvar/variable.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <future>
#include <thread>

#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/cleanup_executor.h"
#include "client/vfs/common/completion_lane.h"
#include "client/vfs/data/reader/chunk_reader.h"
#include "client/vfs/data/reader/file_reader.h"
#include "client/vfs/data/writer/file_writer.h"
#include "test/unit/client/vfs/test_base.h"

namespace dingofs::client::vfs {
using testing::_;
using testing::Return;

class FileReaderAsyncTest : public test::VFSTestBase {
 protected:
  void SetUp() override {
    ON_CALL(*mock_hub_, GetTraceManager()).WillByDefault(Return(&trace_));
    EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
        .WillRepeatedly([](auto, auto, Attr* attr) {
          attr->length = 4096;
          return Status::OK();
        });
    ON_CALL(*mock_hub_, GetFsInfo())
        .WillByDefault(Return(test::MakeTestFsInfo(4 << 20, 4096)));
    reader_ = new FileReader(mock_hub_, 1, 42);
    reader_->AcquireRef();
  }
  void DropReader() {
    reader_->Close();
    reader_->ReleaseRef();
    reader_ = nullptr;
  }

  void TearDown() override {
    if (reader_) DropReader();
    read_executor_->Stop();
    read_cleanup_executor_->Stop();
  }

  // ReadAsync prepares the foreground request before asking for the executor.
  // Interpose there to drive the precise unlock-before-submit interleaving.
  void BeforeSubmit(std::function<void()> hook) {
    EXPECT_CALL(*mock_hub_, GetReadExecutor()).WillOnce([&, hook] {
      {
        std::lock_guard<std::mutex> lock(reader_->mutex_);
        EXPECT_EQ(reader_->requests_.begin()->second->state, kStarting);
      }
      hook();
      return read_executor_.get();
    });
  }

  std::future<Status> Read(DataBuffer& out,
                           std::atomic<bool>* cancelled = nullptr,
                           RegisterReadInterrupt register_hint = {}) {
    auto result = std::make_shared<std::promise<Status>>();
    auto future = result->get_future();
    reader_->ReadAsync(
        ctx_, &out, 4096, 0, cancelled,
        [result](Status s, uint64_t bytes) {
          EXPECT_EQ(bytes, s.ok() ? 4096 : 0);
          result->set_value(s);
        },
        std::move(register_hint));
    return future;
  }

  ReadRequestSptr CompleteInvalidatedRead(bool foreground) {
    ReadRequestSptr req;
    {
      std::lock_guard<std::mutex> lock(reader_->mutex_);
      req = reader_->NewReadRequest(0, 4096);
      req->state = kBusy;
      if (foreground) req->IncReader();
    }
    reader_->Invalidate(0, 4096);
    EXPECT_EQ(req->state, kRefresh);
    reader_->OnReadRequestComplete(ctx_, req, Status::OK());
    return req;
  }

  ReadRequestSptr PinReady() {
    std::lock_guard<std::mutex> lock(reader_->mutex_);
    auto req = reader_->requests_.begin()->second;
    req->IncReader();
    return req;
  }
  void Unpin(const ReadRequestSptr& req) {
    reader_->ReleasePartialRequests({{req, 0, 4096}});
  }

  void ExpectFailedReadahead() {
    std::vector<ReadRequestSptr> submit;
    std::lock_guard<std::mutex> lock(reader_->mutex_);
    reader_->MakeReadahead(ctx_, {0, 8192}, submit);
    EXPECT_TRUE(submit.empty());
    EXPECT_TRUE(reader_->requests_.empty());
  }

  void ExpectNoPendingRead() {
    std::lock_guard<std::mutex> lock(reader_->mutex_);
    EXPECT_TRUE(reader_->active_versions_.empty());
    EXPECT_TRUE(reader_->requests_.empty());
  }

  bool ReadyAt(int64_t offset) {
    std::lock_guard<std::mutex> lock(reader_->mutex_);
    EXPECT_LE(reader_->requests_.size(), FileReader::kMaxReadRequests);
    for (const auto& [id, req] : reader_->requests_) {
      if (req->req.frange.offset != offset) continue;
      std::lock_guard<std::mutex> req_lock(req->mutex);
      return req->state == kReady;
    }
    return false;
  }

  TraceManager trace_;
  FileReader* reader_{};
};

TEST_F(FileReaderAsyncTest, InvalidatedReadaheadOnlySchedulesCleanup) {
  read_executor_->Stop();
  EXPECT_CALL(*mock_hub_, GetReadExecutor()).Times(0);
  EXPECT_CALL(*mock_hub_, GetReadCleanupExecutor()).Times(1);
  auto req = CompleteInvalidatedRead(false);
  read_cleanup_executor_->Stop();
  EXPECT_EQ(req->state, kInvalid);
  EXPECT_TRUE(req->status.IsAbort());
}

TEST_F(FileReaderAsyncTest, InvalidatedForegroundReadRefreshes) {
  EXPECT_CALL(*mock_hub_, GetReadExecutor()).Times(1);
  auto req = CompleteInvalidatedRead(true);
  read_executor_->Stop();
  EXPECT_EQ(req->state, kReady);
  EXPECT_TRUE(req->status.ok());
  Unpin(req);
}

TEST_F(FileReaderAsyncTest, InvalidateDuringKStartingDoesNotCrashOrOrphan) {
  BeforeSubmit([&] { reader_->Invalidate(0, 4096); });
  DataBuffer out;
  EXPECT_TRUE(Read(out).get().ok());
}

TEST_F(FileReaderAsyncTest, CloseDuringKStartingDoesNotCrashCheck) {
  BeforeSubmit([&] { reader_->Close(); });
  DataBuffer out;
  EXPECT_TRUE(Read(out).get().IsAbort());
}

TEST_F(FileReaderAsyncTest,
       InvalidateDetachesKReadySlotWithoutOverwritingActiveReader) {
  DataBuffer original, fresh;
  ASSERT_TRUE(Read(original).get().ok());
  auto pinned = PinReady();
  reader_->Invalidate(0, 4096);
  EXPECT_EQ(pinned->state, kReady);
  EXPECT_TRUE(pinned->detached);
  EXPECT_TRUE(Read(fresh).get().ok());
  EXPECT_NE(original.GatherIOVecs()[0].iov_base,
            fresh.GatherIOVecs()[0].iov_base);
  Unpin(pinned);
}

TEST_F(FileReaderAsyncTest,
       ReadAsyncBackpressureWakesOnPoolReleaseAndInterruptCancel) {
  CompletionLane lane(1);
  lane.Start();
  ON_CALL(*mock_hub_, GetCompletionLane()).WillByDefault(Return(&lane));
  auto slot = read_mem_pool_->Allocate(read_mem_pool_->TotalSize());
  ASSERT_TRUE(slot);
  DataBuffer interrupted, resumed;
  std::atomic<bool> cancelled{false};
  PostReadInterrupt hint;
  auto abort =
      Read(interrupted, &cancelled, [&](auto post) { hint = std::move(post); });
  ASSERT_EQ(read_mem_pool_->AsyncWaiterCount(), 1);
  ASSERT_TRUE(hint);
  cancelled.store(true);
  hint({});
  EXPECT_TRUE(abort.get().IsAbort());
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 0);
  auto success = Read(resumed);
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 1);
  slot = {};
  EXPECT_TRUE(success.get().ok());
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 0);
  lane.Stop();
}

TEST_F(FileReaderAsyncTest, ReparkCountsOnceAndDirectDrainAborts) {
  gflags::FlagSaver flags;
  FLAGS_vfs_read_waiter_v2 = true;
  FLAGS_vfs_read_mempool_wait_timeout_ms = 60000;
  auto count = [] {
    return std::stoull(
        bvar::Variable::describe_exposed("vfs_read_backpressure_num"));
  };
  const auto before = count();
  const size_t total = read_mem_pool_->TotalSize();
  auto slot = read_mem_pool_->Allocate(total);
  ASSERT_TRUE(slot);
  ReadBuf competing;
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .WillOnce([](auto, auto, Attr* attr) {
        attr->length = 4096;
        return Status::OK();
      })
      .WillOnce([&](auto, auto, Attr* attr) {
        // Another read takes the returned capacity before Prepare runs.
        competing = read_mem_pool_->Allocate(total);
        attr->length = 4096;
        return Status::OK();
      });
  DataBuffer out;
  auto result = Read(out);
  ASSERT_EQ(read_mem_pool_->AsyncWaiterCount(), 1u);
  slot.Reset();
  EXPECT_TRUE(competing);
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 1u);
  EXPECT_EQ(count(), before + 1);
  read_mem_pool_->DrainAsyncWaiters();
  ASSERT_EQ(result.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  EXPECT_TRUE(result.get().IsAbort());
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 0u);
}

TEST_F(FileReaderAsyncTest, ParkedEofRelaysCapacityWithoutAnotherFree) {
  gflags::FlagSaver flags;
  FLAGS_vfs_read_waiter_v2 = true;
  FLAGS_vfs_read_mempool_backpressure_watermark = 0.5;
  FLAGS_vfs_read_mempool_wait_timeout_ms = 60000;
  auto base = read_mem_pool_->Allocate(read_mem_pool_->TotalSize() / 2);
  auto page = read_mem_pool_->Allocate(4096);
  ASSERT_TRUE(base && page);
  uint64_t length = 4096;
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .Times(2)
      .WillRepeatedly([&](auto, auto, Attr* attr) {
        attr->length = length;
        if (length == 0) {
          // The second ticket must still be parked until the EOF relay.
          EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 1u);
        }
        return Status::OK();
      });
  DataBuffer out;
  bool eof = false;
  reader_->ReadAsync(ctx_, &out, 4096, 0, nullptr,
                     [&](Status s, uint64_t bytes) {
                       EXPECT_TRUE(s.ok());
                       EXPECT_EQ(bytes, 0u);
                       eof = true;
                     });
  ASSERT_EQ(read_mem_pool_->AsyncWaiterCount(), 1u);
  bool relayed = false;
  auto next = std::make_shared<WaiterTicket>();
  next->requested_bytes = 4096;
  next->wake_cb = [&](Status s) { relayed = s.ok(); };
  ASSERT_EQ(read_mem_pool_->TryEnqueueWaiter(0.5, next, 2),
            WaitResult::kEnqueued);
  length = 0;
  page.Reset();
  EXPECT_TRUE(eof);
  EXPECT_TRUE(relayed);
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 0u);
  read_mem_pool_->DrainAsyncWaiters();
}

TEST_F(FileReaderAsyncTest, ParkedReadRefreshesLengthAfterTruncate) {
  gflags::FlagSaver flags;
  FLAGS_vfs_read_waiter_v2 = true;
  FLAGS_vfs_read_mempool_wait_timeout_ms = 10000;
  BlockingLane blocking(1);
  blocking.Start();
  uint64_t length = 4096;
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .Times(2)
      .WillRepeatedly([&](auto, auto, Attr* attr) {
        if (length == 0) EXPECT_TRUE(blocking.IsOnBlockingLane());
        attr->length = length;
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, ReadSlice).Times(0);
  auto slot = read_mem_pool_->Allocate(read_mem_pool_->TotalSize());
  ASSERT_TRUE(slot);
  DataBuffer out;
  std::promise<uint64_t> done;
  reader_->ReadAsync(ctx_, &out, length, 0, nullptr,
                     [&](Status s, uint64_t bytes) {
                       EXPECT_TRUE(s.ok());
                       done.set_value(bytes);
                     });
  ASSERT_EQ(read_mem_pool_->AsyncWaiterCount(), 1u);
  length = 0;
  reader_->Invalidate(0, 4096);
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&blocking));
  slot.Reset();
  EXPECT_EQ(done.get_future().get(), 0u);
  EXPECT_EQ(out.RawIOBuffer()->Size(), 0u);
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 0u);
  blocking.Stop();
}

TEST_F(FileReaderAsyncTest, ParkedReadPinsReaderAcrossClose) {
  auto slot = read_mem_pool_->Allocate(read_mem_pool_->TotalSize());
  ASSERT_TRUE(slot);
  DataBuffer out;
  auto result = Read(out);
  ASSERT_EQ(read_mem_pool_->AsyncWaiterCount(), 1u);
  DropReader();
  slot = {};
  EXPECT_TRUE(result.get().IsAbort());
}

TEST_F(FileReaderAsyncTest, TailReadaheadSkipsMiddleForegroundSlot) {
  gflags::FlagSaver restore_flags;
  FLAGS_vfs_inline_submit = true;
  ON_CALL(*mock_meta_system_, ReadSlice)
      .WillByDefault([](ContextSPtr, Ino, uint64_t, uint64_t,
                        std::vector<Slice>* slices, uint64_t& version) {
        *slices = {{.id = 1, .size = 4096, .off = 0, .len = 4096, .pos = 0}};
        version = 1;
        return Status::OK();
      });
  for (const auto& range :
       {FileRange{0, 1024}, FileRange{1024, 1024}, FileRange{2048, 2048}}) {
    EXPECT_CALL(*mock_block_store_,
                RangeAsync(_,
                           testing::AllOf(
                               testing::Field(&RangeReq::offset, range.offset),
                               testing::Field(&RangeReq::length, range.len)),
                           _))
        .Times(1);
  }
  DataBuffer middle, all;
  uint64_t bytes = 0;
  ASSERT_TRUE(reader_->Read(ctx_, &middle, 1024, 1024, &bytes).ok());
  EXPECT_EQ(bytes, 1024u);
  ASSERT_TRUE(Read(all).get().ok());
}

TEST_F(FileReaderAsyncTest, FullMetadataQueueFallsBackButStoppingAborts) {
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = true;
  BlockingLane lane(1, 1);
  lane.Start();
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane));

  // Pin the worker and fill its only pending slot before either local miss.
  std::promise<void> entered, resume;
  auto gate = resume.get_future();
  ASSERT_TRUE(lane.PostIoProducer([&] {
    entered.set_value();
    gate.wait();
  }));
  entered.get_future().wait();
  EXPECT_TRUE(lane.PostIoProducer([] {}));

  const auto caller = std::this_thread::get_id();
  EXPECT_CALL(*mock_hub_, GetReadExecutor()).Times(testing::AtLeast(2));
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .WillOnce([&](auto, auto, Attr* attr) {
        EXPECT_NE(std::this_thread::get_id(), caller);
        EXPECT_FALSE(lane.IsOnBlockingLane());
        attr->length = 4096;
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, ReadSlice(_, 43, _, _, _, _))
      .WillOnce([&](auto, auto, auto, auto, auto*, uint64_t& version) {
        EXPECT_NE(std::this_thread::get_id(), caller);
        EXPECT_FALSE(lane.IsOnBlockingLane());
        version = 0;
        return Status::OK();
      });

  uint8_t byte = 1;
  auto read_chunk = [&] {
    ChunkReader chunk(mock_hub_, 1, ChunkReq(43, 0, 0, {0, 1}));
    auto result = std::make_shared<std::promise<Status>>();
    chunk.ReadAsync(
        ctx_, {&byte, 0, 1}, [result](Status s) { result->set_value(s); },
        ExecHint::kInlineSubmit);
    return result->get_future();
  };
  DataBuffer out;
  auto file = Read(out);
  auto chunk = read_chunk();
  EXPECT_EQ(file.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_EQ(chunk.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_TRUE(file.get().ok());
  EXPECT_TRUE(chunk.get().ok());
  EXPECT_EQ(byte, 0);

  // Keep the queue full while its fallback executor has stopped.
  read_executor_->Stop();
  EXPECT_FALSE(read_executor_->TryExecute([] { ADD_FAILURE(); }));
  DataBuffer rejected;
  int calls = 0;
  reader_->ReadAsync(ctx_, &rejected, 4096, 0, nullptr,
                     [&](Status status, uint64_t bytes) {
                       EXPECT_TRUE(status.IsAbort());
                       EXPECT_EQ(bytes, 0u);
                       ++calls;
                     });
  auto rejected_chunk = read_chunk();
  resume.set_value();
  lane.DrainIoProducers();
  EXPECT_EQ(calls, 1);
  ASSERT_EQ(rejected_chunk.wait_for(std::chrono::seconds(0)),
            std::future_status::ready);
  EXPECT_TRUE(rejected_chunk.get().IsAbort());
  EXPECT_CALL(*mock_hub_, GetReadExecutor()).Times(0);
  DataBuffer stopped;
  EXPECT_TRUE(Read(stopped).get().IsAbort());
  EXPECT_TRUE(read_chunk().get().IsAbort());
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(nullptr));
}

TEST_F(FileReaderAsyncTest, PendingInterruptPreventsMetadataEnqueue) {
  BlockingLane lane(1);
  lane.Start();
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane));
  EXPECT_CALL(*mock_meta_system_, GetAttr).Times(0);
  DataBuffer out;
  std::atomic<bool> cancelled{false};
  auto result = Read(out, &cancelled, [&](PostReadInterrupt post) {
    EXPECT_FALSE(post);
    cancelled = true;
  });
  EXPECT_TRUE(cancelled.load());
  EXPECT_TRUE(result.get().IsAbort());
}

TEST_F(FileReaderAsyncTest, ArmsInterruptBeforeStorageSubmission) {
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = false;
  DataBuffer out;
  std::atomic<bool> cancelled{false};
  BeforeSubmit([&] { EXPECT_TRUE(cancelled.load()); });
  auto result = Read(out, &cancelled, [&](PostReadInterrupt post) {
    EXPECT_FALSE(post);
    cancelled = true;
  });
  EXPECT_TRUE(result.get().IsAbort());
}

TEST_F(FileReaderAsyncTest, ReadyHitBypassesBackpressure) {
  DataBuffer first, second;
  ASSERT_TRUE(Read(first).get().ok());
  gflags::FlagSaver restore_flags;
  FLAGS_vfs_read_mempool_backpressure_watermark = 0.0;
  EXPECT_CALL(*mock_hub_, GetReadCleanupExecutor()).Times(0);
  auto result = Read(second, nullptr, [](auto) {
    ADD_FAILURE() << "ready read armed an interrupt";
  });
  EXPECT_EQ(result.wait_for(std::chrono::seconds(0)),
            std::future_status::ready);
  EXPECT_TRUE(result.get().ok());
  EXPECT_EQ(first.GatherIOVecs()[0].iov_base,
            second.GatherIOVecs()[0].iov_base);
}

TEST_F(FileReaderAsyncTest, ReclaimsOwnIdleReadyBlockBeforeParking) {
  gflags::FlagSaver restore_flags;
  FLAGS_vfs_inline_submit = true;
  FLAGS_vfs_inline_completion = true;
  FLAGS_vfs_read_waiter_v2 = true;
  FLAGS_vfs_read_mempool_readahead_watermark = 0.0;
  FLAGS_vfs_read_mempool_backpressure_watermark = 0.0;
  FLAGS_vfs_read_mempool_max_waiters = 0;

  constexpr int64_t kBlock = 4096;
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .WillRepeatedly([](auto, auto, Attr* attr) {
        attr->length = 1 << 20;
        return Status::OK();
      });
  {
    DataBuffer first;
    ASSERT_TRUE(Read(first).get().ok());
  }
  ASSERT_EQ(read_mem_pool_->OutstandingBytes(), kBlock);
  ASSERT_GT(read_mem_pool_->UsageRatio(),
            FLAGS_vfs_read_mempool_backpressure_watermark);

  EXPECT_CALL(*mock_hub_, GetReadCleanupExecutor()).Times(0);
  DataBuffer next;
  uint64_t bytes = 0;
  ASSERT_TRUE(reader_->Read(ctx_, &next, kBlock, kBlock, &bytes).ok());
  EXPECT_EQ(bytes, kBlock);
  EXPECT_EQ(read_mem_pool_->OutstandingBytes(), kBlock);
}

TEST_F(FileReaderAsyncTest, SequentialReadyHitsSubmitReadaheadForNextBlock) {
  constexpr int64_t kBlock = 4096;
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .WillRepeatedly([](auto, auto, Attr* attr) {
        attr->length = 2 * kBlock;
        return Status::OK();
      });

  // Warm only block zero so the next submission can only come from a hit.
  DataBuffer first;
  {
    gflags::FlagSaver restore_flags;
    FLAGS_vfs_read_mempool_readahead_watermark = 0.0;
    ASSERT_TRUE(Read(first).get().ok());
  }
  auto* base = static_cast<char*>(first.GatherIOVecs().front().iov_base);
  EXPECT_CALL(*mock_hub_, GetReadExecutor())
      .WillOnce(Return(read_executor_.get()));
  for (int64_t offset = 0; offset < kBlock; offset += kBlock / 2) {
    DataBuffer hit;
    uint64_t bytes = 0;
    ASSERT_TRUE(reader_->Read(ctx_, &hit, kBlock / 2, offset, &bytes).ok());
    ASSERT_EQ(bytes, kBlock / 2);
    EXPECT_EQ(hit.GatherIOVecs().front().iov_base, base + offset);
  }
}

TEST_F(FileReaderAsyncTest, SequentialReadyHitsRetireOldRequests) {
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = true;
  FLAGS_vfs_inline_completion = true;
  FLAGS_vfs_read_mempool_readahead_watermark = 0.9;
  constexpr int64_t kBlock = 4096;
  // A growing file exposes one new block to readahead on every hit.
  int64_t length = 2 * kBlock;
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .WillRepeatedly([&](auto, auto, Attr* attr) {
        attr->length = length;
        return Status::OK();
      });
  ExecutorImpl serial("test_readahead", 1);
  ASSERT_TRUE(serial.Start());
  ON_CALL(*mock_hub_, GetReadExecutor()).WillByDefault(Return(&serial));
  for (int i = 0; i <= 128; ++i) {
    SCOPED_TRACE(i);
    DataBuffer out;
    uint64_t bytes = 0;
    ASSERT_TRUE(reader_->Read(ctx_, &out, kBlock, i * kBlock, &bytes).ok());
    ASSERT_EQ(bytes, kBlock);
    // The single worker completes the mock read before this marker.
    std::promise<void> drained;
    ASSERT_TRUE(serial.Execute([&] { drained.set_value(); }));
    drained.get_future().wait();
    ASSERT_TRUE(ReadyAt((i + 1) * kBlock));
    length += kBlock;
  }
}

TEST_F(FileReaderAsyncTest, FailedReadaheadDoesNotPoisonForegroundRead) {
  gflags::FlagSaver flags;
  FLAGS_vfs_read_mempool_readahead_watermark = 1.0;
  FLAGS_vfs_read_waiter_v2 = false;
  auto slot = read_mem_pool_->Allocate(read_mem_pool_->TotalSize());
  ASSERT_TRUE(slot);
  const auto failures = read_mem_pool_->AllocFailNum();
  ExpectFailedReadahead();
  ASSERT_EQ(read_mem_pool_->AllocFailNum(), failures + 1);
  DataBuffer out;
  EXPECT_TRUE(Read(out).get().IsOutOfMemory());
  ExpectNoPendingRead();
  slot.Reset();
  ASSERT_TRUE(Read(out).get().ok());
  EXPECT_TRUE(ReadyAt(0));
}

TEST_F(FileReaderAsyncTest, QueueFullDoesNotArmWaitTimer) {
  gflags::FlagSaver flags;
  FLAGS_vfs_read_waiter_v2 = true;
  FLAGS_vfs_read_mempool_max_waiters = 0;
  auto slot = read_mem_pool_->Allocate(read_mem_pool_->TotalSize());
  ASSERT_TRUE(slot);
  EXPECT_CALL(*mock_hub_, GetReadCleanupExecutor()).Times(0);
  DataBuffer out;
  EXPECT_TRUE(Read(out).get().IsOutOfMemory());
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 0u);
  EXPECT_EQ(read_mem_pool_->AllocFailNum(), 0);
}

TEST_F(FileReaderAsyncTest, RejectedTimerCancelsEnqueuedWaiter) {
  gflags::FlagSaver flags;
  FLAGS_vfs_read_waiter_v2 = true;
  auto slot = read_mem_pool_->Allocate(read_mem_pool_->TotalSize());
  ASSERT_TRUE(slot);
  read_cleanup_executor_->Stop();
  EXPECT_CALL(*mock_hub_, GetReadCleanupExecutor()).WillOnce([&] {
    EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 1u);
    return read_cleanup_executor_.get();
  });
  DataBuffer out;
  EXPECT_TRUE(Read(out).get().IsAbort());
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 0u);
}

TEST_F(FileReaderAsyncTest, TimerFiringDuringScheduleDoesNotStrandWaiter) {
  class EarlyTimer final : public Executor {
   public:
    int delay_ms = 0;
    bool Schedule(std::function<void()> expire, int delay) override {
      delay_ms = delay;
      expire();
      return true;
    }
    bool Execute(std::function<void()> task) override {
      task();
      return true;
    }
    bool Start() override { return true; }
    bool Stop() override { return true; }
    int ThreadNum() const override { return 0; }
    int TaskNum() const override { return 0; }
    std::string Name() const override { return "early timer"; }
  } timer;
  gflags::FlagSaver flags;
  FLAGS_vfs_read_mempool_wait_timeout_ms = 60000;
  auto slot = read_mem_pool_->Allocate(read_mem_pool_->TotalSize());
  ASSERT_TRUE(slot);
  EXPECT_CALL(*mock_hub_, GetReadCleanupExecutor())
      .WillOnce(Return(&timer))
      .WillRepeatedly(Return(read_cleanup_executor_.get()));
  DataBuffer out;
  CompletionLane lane(1);
  lane.Start();
  ON_CALL(*mock_hub_, GetCompletionLane()).WillByDefault(Return(&lane));
  auto result = Read(out, nullptr, [](auto post) {
    if (post) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  });
  // Registration time is part of the original deadline.
  EXPECT_GT(timer.delay_ms, 0);
  EXPECT_LE(timer.delay_ms, FLAGS_vfs_read_mempool_wait_timeout_ms - 19);
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 0u);
  ASSERT_EQ(result.wait_for(std::chrono::seconds(3)),
            std::future_status::ready);
  lane.Stop();
  EXPECT_TRUE(result.get().IsOutOfMemory());
}

TEST_F(FileReaderAsyncTest, WaitDeadlineAttemptsAllocationOnce) {
  gflags::FlagSaver restore_flags;
  FLAGS_vfs_read_mempool_wait_timeout_ms = 5;
  auto slot = read_mem_pool_->Allocate(read_mem_pool_->TotalSize());
  ASSERT_TRUE(slot);
  DataBuffer out;
  auto result = Read(out);
  ASSERT_EQ(result.wait_for(std::chrono::seconds(3)),
            std::future_status::ready);
  EXPECT_TRUE(result.get().IsOutOfMemory());
  EXPECT_EQ(read_mem_pool_->AsyncWaiterCount(), 0);
}

TEST_F(FileReaderAsyncTest, BusySingleBlockRetriesLengthAfterTruncateToZero) {
  std::atomic<uint64_t> length{4096};
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .Times(2)
      .WillRepeatedly([&](auto, auto, Attr* attr) {
        attr->length = length.load();
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, ReadSlice)
      .WillOnce([&](auto&&...) {
        length = 0;
        reader_->Invalidate(0, std::numeric_limits<int64_t>::max());
        return Status::OK();
      })
      .WillOnce(Return(Status::OK()));
  DataBuffer out;
  std::promise<uint64_t> result;
  reader_->ReadAsync(ctx_, &out, 4096, 0, nullptr,
                     [&](Status s, uint64_t bytes) {
                       EXPECT_TRUE(s.ok());
                       result.set_value(bytes);
                     });
  EXPECT_EQ(result.get_future().get(), 0u);
  EXPECT_EQ(out.RawIOBuffer()->Size(), 0u);
}

TEST_F(FileReaderAsyncTest, InvalidationDuringLookupRetriesLengthIncludingEof) {
  for (uint64_t stale : {8192u, 0u}) {
    SCOPED_TRACE(stale);
    EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
        .WillOnce([&](auto, auto, Attr* attr) {
          attr->length = stale;
          reader_->Invalidate(0, std::numeric_limits<int64_t>::max());
          return Status::OK();
        })
        .WillOnce([](auto, auto, Attr* attr) {
          attr->length = 4096;
          return Status::OK();
        });
    DataBuffer out;
    std::promise<uint64_t> result;
    reader_->ReadAsync(ctx_, &out, 8192, 0, nullptr,
                       [&](Status s, uint64_t bytes) {
                         EXPECT_TRUE(s.ok());
                         result.set_value(bytes);
                       });
    EXPECT_EQ(result.get_future().get(), 4096u);
    EXPECT_EQ(out.RawIOBuffer()->Size(), 4096u);
  }
}

TEST_F(FileReaderAsyncTest, BusyRefreshExhaustionWakesAllWaiters) {
  std::promise<void> entered, resume;
  auto release = resume.get_future();
  constexpr int kExpectedCalls = FileReader::kMaxRefreshCount + 1;
  std::atomic<int> calls{0};
  EXPECT_CALL(*mock_meta_system_, ReadSlice)
      .Times(kExpectedCalls)
      .WillRepeatedly([&](auto&&...) {
        const int call = ++calls;
        if (call == 1) {
          entered.set_value();
          EXPECT_EQ(release.wait_for(std::chrono::seconds(5)),
                    std::future_status::ready);
        }
        if (call <= kExpectedCalls) reader_->Invalidate(0, 4096);
        return Status::OK();
      });
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = false;
  DataBuffer a, b;
  auto first = Read(a);
  entered.get_future().wait();
  auto second = Read(b);
  resume.set_value();
  for (auto* result : {&first, &second}) {
    ASSERT_EQ(result->wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_TRUE(result->get().IsIoError());
  }
  EXPECT_EQ(calls.load(), kExpectedCalls);
  EXPECT_EQ(a.RawIOBuffer()->Size(), 0u);
  EXPECT_EQ(b.RawIOBuffer()->Size(), 0u);
  ExpectNoPendingRead();
}

TEST_F(FileReaderAsyncTest, LookupInvalidationExhaustsBeforeStorageSubmission) {
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .Times(4)
      .WillRepeatedly([&](auto, auto, Attr* attr) {
        attr->length = 4096;
        reader_->Invalidate(0, std::numeric_limits<int64_t>::max());
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, ReadSlice).Times(0);
  DataBuffer out;
  EXPECT_TRUE(Read(out).get().IsIoError());
  ExpectNoPendingRead();
}

TEST_F(FileReaderAsyncTest, OverlappingInvalidationRetriesWithFreshLength) {
  gflags::FlagSaver flags;
  FLAGS_vfs_prefetch_blocks = 1;
  EXPECT_CALL(*mock_block_store_, EnableCache()).Times(1);
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .WillOnce([](auto, auto, Attr* attr) {
        attr->length = 8192;
        return Status::OK();
      })
      .WillOnce([](auto, auto, Attr* attr) {
        attr->length = 4096;
        return Status::OK();
      });
  EXPECT_CALL(*mock_hub_, GetReadExecutor())
      .WillOnce([&] {
        reader_->Invalidate(4096, 4096);
        for (int i = 0; i < 32; ++i) reader_->Invalidate(8192, 4096);
        return read_executor_.get();
      })
      .WillRepeatedly(Return(read_executor_.get()));
  DataBuffer out;
  std::promise<uint64_t> result;
  reader_->ReadAsync(ctx_, &out, 8192, 0, nullptr,
                     [&](Status s, uint64_t bytes) {
                       EXPECT_TRUE(s.ok());
                       result.set_value(bytes);
                     });
  EXPECT_EQ(result.get_future().get(), 4096);
  EXPECT_EQ(out.RawIOBuffer()->Size(), 4096);
}

TEST_F(FileReaderAsyncTest, AbandonedExclusiveSnapshotReleasesWriterAndGate) {
  using namespace std::chrono_literals;
  class PendingLookup final : public Executor {
   public:
    bool Execute(std::function<void()> task) override {
      pending = std::move(task);
      return true;
    }
    bool Schedule(std::function<void()>, int) override { return false; }
    bool Start() override { return true; }
    bool Stop() override { return true; }
    int ThreadNum() const override { return 0; }
    int TaskNum() const override { return pending ? 1 : 0; }
    std::string Name() const override { return "pending lookup"; }
    std::function<void()> pending;
  } lookup;
  BlockingLane full(1, 0);
  full.Start();
  auto* writer = writer_table_->AcquireWriter(42);
  ASSERT_NE(writer, nullptr);
  uint64_t written = 0;
  ASSERT_TRUE(writer->Write(ctx_, "x", 1, 0, &written).ok());
  // Take the exclusive fallback immediately. Finish the write before gate
  // acquisition, then park the snapshot's metadata lookup on the executor.
  ON_CALL(*mock_hub_, GetHandleManager()).WillByDefault(Return(nullptr));
  ON_CALL(*mock_hub_, GetCleanupExecutor()).WillByDefault(Return(nullptr));
  std::atomic<bool> flushed{false};
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault([&] {
    return flushed ? &full : nullptr;
  });
  EXPECT_CALL(*mock_hub_, GetReadExecutor()).WillOnce(Return(&lookup));
  DataBuffer out;
  auto result = Read(out, nullptr, [&](auto) {
    EXPECT_TRUE(writer->Flush().ok());
    flushed = true;
  });
  ASSERT_TRUE(lookup.pending);
  EXPECT_EQ(result.wait_for(0s), std::future_status::timeout);
  std::promise<void> acquired;
  auto gate = acquired.get_future();
  writer->AcquireMetaExclusiveAsync([&](auto) { acquired.set_value(); });
  EXPECT_EQ(gate.wait_for(0s), std::future_status::timeout);
  lookup.pending = nullptr;
  EXPECT_EQ(gate.wait_for(5s), std::future_status::ready);
  writer_table_->ReleaseWriter(writer);
  EXPECT_EQ(writer_table_->Size(), 0u);
}

TEST_F(FileReaderAsyncTest,
       VersionRetryFromStorageCallbackOffloadsBeforeResubmitting) {
  using namespace std::chrono_literals;
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = true;
  DataBuffer first;
  auto ready = Read(first);
  ASSERT_EQ(ready.wait_for(5s), std::future_status::ready);
  ASSERT_TRUE(ready.get().ok());
  ASSERT_TRUE(ReadyAt(0));

  CompletionLane lane(1);
  lane.Start();
  ON_CALL(*mock_hub_, GetCompletionLane()).WillByDefault(Return(&lane));
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .Times(2)
      .WillRepeatedly([](auto, auto, Attr* attr) {
        attr->length = 8192;
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, ReadSlice)
      .Times(2)
      .WillRepeatedly([](auto, auto, auto, auto, std::vector<Slice>* slices,
                         uint64_t& version) {
        version = 1;
        slices->push_back(Slice{.id = 1, .size = 8192, .len = 8192});
        return Status::OK();
      });

  // Hold the only storage slot through B's callback. Fail a recursive
  // submission immediately instead of waiting for a throttle timeout.
  std::atomic<bool> busy{false};
  StatusCallback finish_b;
  EXPECT_CALL(*mock_block_store_, RangeAsync)
      .WillOnce([&](ContextSPtr, RangeReq req, StatusCallback cb) {
        EXPECT_FALSE(busy.exchange(true));
        std::memset(req.dst.data(), 'b', req.length);
        finish_b = std::move(cb);
      })
      .WillOnce([&](ContextSPtr, RangeReq req, StatusCallback cb) {
        EXPECT_TRUE(lane.IsOnCompletionLane());
        if (busy.exchange(true)) return cb(Status::IoError("slot held"));
        std::memset(req.dst.data(), 'a', req.length);
        cb(Status::OK());
        busy = false;
      });
  DataBuffer out;
  std::promise<Status> result;
  auto completed = result.get_future();
  std::atomic<int> callbacks{0};
  reader_->ReadAsync(ctx_, &out, 8192, 0, nullptr,
                     [&](Status s, uint64_t bytes) {
                       EXPECT_EQ(bytes, 8192u);
                       if (++callbacks == 1) result.set_value(s);
                     });
  ASSERT_TRUE(finish_b);
  reader_->Invalidate(0, 4096);
  ASSERT_TRUE(lane.Post(42, [&] {
    finish_b(Status::OK());
    busy = false;
  }));
  auto state = completed.wait_for(5s);
  lane.Stop();
  ASSERT_EQ(state, std::future_status::ready);
  EXPECT_TRUE(completed.get().ok());
  EXPECT_EQ(callbacks, 1);
  std::string data(8192, 0);
  ASSERT_EQ(out.CopyTo(data.data(), data.size()), data.size());
  EXPECT_EQ(data, std::string(4096, 'a') + std::string(4096, 'b'));
}

TEST_F(FileReaderAsyncTest,
       MultiBlockReadVersionRetryExhaustedReturnsIoErrorNotTornData) {
  DataBuffer first;
  ASSERT_TRUE(Read(first).get().ok());
  ASSERT_TRUE(ReadyAt(0));
  auto exhausted = [] {
    return std::stoull(
        bvar::Variable::describe_exposed("vfs_read_version_retry_exhausted"));
  };
  const auto before = exhausted();
  // Each miss invalidates the other, ready block. The next attempt must
  // fetch that block while keeping the just-completed one.
  int64_t ready_offset = 0;
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .Times(4)
      .WillRepeatedly([](auto, auto, Attr* attr) {
        attr->length = 8192;
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, ReadSlice)
      .Times(4)
      .WillRepeatedly([&](auto&&...) {
        EXPECT_TRUE(ReadyAt(ready_offset));
        reader_->Invalidate(ready_offset, 4096);
        ready_offset = 4096 - ready_offset;
        return Status::OK();
      });
  DataBuffer out;
  std::promise<Status> result;
  reader_->ReadAsync(ctx_, &out, 8192, 0, nullptr,
                     [&](Status s, uint64_t bytes) {
                       EXPECT_EQ(bytes, 0u);
                       result.set_value(s);
                     });
  EXPECT_TRUE(result.get_future().get().IsIoError());
  EXPECT_EQ(out.RawIOBuffer()->Size(), 0u);
  EXPECT_EQ(exhausted(), before + 1);
}

TEST_F(FileReaderAsyncTest, UnrelatedInvalidationsDoNotRetryMultiBlockRead) {
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, 42, _))
      .WillOnce([](auto, auto, Attr* attr) {
        attr->length = 8192;
        return Status::OK();
      });
  EXPECT_CALL(*mock_hub_, GetReadExecutor())
      .WillOnce([&] {
        for (int i = 0; i < 32; ++i) reader_->Invalidate(8192, 4096);
        return read_executor_.get();
      })
      .WillRepeatedly(Return(read_executor_.get()));
  DataBuffer out;
  uint64_t bytes;
  EXPECT_TRUE(reader_->Read(ctx_, &out, 8192, 0, &bytes).ok());
  EXPECT_EQ(bytes, 8192);
}

TEST_F(FileReaderAsyncTest,
       FlushByInoAsyncLastHolderOffloadsCloseWithoutDeadlock) {
  CleanupExecutor cleanup(1);
  cleanup.Start();
  EXPECT_CALL(*mock_hub_, GetCleanupExecutor()).WillOnce(Return(&cleanup));
  auto* writer = writer_table_->AcquireWriter(42);
  ASSERT_NE(writer, nullptr);
  uint64_t written;
  ASSERT_TRUE(writer->Write(ctx_, "x", 1, 0, &written).ok());

  // Let the asynchronous flush take the last table holder while its upload
  // is outstanding. The close task must observe the same sticky error.
  std::promise<StatusCallback> upload;
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](auto, auto, StatusCallback cb) {
        upload.set_value(std::move(cb));
      });
  std::promise<Status> flushed;
  handle_manager_->FlushByInoAsync(42, [&](Status s) { flushed.set_value(s); });
  auto finish_upload = upload.get_future().get();
  writer_table_->ReleaseWriter(writer);
  cleanup.BeginShutdownCapture();
  finish_upload(Status::IoError("injected upload error"));
  EXPECT_FALSE(flushed.get_future().get().ok());
  EXPECT_EQ(writer_table_->Size(), 0);
  EXPECT_FALSE(cleanup.DrainAndStopIoPhase().ok());
  cleanup.Stop();
}

}  // namespace dingofs::client::vfs
