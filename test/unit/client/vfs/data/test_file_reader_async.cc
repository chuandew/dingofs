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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <future>

#include "client/vfs/common/cleanup_executor.h"
#include "client/vfs/common/completion_lane.h"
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
  void TearDown() override {
    reader_->Close();
    reader_->ReleaseRef();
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

  ReadRequestSptr PinReady() {
    std::lock_guard<std::mutex> lock(reader_->mutex_);
    auto req = reader_->requests_.begin()->second;
    req->IncReader();
    return req;
  }
  void Unpin(const ReadRequestSptr& req) {
    reader_->ReleasePartialRequests({{req, 0, 4096}});
  }

  TraceManager trace_;
  FileReader* reader_{};
};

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

TEST_F(FileReaderAsyncTest, ReadyHitBypassesBackpressure) {
  DataBuffer first, second;
  ASSERT_TRUE(Read(first).get().ok());
  gflags::FlagSaver restore_flags;
  FLAGS_vfs_read_mempool_backpressure_watermark = 0.0;
  EXPECT_CALL(*mock_hub_, GetReadCleanupExecutor()).Times(0);
  auto result = Read(second);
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

  // Park always schedules a timeout, even if admission immediately fails.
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

TEST_F(FileReaderAsyncTest, OverlappingInvalidationRetriesWithFreshLength) {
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
  finish_upload(Status::IoError("injected upload error"));
  EXPECT_FALSE(flushed.get_future().get().ok());
  EXPECT_EQ(writer_table_->Size(), 0);
  EXPECT_FALSE(cleanup.DrainAndStopIoPhase().ok());
  cleanup.Stop();
}

}  // namespace dingofs::client::vfs
