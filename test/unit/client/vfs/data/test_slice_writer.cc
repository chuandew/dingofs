/*
 * Copyright (c) 2025 dingodb.com, Inc. All Rights Reserved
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

#include <gflags/gflags.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/data/slice/common.h"
#include "client/vfs/data/slice/slice_writer.h"
#include "client/vfs/data/writer/chunk_writer.h"
#include "client/vfs/data/writer/file_writer.h"
#include "common/options/client.h"
#include "common/status.h"
#include "common/trace/trace_manager.h"
#include "common/writemempool/write_mem_pool.h"
#include "test/unit/client/vfs/test_base.h"
#include "test/unit/client/vfs/test_common.h"
#include "test/unit/common/writemempool/write_mem_pool_test_peer.h"
#include "utils/scoped_cleanup.h"

namespace dingofs {
namespace client {
namespace vfs {

using ::testing::_;
using ::testing::AnyNumber;
using ::testing::DoAll;
using ::testing::Invoke;
using ::testing::Return;
using ::testing::SetArgPointee;

namespace {
inline BlockKey HandleKey(const BlockHandle& h) {
  return h.Visit([](const auto& key) -> BlockKey {
    if constexpr (std::is_same_v<std::decay_t<decltype(key)>, BlockKey>) {
      return key;
    } else {
      CHECK(false) << "not a block key: " << key.Filename();
      return BlockKey();
    }
  });
}
inline uint32_t HandleIndex(const BlockHandle& h) { return HandleKey(h).index; }
inline uint32_t HandleSize(const BlockHandle& h) { return HandleKey(h).size; }
}  // namespace

// Block size: 4 MiB, Chunk size: 64 MiB, page size: 4 KiB
static constexpr uint64_t kBlockSize = 4 * 1024 * 1024;
static constexpr uint64_t kChunkSize = 64 * 1024 * 1024;
static constexpr uint64_t kPageSize = 4096;
static constexpr uint64_t kFsId = 1;
static constexpr uint64_t kIno = 100;
static constexpr uint64_t kChunkIndex = 0;

static SliceDataContext MakeContext() {
  return SliceDataContext(kFsId, kIno, kChunkIndex, kChunkSize, kBlockSize,
                          kPageSize);
}

class SliceWriterTestPeer {
 public:
  static size_t BlockCount(const SliceWriter& writer) {
    return writer.block_datas_.size();
  }
  static size_t FirstBlockPages(const SliceWriter& writer) {
    return writer.block_datas_.at(0)->pages_.size();
  }
  static size_t Inflight(const SliceWriter& writer) {
    return writer.flush_barrier_->Inflight();
  }
};

class SliceWriterTest : public test::VFSTestBase {
 protected:
  void SetUp() override {
    // Set up a real TraceManager (no-op when tracing disabled)
    trace_manager_ = std::make_unique<TraceManager>();
    ON_CALL(*mock_hub_, GetTraceManager())
        .WillByDefault(Return(trace_manager_.get()));
    EXPECT_CALL(*mock_hub_, GetTraceManager()).Times(AnyNumber());

    context_ = std::make_unique<SliceDataContext>(MakeContext());
    sw_ = std::make_shared<SliceWriter>(*context_, mock_hub_,
                                        /*chunk_offset=*/0);
  }

  // Helper: allocate and fill a buffer of given size with a repeated byte val.
  std::vector<char> MakeBuf(uint64_t size, char val = 'A') {
    return std::vector<char>(size, val);
  }

  // Helper: allocate a zeroed buffer.
  std::vector<char> MakeZeroBuf(uint64_t size) {
    return std::vector<char>(size, '\0');
  }

  Status Write(const SliceWriterPtr& writer, const char* buf, int32_t size,
               int32_t chunk_offset) {
    WriteMemPool* pool = mock_hub_->GetWriteMemPool();
    const uint64_t page_size = pool->GetPageSize();
    const size_t page_need =
        static_cast<size_t>(((static_cast<uint64_t>(chunk_offset) % page_size) +
                             static_cast<uint64_t>(size) + page_size - 1) /
                            page_size);
    WriteCredit credit;
    Status status = pool->Reserve(page_need, &credit);
    if (!status.ok()) return status;
    return writer->Write(ctx_, buf, size, chunk_offset, &credit);
  }

  std::unique_ptr<TraceManager> trace_manager_;
  std::unique_ptr<SliceDataContext> context_;
  SliceWriterPtr sw_;
};

// 1. Write 4096 bytes at offset 0; verify Len() == 4096.
TEST_F(SliceWriterTest, Write_Basic_LengthUpdated) {
  auto buf = MakeBuf(4096);
  Status s = Write(sw_, buf.data(), 4096, 0);
  EXPECT_TRUE(s.ok());
  EXPECT_EQ(sw_->Len(), 4096u);
}

// 2. Write data crossing block boundaries; verify multiple blocks are created.
TEST_F(SliceWriterTest, Write_MultiBlock_BoundaryAlignment) {
  // Write kBlockSize + 1024 bytes starting at offset 0; this crosses one
  // block boundary and should touch two blocks.
  uint64_t write_size = kBlockSize + 1024;
  auto buf = MakeBuf(write_size);
  Status s = Write(sw_, buf.data(), write_size, 0);
  EXPECT_TRUE(s.ok());
  EXPECT_EQ(sw_->Len(), write_size);
  // End should be chunk_offset + write_size
  EXPECT_EQ(sw_->End(), write_size);
}

// 2b. An oversized request is rejected by admission before SliceWriter sees
// it. The slice remains untouched and a later fitting write can use offset 0.
TEST_F(SliceWriterTest, Write_OversizedAdmissionLeavesSliceUntouched) {
  // Pool holds exactly one block's pages.
  const int64_t block_pages = kBlockSize / kPageSize;
  auto tiny =
      std::make_unique<WriteMemPool>(block_pages * kPageSize, kPageSize);
  ON_CALL(*mock_hub_, GetWriteMemPool()).WillByDefault(Return(tiny.get()));

  // Use a local SliceWriter so its pages are freed before `tiny` is destroyed.
  auto sw = std::make_shared<SliceWriter>(*context_, mock_hub_,
                                          /*chunk_offset=*/0);

  // block_size + 1 page cannot be admitted atomically.
  const int32_t write_size = static_cast<int32_t>(kBlockSize + kPageSize);
  auto buf = MakeBuf(write_size);

  Status s1 = Write(sw, buf.data(), write_size, 0);
  EXPECT_TRUE(s1.IsNoSpace()) << s1.ToString();
  EXPECT_EQ(sw->Len(), 0u);
  EXPECT_EQ(tiny->GetUsedBytes(), 0);

  // Retry same offset: clean, no abort.
  Status s2 = Write(sw, buf.data(), write_size, 0);
  EXPECT_TRUE(s2.IsNoSpace());
  EXPECT_EQ(sw->Len(), 0u);
  EXPECT_EQ(tiny->GetUsedBytes(), 0);

  // A fitting 1-page write at the same offset now succeeds (state consistent).
  auto small = MakeBuf(kPageSize);
  Status s3 = Write(sw, small.data(), kPageSize, 0);
  EXPECT_TRUE(s3.ok()) << s3.ToString();
  EXPECT_EQ(sw->Len(), kPageSize);
}

TEST_F(SliceWriterTest, PhysicalShortLeavesExistingBlockFlushable) {
  WriteMemPool pool(3 * kPageSize, kPageSize);
  ON_CALL(*mock_hub_, GetWriteMemPool()).WillByDefault(Return(&pool));
  SliceDataContext context(kFsId, kIno, 0, kChunkSize, 2 * kPageSize,
                           kPageSize);
  auto writer = std::make_shared<SliceWriter>(context, mock_hub_, 0);
  auto prefix = MakeBuf(kPageSize, 'p');
  ASSERT_TRUE(Write(writer, prefix.data(), prefix.size(), 0).ok());
  char* stolen = WriteMemPoolTestPeer::RemovePhysicalPage(&pool);
  auto tail = MakeBuf(2 * kPageSize, 't');
  EXPECT_TRUE(
      Write(writer, tail.data(), tail.size(), prefix.size()).IsInternal());
  EXPECT_EQ(writer->Len(), prefix.size());
  EXPECT_EQ(SliceWriterTestPeer::BlockCount(*writer), 1);
  EXPECT_EQ(SliceWriterTestPeer::FirstBlockPages(*writer), 1);
  EXPECT_EQ(SliceWriterTestPeer::Inflight(*writer), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), 1);
  EXPECT_EQ(pool.GetUsedBytes(), kPageSize);

  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](ContextSPtr, PutReq req, StatusCallback cb) {
        std::vector<char> data(req.data.Size());
        req.data.CopyTo(data.data(), data.size());
        EXPECT_EQ(data, prefix);
        cb(Status::OK());
      });
  std::promise<Status> flushed;
  writer->FlushAsync([&](Status s) { flushed.set_value(std::move(s)); });
  EXPECT_TRUE(flushed.get_future().get().ok());
  WriteMemPoolTestPeer::ReturnPhysicalPage(&pool, stolen);
  EXPECT_EQ(pool.GetUsedBytes(), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), pool.BufferCount());
}

TEST_F(SliceWriterTest, CrossBlockPhysicalShortLeavesExistingBlockFlushable) {
  WriteMemPool pool(3 * kPageSize, kPageSize);
  ON_CALL(*mock_hub_, GetWriteMemPool()).WillByDefault(Return(&pool));
  SliceDataContext context(kFsId, kIno, 0, kChunkSize, kPageSize, kPageSize);
  auto writer = std::make_shared<SliceWriter>(context, mock_hub_, 0);
  const std::string prefix(kPageSize - 1, 'p');
  ASSERT_TRUE(Write(writer, prefix.data(), prefix.size(), 0).ok());
  char* stolen[] = {WriteMemPoolTestPeer::RemovePhysicalPage(&pool),
                    WriteMemPoolTestPeer::RemovePhysicalPage(&pool)};

  // 'x' fits the last byte of block 0, 'y' needs a new page in block 1.
  EXPECT_TRUE(Write(writer, "xy", 2, prefix.size()).IsInternal());
  EXPECT_EQ(writer->Len(), prefix.size());
  EXPECT_EQ(SliceWriterTestPeer::BlockCount(*writer), 1);
  EXPECT_EQ(SliceWriterTestPeer::FirstBlockPages(*writer), 1);
  EXPECT_EQ(SliceWriterTestPeer::Inflight(*writer), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), 0);
  EXPECT_EQ(pool.GetUsedBytes(), kPageSize);

  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](ContextSPtr, PutReq req, StatusCallback cb) {
        std::string data(req.data.Size(), ' ');
        req.data.CopyTo(data.data(), data.size());
        EXPECT_EQ(data, prefix);
        cb(Status::OK());
      });
  std::promise<Status> flushed;
  writer->FlushAsync([&](Status s) { flushed.set_value(std::move(s)); });
  EXPECT_TRUE(flushed.get_future().get().ok());
  for (auto* page : stolen)
    WriteMemPoolTestPeer::ReturnPhysicalPage(&pool, page);
  EXPECT_EQ(pool.GetUsedBytes(), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), pool.BufferCount());
}

TEST_F(SliceWriterTest, CrossBlockAppendAllocatesBothMissingPagesTogether) {
  WriteMemPool pool(3 * kPageSize, kPageSize);
  ON_CALL(*mock_hub_, GetWriteMemPool()).WillByDefault(Return(&pool));
  SliceDataContext context(kFsId, kIno, 0, kChunkSize, 2 * kPageSize,
                           kPageSize);
  auto writer = std::make_shared<SliceWriter>(context, mock_hub_, 0);
  auto input = MakeBuf(3 * kPageSize);
  ASSERT_TRUE(Write(writer, input.data(), kPageSize, 0).ok());

  WriteCredit credit;
  ASSERT_TRUE(pool.Reserve(2, &credit).ok());
  EXPECT_CALL(*mock_hub_, GetWriteMemPool())
      .WillOnce(Return(&pool))
      .WillOnce([&] {
        // Both pages must already be materialized when block 1 is constructed.
        EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), 0);
        return &pool;
      });
  ASSERT_TRUE(writer
                  ->Write(ctx_, input.data() + kPageSize, 2 * kPageSize,
                          kPageSize, &credit)
                  .ok());
  EXPECT_TRUE(credit.Empty());
  EXPECT_EQ(writer->Len(), input.size());
  EXPECT_EQ(SliceWriterTestPeer::BlockCount(*writer), 2);
  EXPECT_EQ(SliceWriterTestPeer::FirstBlockPages(*writer), 2);
  writer.reset();
  EXPECT_EQ(pool.GetUsedBytes(), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), pool.BufferCount());
}

TEST_F(SliceWriterTest, SmallAppendsWithEmptyPhysicalPoolPreservePayload) {
  constexpr int32_t kStep = 4096;
  constexpr int32_t kPage = 16 * kStep;
  WriteMemPool pool(2 * kPage, kPage);
  ON_CALL(*mock_hub_, GetWriteMemPool()).WillByDefault(Return(&pool));
  SliceDataContext context(kFsId, kIno, 0, kChunkSize, 2 * kPage, kPage);
  auto writer = std::make_shared<SliceWriter>(context, mock_hub_, 0);
  std::vector<char> input(kPage);
  for (size_t i = 0; i < input.size(); ++i)
    input[i] = static_cast<char>(i % 251);
  ASSERT_TRUE(Write(writer, input.data(), kStep, 0).ok());
  char* stolen = WriteMemPoolTestPeer::RemovePhysicalPage(&pool);
  for (int32_t offset = kStep; offset < kPage; offset += kStep) {
    ASSERT_TRUE(Write(writer, input.data() + offset, kStep, offset).ok());
    EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), 0);
  }
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](ContextSPtr, PutReq req, StatusCallback cb) {
        std::vector<char> bytes(req.data.Size());
        req.data.CopyTo(bytes.data(), bytes.size());
        EXPECT_EQ(bytes, input);
        cb(Status::OK());
      });
  std::promise<Status> flushed;
  writer->FlushAsync([&](Status s) { flushed.set_value(std::move(s)); });
  EXPECT_TRUE(flushed.get_future().get().ok());
  WriteMemPoolTestPeer::ReturnPhysicalPage(&pool, stolen);
  EXPECT_EQ(pool.GetUsedBytes(), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), pool.BufferCount());
}

// 3. Write data, mock NewSliceId returns id=42, mock PutAsync succeeds.
//    Verify callback called with OK, IsFlushCompleted()==true,
//    GetCommitSlice().id==42.
TEST_F(SliceWriterTest, FlushAsync_BasicSuccess) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke(
          [](ContextSPtr, PutReq, StatusCallback cb) { cb(Status::OK()); }));

  auto buf = MakeBuf(4096);
  ASSERT_TRUE(Write(sw_, buf.data(), 4096, 0).ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw_->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  EXPECT_TRUE(sw_->IsFlushCompleted());
  EXPECT_EQ(sw_->GetCommitSlice().id, 42u);
}

TEST_F(SliceWriterTest, FullIoQueueFallsBackWithoutBreakingFileWriter) {
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = true;
  FLAGS_vfs_inline_completion = true;
  BlockingLane lane(1, 1);
  lane.Start();
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane));
  auto* writer = new FileWriter(mock_hub_, kIno);
  writer->AcquireRef();
  SCOPED_CLEANUP({ writer->ReleaseRef(); });
  uint64_t written = 0;
  ASSERT_TRUE(writer->Write(ctx_, "x", 1, 0, &written).ok());

  std::promise<void> entered, resume;
  auto gate = resume.get_future();
  ASSERT_TRUE(lane.PostIoProducer([&] {
    entered.set_value();
    gate.wait();
  }));
  entered.get_future().wait();
  EXPECT_TRUE(lane.PostIoProducer([] {}));
  EXPECT_CALL(*mock_hub_, GetFlushExecutor()).Times(1);
  const auto caller = std::this_thread::get_id();
  EXPECT_CALL(*mock_meta_system_, NewSliceId)
      .WillOnce([&](ContextSPtr, Ino, uint64_t* id) {
        EXPECT_NE(std::this_thread::get_id(), caller);
        EXPECT_FALSE(lane.IsOnBlockingLane());
        *id = 42;
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, WriteSlice).Times(1);
  std::atomic<int> calls{0};
  std::promise<Status> done;
  auto result = done.get_future();
  writer->AsyncFlush(
      [&](Status s) {
        if (++calls == 1) done.set_value(std::move(s));
      },
      ExecHint::kInlineSubmit);
  EXPECT_EQ(result.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  flush_executor_->Stop();
  // A second writer hits the same full queue after the fallback has stopped.
  EXPECT_CALL(*mock_hub_, GetFlushExecutor()).Times(1);
  EXPECT_TRUE(Write(sw_, "y", 1, 0).ok());
  int aborts = 0;
  sw_->FlushAsync(
      [&](Status status) {
        EXPECT_TRUE(status.IsAbort());
        ++aborts;
      },
      ExecHint::kInlineSubmit);
  resume.set_value();
  lane.Stop();
  EXPECT_EQ(aborts, 1);
  EXPECT_TRUE(sw_->IsFlushCompleted());
  EXPECT_EQ(calls.load(), 1);
  ASSERT_EQ(result.wait_for(std::chrono::seconds(0)),
            std::future_status::ready);
  EXPECT_TRUE(result.get().ok());
  EXPECT_TRUE(writer->GetStatus().ok());
  EXPECT_TRUE(writer->TryFastCleanCheck());
}

TEST_F(SliceWriterTest, DrainedIoQueueAbortsInlineFlushExactlyOnce) {
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = true;
  FLAGS_vfs_inline_completion = true;
  BlockingLane lane(1, 1);
  lane.Start();
  lane.DrainIoProducers();
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane));
  EXPECT_CALL(*mock_hub_, GetFlushExecutor()).Times(0);
  EXPECT_CALL(*mock_meta_system_, NewSliceId).Times(0);
  EXPECT_CALL(*mock_block_store_, PutAsync).Times(0);
  ASSERT_TRUE(Write(sw_, "x", 1, 0).ok());
  int calls = 0;
  sw_->FlushAsync(
      [&](Status s) {
        EXPECT_TRUE(s.IsAbort());
        ++calls;
      },
      ExecHint::kInlineSubmit);
  lane.Stop();
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(sw_->IsFlushCompleted());
}

TEST_F(SliceWriterTest, FlushAsync_PutPayloadPreservesCrossBlockByteOrder) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(43u), Return(Status::OK())));

  const int32_t first_size = static_cast<int32_t>(kPageSize + 137);
  const int32_t total_size =
      static_cast<int32_t>(kBlockSize + (2 * kPageSize) + 333);
  std::vector<char> input(total_size);
  for (size_t i = 0; i < input.size(); ++i) {
    input[i] = static_cast<char>((i * 41 + 17) % 251);
  }

  std::mutex payload_mutex;
  std::map<uint32_t, std::vector<char>> uploaded;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        std::vector<char> bytes(req.data.Size());
        req.data.CopyTo(bytes.data(), bytes.size());
        {
          std::lock_guard<std::mutex> lock(payload_mutex);
          uploaded.emplace(HandleIndex(req.handle), std::move(bytes));
        }
        cb(Status::OK());
      }));

  ASSERT_TRUE(Write(sw_, input.data(), first_size, 0).ok());
  ASSERT_TRUE(
      Write(sw_, input.data() + first_size, total_size - first_size, first_size)
          .ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw_->FlushAsync([&](Status status) {
    EXPECT_TRUE(status.ok()) << status.ToString();
    waiter.Done();
  });
  waiter.Wait();

  std::lock_guard<std::mutex> lock(payload_mutex);
  ASSERT_EQ(uploaded.size(), 2);
  ASSERT_EQ(uploaded[0].size(), kBlockSize);
  ASSERT_EQ(uploaded[1].size(), input.size() - kBlockSize);
  EXPECT_TRUE(
      std::equal(uploaded[0].begin(), uploaded[0].end(), input.begin()));
  EXPECT_TRUE(std::equal(uploaded[1].begin(), uploaded[1].end(),
                         input.begin() + kBlockSize));
}

TEST_F(SliceWriterTest, FlushAsync_PagesLiveUntilUploadCallback) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(44u), Return(Status::OK())));

  std::mutex callback_mutex;
  StatusCallback held_callback;
  PutReq held_request;
  std::promise<void> submitted;
  auto submitted_future = submitted.get_future();
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillOnce(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lock(callback_mutex);
          held_request = std::move(req);
          held_callback = std::move(cb);
        }
        submitted.set_value();
      }));

  constexpr int32_t kSize = (2 * kPageSize) + 123;
  std::vector<char> input(kSize);
  for (size_t i = 0; i < input.size(); ++i) {
    input[i] = static_cast<char>((i * 29 + 7) % 253);
  }
  ASSERT_TRUE(Write(sw_, input.data(), input.size(), 0).ok());
  ASSERT_GT(write_buf_mgr_->GetUsedBytes(), 0);

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw_->FlushAsync([&](Status status) {
    EXPECT_TRUE(status.ok()) << status.ToString();
    waiter.Done();
  });
  ASSERT_EQ(submitted_future.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);

  // PutAsync has returned but its completion has not fired. BlockData must
  // still own the pages, and the non-owning IOBuffer observed by the backend
  // must contain the original bytes.
  EXPECT_GT(write_buf_mgr_->GetUsedBytes(), 0);

  StatusCallback callback;
  std::vector<char> uploaded;
  {
    std::lock_guard<std::mutex> lock(callback_mutex);
    uploaded.resize(held_request.data.Size());
    held_request.data.CopyTo(uploaded.data(), uploaded.size());
    callback = std::move(held_callback);
  }
  EXPECT_EQ(uploaded, input);
  ASSERT_TRUE(static_cast<bool>(callback));
  callback(Status::OK());
  waiter.Wait(std::chrono::seconds(5));
  EXPECT_EQ(write_buf_mgr_->GetUsedBytes(), 0);
}

// 4. Verify slice has correct offset, length, id after flush.
TEST_F(SliceWriterTest, FlushAsync_CommitSlice_CorrectFields) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(99u), Return(Status::OK())));
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke(
          [](ContextSPtr, PutReq, StatusCallback cb) { cb(Status::OK()); }));

  uint64_t write_size = 8192;
  auto buf = MakeBuf(write_size);
  ASSERT_TRUE(Write(sw_, buf.data(), write_size, 0).ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw_->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  Slice commit = sw_->GetCommitSlice();
  EXPECT_EQ(commit.id, 99u);
  // chunk_offset_=0, len_=write_size
  EXPECT_EQ(commit.pos, 0);
  EXPECT_EQ(commit.size, write_size);
  EXPECT_EQ(commit.off, 0);
  EXPECT_EQ(commit.len, write_size);
}

// 5. Mock NewSliceId returns error; FlushAsync callback gets error.
TEST_F(SliceWriterTest, FlushAsync_NewSliceId_Fails) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(Return(Status::IoError("id allocation failed")));

  auto buf = MakeBuf(4096);
  ASSERT_TRUE(Write(sw_, buf.data(), 4096, 0).ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw_->FlushAsync([&](Status s) {
    EXPECT_FALSE(s.ok());
    waiter.Done();
  });
  waiter.Wait();
}

// 6. Mock PutAsync returns error; FlushAsync callback gets error.
TEST_F(SliceWriterTest, FlushAsync_BlockStore_PutAsync_Fails) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(1u), Return(Status::OK())));
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([](ContextSPtr, PutReq, StatusCallback cb) {
        cb(Status::IoError("block store write failed"));
      }));

  auto buf = MakeBuf(4096);
  ASSERT_TRUE(Write(sw_, buf.data(), 4096, 0).ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw_->FlushAsync([&](Status s) {
    EXPECT_FALSE(s.ok());
    waiter.Done();
  });
  waiter.Wait();
}

// 7. Call FlushAsync twice; second call should CHECK-fail due to the
// flush_requested_
// gate.
//    We only test that the first FlushAsync completes successfully.
TEST_F(SliceWriterTest, FlushAsync_OnlyCalledOnce) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(7u), Return(Status::OK())));
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke(
          [](ContextSPtr, PutReq, StatusCallback cb) { cb(Status::OK()); }));

  auto buf = MakeBuf(4096);
  ASSERT_TRUE(Write(sw_, buf.data(), 4096, 0).ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw_->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  // After the first flush completes, IsFlushCompleted() must be true.
  EXPECT_TRUE(sw_->IsFlushCompleted());
  // The SliceWriter enforces single-flush via CHECK; we do not call
  // FlushAsync a second time here to avoid a crash in the test process.
}

// 8. Write zero buffer (all zeros) — blocks are still created and PutAsync
//    is invoked (ZeroBlock detection, if any, is internal to BlockData/page).
//    The slice must still flush successfully.
TEST_F(SliceWriterTest, Write_ZeroData_FlushSucceeds) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(5u), Return(Status::OK())));
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke(
          [](ContextSPtr, PutReq, StatusCallback cb) { cb(Status::OK()); }));

  auto buf = MakeZeroBuf(4096);
  ASSERT_TRUE(Write(sw_, buf.data(), 4096, 0).ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw_->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  EXPECT_TRUE(sw_->IsFlushCompleted());
}

// 9. After multiple writes, verify total length via Len().
TEST_F(SliceWriterTest, GetWrittenLength_CorrectValue) {
  uint64_t first = 1024;
  uint64_t second = 2048;

  auto buf1 = MakeBuf(first, 'X');
  auto buf2 = MakeBuf(second, 'Y');

  ASSERT_TRUE(Write(sw_, buf1.data(), first, 0).ok());
  ASSERT_TRUE(Write(sw_, buf2.data(), second, first).ok());

  EXPECT_EQ(sw_->Len(), first + second);
  EXPECT_EQ(sw_->End(), first + second);
}

// 10. No writes before flush — DoFlush CHECKs block_datas_.size() > 0, so
//     we create a separate SliceWriter and verify that Len()==0 before flush.
//     (The actual empty-flush path hits CHECK; we only verify pre-flush state.)
TEST_F(SliceWriterTest, NoWrites_LenIsZero) {
  // A fresh SliceWriter with no writes must have Len() == 0.
  EXPECT_EQ(sw_->Len(), 0u);
  EXPECT_FALSE(sw_->IsFlushCompleted());
  EXPECT_EQ(sw_->ChunkOffset(), 0u);
}

// ---------------------------------------------------------------------------
// Phase 3: Slice-Relative block_index tests (target behavior — red-light)
// ---------------------------------------------------------------------------

// Helper fixture with configurable chunk_offset for SliceWriter construction.
class SliceWriterSliceRelativeTest : public test::VFSTestBase {
 protected:
  void SetUp() override {
    trace_manager_ = std::make_unique<TraceManager>();
    ON_CALL(*mock_hub_, GetTraceManager())
        .WillByDefault(Return(trace_manager_.get()));
    EXPECT_CALL(*mock_hub_, GetTraceManager()).Times(AnyNumber());

    context_ = std::make_unique<SliceDataContext>(MakeContext());
  }

  // Create a SliceWriter starting at the given chunk_offset.
  SliceWriterPtr MakeSliceWriter(int32_t chunk_offset) {
    return std::make_shared<SliceWriter>(*context_, mock_hub_, chunk_offset);
  }

  std::vector<char> MakeBuf(uint64_t size, char val = 'A') {
    return std::vector<char>(size, val);
  }

  Status Write(const SliceWriterPtr& writer, const char* buf, int32_t size,
               int32_t chunk_offset) {
    WriteMemPool* pool = mock_hub_->GetWriteMemPool();
    const uint64_t page_size = pool->GetPageSize();
    const size_t page_need =
        static_cast<size_t>(((static_cast<uint64_t>(chunk_offset) % page_size) +
                             static_cast<uint64_t>(size) + page_size - 1) /
                            page_size);
    WriteCredit credit;
    Status status = pool->Reserve(page_need, &credit);
    if (!status.ok()) return status;
    return writer->Write(ctx_, buf, size, chunk_offset, &credit);
  }

  std::unique_ptr<TraceManager> trace_manager_;
  std::unique_ptr<SliceDataContext> context_;
};

// 1. SliceWriter(chunk_offset=5MB), Write(9MB, off=5MB)
//    Target: block indices should be {0,1,2} (slice-relative).
//    Current (chunk-relative) produces {1,2,3} — test will fail (red).
TEST_F(SliceWriterSliceRelativeTest, Write_SliceRelative_StartsFromZero) {
  const int32_t kStartOffset = 5 * 1024 * 1024;  // 5MB
  const int32_t kWriteSize = 9 * 1024 * 1024;    // 9MB
  auto sw = MakeSliceWriter(kStartOffset);

  // Capture all block indices from PutAsync calls.
  std::vector<uint32_t> captured_indices;
  std::mutex mu;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lk(mu);
          captured_indices.push_back(HandleIndex(req.handle));
        }
        cb(Status::OK());
      }));
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(100u), Return(Status::OK())));

  auto buf = MakeBuf(kWriteSize);
  ASSERT_TRUE(Write(sw, buf.data(), kWriteSize, kStartOffset).ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  // Sort captured indices for deterministic comparison.
  std::sort(captured_indices.begin(), captured_indices.end());
  ASSERT_EQ(captured_indices.size(), 3u);
  EXPECT_EQ(captured_indices[0], 0u);
  EXPECT_EQ(captured_indices[1], 1u);
  EXPECT_EQ(captured_indices[2], 2u);
}

// 2. Verify 3 blocks have correct sizes: 4MB, 4MB, 1MB (slice-relative).
TEST_F(SliceWriterSliceRelativeTest, Write_MultiBlock_Sequential) {
  const int32_t kStartOffset = 5 * 1024 * 1024;
  const int32_t kWriteSize = 9 * 1024 * 1024;
  auto sw = MakeSliceWriter(kStartOffset);

  // Capture block index -> data size.
  std::map<uint32_t, size_t> block_sizes;
  std::mutex mu;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lk(mu);
          block_sizes[HandleIndex(req.handle)] = req.data.Size();
        }
        cb(Status::OK());
      }));
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(101u), Return(Status::OK())));

  auto buf = MakeBuf(kWriteSize);
  ASSERT_TRUE(Write(sw, buf.data(), kWriteSize, kStartOffset).ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  ASSERT_EQ(block_sizes.size(), 3u);
  EXPECT_EQ(block_sizes[0], kBlockSize);        // 4MB
  EXPECT_EQ(block_sizes[1], kBlockSize);        // 4MB
  EXPECT_EQ(block_sizes[2], 1u * 1024 * 1024);  // 1MB
}

// 3. Four 1MB writes → single block (index=0), total Len()=4MB.
TEST_F(SliceWriterSliceRelativeTest, Write_MultipleSmallWrites_SameBlock) {
  auto sw = MakeSliceWriter(0);
  const int32_t kSmallSize = 1 * 1024 * 1024;

  for (int i = 0; i < 4; ++i) {
    auto buf = MakeBuf(kSmallSize, 'A' + i);
    ASSERT_TRUE(Write(sw, buf.data(), kSmallSize, i * kSmallSize).ok());
  }
  EXPECT_EQ(sw->Len(), static_cast<int32_t>(4 * kSmallSize));

  // Flush and verify only one block with index=0.
  std::vector<uint32_t> captured_indices;
  std::mutex mu;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lk(mu);
          captured_indices.push_back(HandleIndex(req.handle));
        }
        cb(Status::OK());
      }));
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(102u), Return(Status::OK())));

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  ASSERT_EQ(captured_indices.size(), 1u);
  EXPECT_EQ(captured_indices[0], 0u);
}

// 4. Write(3MB) + Write(2MB) crosses block boundary → two blocks.
TEST_F(SliceWriterSliceRelativeTest, Write_SmallWrites_CrossBoundary) {
  auto sw = MakeSliceWriter(0);
  const int32_t k3MB = 3 * 1024 * 1024;
  const int32_t k2MB = 2 * 1024 * 1024;

  auto buf1 = MakeBuf(k3MB, 'X');
  auto buf2 = MakeBuf(k2MB, 'Y');
  ASSERT_TRUE(Write(sw, buf1.data(), k3MB, 0).ok());
  ASSERT_TRUE(Write(sw, buf2.data(), k2MB, k3MB).ok());
  EXPECT_EQ(sw->Len(), k3MB + k2MB);

  std::vector<uint32_t> captured_indices;
  std::mutex mu;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lk(mu);
          captured_indices.push_back(HandleIndex(req.handle));
        }
        cb(Status::OK());
      }));
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(103u), Return(Status::OK())));

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  std::sort(captured_indices.begin(), captured_indices.end());
  ASSERT_EQ(captured_indices.size(), 2u);
  EXPECT_EQ(captured_indices[0], 0u);
  EXPECT_EQ(captured_indices[1], 1u);
}

// 5. Flush last block — verify BlockKey.size equals actual data size (1MB).
TEST_F(SliceWriterSliceRelativeTest, Flush_LastBlock_ActualSize) {
  const int32_t kStartOffset = 5 * 1024 * 1024;
  const int32_t kWriteSize = 9 * 1024 * 1024;
  auto sw = MakeSliceWriter(kStartOffset);

  // Capture BlockKey.size per block_index.
  std::map<uint32_t, uint32_t> key_sizes;
  std::mutex mu;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lk(mu);
          key_sizes[HandleIndex(req.handle)] = HandleSize(req.handle);
        }
        cb(Status::OK());
      }));
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(104u), Return(Status::OK())));

  auto buf = MakeBuf(kWriteSize);
  ASSERT_TRUE(Write(sw, buf.data(), kWriteSize, kStartOffset).ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  // Last block (index=2) should have actual size = 1MB, not block_size.
  ASSERT_EQ(key_sizes.size(), 3u);
  EXPECT_EQ(key_sizes[0], kBlockSize);
  EXPECT_EQ(key_sizes[1], kBlockSize);
  EXPECT_EQ(key_sizes[2], 1u * 1024 * 1024);
}

// 6. Write(100 bytes) → one block, BlockKey.size=100.
TEST_F(SliceWriterSliceRelativeTest, Write_SingleBlockLessThanBlockSize) {
  auto sw = MakeSliceWriter(0);

  uint32_t captured_key_size = 0;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        captured_key_size = HandleSize(req.handle);
        cb(Status::OK());
      }));
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(105u), Return(Status::OK())));

  auto buf = MakeBuf(100, 'Z');
  ASSERT_TRUE(Write(sw, buf.data(), 100, 0).ok());
  EXPECT_EQ(sw->Len(), 100);

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  EXPECT_EQ(captured_key_size, 100u);
}

// 7. Reverse write should be rejected (target: only forward append allowed).
//    Current code allows reverse via `end_in_chunk == chunk_offset_`.
//    After migration, SliceWriter::Write CHECKs chunk_offset == End() only.
TEST_F(SliceWriterSliceRelativeTest, Write_ReverseWrite_CheckFails) {
  const int32_t k4MB = 4 * 1024 * 1024;
  auto sw = MakeSliceWriter(k4MB);

  // First write at offset 4MB (the starting chunk_offset).
  auto buf1 = MakeBuf(k4MB);
  ASSERT_TRUE(Write(sw, buf1.data(), k4MB, k4MB).ok());

  // Reverse write: [2MB, 4MB) prepends to the slice — target rejects this.
  auto buf2 = MakeBuf(2 * 1024 * 1024);
  EXPECT_DEATH(Write(sw, buf2.data(), 2 * 1024 * 1024, 2 * 1024 * 1024), "");
}

// Forward-gap write should be rejected: SliceWriter enforces
// CHECK_EQ(chunk_offset, End()), so skipping ahead is not allowed.
TEST_F(SliceWriterSliceRelativeTest, Write_ForwardGap_CheckFails) {
  const int32_t k4MB = 4 * 1024 * 1024;
  auto sw = MakeSliceWriter(k4MB);

  auto buf1 = MakeBuf(k4MB);
  ASSERT_TRUE(Write(sw, buf1.data(), k4MB, k4MB).ok());
  // End() is now 8MB. Writing at 10MB leaves a 2MB hole -> reject.
  auto buf2 = MakeBuf(k4MB);
  EXPECT_DEATH(Write(sw, buf2.data(), k4MB, 10 * 1024 * 1024), "");
}

// First Write at wrong starting offset should be rejected
// (chunk_offset_ is set at construction, forward-append only).
TEST_F(SliceWriterSliceRelativeTest, Write_WrongStartOffset_CheckFails) {
  const int32_t k4MB = 4 * 1024 * 1024;
  auto sw = MakeSliceWriter(k4MB);  // ctor sets chunk_offset_ = 4MB

  // Slice starts at 4MB; writing at 0 / 2MB / 6MB are all != End() -> reject.
  auto buf = MakeBuf(k4MB);
  EXPECT_DEATH(Write(sw, buf.data(), k4MB, 0), "");
}

// ChunkOffset() is const after construction: multiple forward writes never
// shift it.
TEST_F(SliceWriterSliceRelativeTest, ChunkOffset_StableAfterWrites) {
  const int32_t kStart = 5 * 1024 * 1024;
  auto sw = MakeSliceWriter(kStart);

  EXPECT_EQ(sw->ChunkOffset(), kStart);

  const int32_t k1MB = 1 * 1024 * 1024;
  int32_t off = kStart;
  for (int i = 0; i < 8; ++i) {
    auto buf = MakeBuf(k1MB, 'A' + i);
    ASSERT_TRUE(Write(sw, buf.data(), k1MB, off).ok());
    off += k1MB;
    EXPECT_EQ(sw->ChunkOffset(), kStart) << "after write " << i;
    EXPECT_EQ(sw->End(), off) << "after write " << i;
  }
  EXPECT_EQ(sw->Len(), 8 * k1MB);
}

// 8. GetCommitSlice returns correct fields for a non-zero chunk_offset.
TEST_F(SliceWriterSliceRelativeTest, GetCommitSlice_CorrectFields) {
  const int32_t kStartOffset = 5 * 1024 * 1024;
  const int32_t kWriteSize = 9 * 1024 * 1024;
  auto sw = MakeSliceWriter(kStartOffset);

  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(200u), Return(Status::OK())));
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke(
          [](ContextSPtr, PutReq, StatusCallback cb) { cb(Status::OK()); }));

  auto buf = MakeBuf(kWriteSize);
  ASSERT_TRUE(Write(sw, buf.data(), kWriteSize, kStartOffset).ok());

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  Slice commit = sw->GetCommitSlice();
  EXPECT_EQ(commit.id, 200u);
  EXPECT_EQ(commit.pos, kStartOffset);  // 5MB
  EXPECT_EQ(commit.size, kWriteSize);   // 9MB
  EXPECT_EQ(commit.off, 0);
  EXPECT_EQ(commit.len, kWriteSize);  // 9MB
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs

namespace dingofs {
namespace client {
namespace vfs {

// ---------------------------------------------------------------------------
// Phase: Streaming upload tests (TDD)
// ---------------------------------------------------------------------------

class SliceWriterStreamingTest : public test::VFSTestBase {
 protected:
  using VFSTestBase::VFSTestBase;

  void SetUp() override {
    trace_manager_ = std::make_unique<TraceManager>();
    ON_CALL(*mock_hub_, GetTraceManager())
        .WillByDefault(Return(trace_manager_.get()));
    EXPECT_CALL(*mock_hub_, GetTraceManager()).Times(AnyNumber());

    context_ = std::make_unique<SliceDataContext>(MakeContext());
  }

  SliceWriterPtr MakeStreamingWriter(int32_t chunk_offset = 0) {
    auto sw = std::make_shared<SliceWriter>(*context_, mock_hub_, chunk_offset);
    sw->StartPrepareSliceId();
    return sw;
  }

  // Wait for write_background_executor_ to drain (PrepareSliceId runs there).
  void WaitWriteBackgroundExecutorIdle() {
    test::AsyncWaiter w;
    w.Expect(1);
    write_background_executor_->Execute([&w]() { w.Done(); });
    w.Wait();
  }

  // Wait for cb_executor_ to drain (OnBlockUploaded runs there).
  void WaitCBExecutorIdle() {
    test::AsyncWaiter w;
    w.Expect(1);
    cb_executor_->Execute([&w]() { w.Done(); });
    w.Wait();
  }

  std::vector<char> MakeBuf(uint64_t size, char val = 'A') {
    return std::vector<char>(size, val);
  }

  Status Write(const SliceWriterPtr& writer, const char* buf, int32_t size,
               int32_t chunk_offset) {
    WriteMemPool* pool = mock_hub_->GetWriteMemPool();
    const uint64_t page_size = pool->GetPageSize();
    const size_t page_need =
        static_cast<size_t>(((static_cast<uint64_t>(chunk_offset) % page_size) +
                             static_cast<uint64_t>(size) + page_size - 1) /
                            page_size);
    WriteCredit credit;
    Status status = pool->Reserve(page_need, &credit);
    if (!status.ok()) return status;
    return writer->Write(ctx_, buf, size, chunk_offset, &credit);
  }

  std::unique_ptr<TraceManager> trace_manager_;
  std::unique_ptr<SliceDataContext> context_;
};

TEST_F(SliceWriterStreamingTest,
       SlowNewSliceIdFloodDoesNotStarveBlockingLanePostCommitOrAbortReads) {
  using namespace std::chrono_literals;
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = true;
  BlockingLane lane(3, 8);
  lane.Start();
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane));
  EXPECT_CALL(*mock_hub_, GetWriteBackgroundExecutor()).Times(0);

  std::promise<void> both_entered, resume, post_commit, read;
  std::promise<Status> flushed;
  auto gate = resume.get_future().share();
  std::atomic<int> calls{0};
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .Times(2)
      .WillRepeatedly([&](ContextSPtr, Ino, uint64_t* id) {
        EXPECT_TRUE(lane.IsOnBlockingLane());
        int call = ++calls;
        if (call == 2) both_entered.set_value();
        EXPECT_EQ(gate.wait_for(15s), std::future_status::ready);
        *id = call;
        return Status::OK();
      });

  auto prefetch = MakeStreamingWriter();
  auto foreground = MakeStreamingWriter();
  std::vector<std::future<void>> flood;
  for (int i = 0; i < 4; ++i) {
    flood.push_back(std::async(std::launch::async, [&] {
      for (int j = 0; j < 25; ++j) MakeStreamingWriter();
    }));
  }
  for (auto& batch : flood) batch.get();
  EXPECT_TRUE(Write(foreground, "x", 1, 0).ok());
  EXPECT_GT(write_buf_mgr_->GetUsedBytes(), 0);
  foreground->FlushAsync([&](Status s) { flushed.set_value(std::move(s)); },
                         ExecHint::kInlineSubmit);
  EXPECT_EQ(both_entered.get_future().wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(lane.PostPostCommit([&] { post_commit.set_value(); }));
  EXPECT_TRUE(lane.PostIoProducer([&] { read.set_value(); }));
  EXPECT_EQ(post_commit.get_future().wait_for(5s), std::future_status::ready);
  EXPECT_EQ(read.get_future().wait_for(5s), std::future_status::ready);

  resume.set_value();
  lane.Stop();
  EXPECT_TRUE(flushed.get_future().get().ok());
  EXPECT_NE(prefetch->SliceId(), 0u);
  EXPECT_NE(foreground->SliceId(), 0u);
  EXPECT_EQ(write_buf_mgr_->GetUsedBytes(), 0);
}

TEST_F(SliceWriterStreamingTest, TwoThreadLaneSkipsSpeculativeTaskSetup) {
  BlockingLane lane(2, 8);
  lane.Start();
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane));
  EXPECT_CALL(*mock_hub_, GetTraceManager()).Times(0);
  EXPECT_CALL(*mock_meta_system_, NewSliceId).Times(0);
  auto writer = MakeStreamingWriter();
  lane.Stop();
  EXPECT_EQ(writer->SliceId(), 0u);
}

TEST_F(SliceWriterStreamingTest, QueuedPrefetchSkipsAlreadyPublishedId) {
  std::promise<void> resume;
  auto gate = resume.get_future().share();
  ASSERT_TRUE(write_background_executor_->Execute([gate] { gate.wait(); }));
  EXPECT_CALL(*mock_meta_system_, NewSliceId)
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));
  auto writer = MakeStreamingWriter();
  std::promise<Status> flushed;
  writer->FlushAsync([&](Status s) { flushed.set_value(std::move(s)); });
  EXPECT_TRUE(flushed.get_future().get().ok());
  resume.set_value();
  WaitWriteBackgroundExecutorIdle();
  EXPECT_EQ(writer->SliceId(), 42u);
}

class SliceWriterLocalCacheTest : public SliceWriterStreamingTest {
 protected:
  class Metadata : public test::MockMetaSystem {
   public:
    MOCK_METHOD(bool, TryNewSliceIdLocal, (uint64_t*), (override));
  };
  SliceWriterLocalCacheTest()
      : SliceWriterStreamingTest(std::make_unique<Metadata>()) {}

  Status WriteFullBlock(ChunkWriter& writer) {
    auto data = MakeBuf(kBlockSize);
    WriteCredit credit;
    DINGOFS_RETURN_NOT_OK(
        write_buf_mgr_->Reserve(kBlockSize / kPageSize, &credit));
    return writer.Write(ctx_, data.data(), data.size(), 0, &credit);
  }

  Status Flush(ChunkWriter& writer) {
    std::promise<Status> flushed;
    writer.FlushAsync([&](Status s) { flushed.set_value(std::move(s)); });
    return flushed.get_future().get();
  }
};

TEST_F(SliceWriterLocalCacheTest,
       FirstFullBlockConsumesOneLocalIdAndStreamsOnce) {
  EXPECT_CALL(*static_cast<Metadata*>(mock_meta_system_), TryNewSliceIdLocal)
      .WillOnce(DoAll(SetArgPointee<0>(73u), Return(true)));
  EXPECT_CALL(*mock_meta_system_, NewSliceId).Times(0);
  int uploads = 0;
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](ContextSPtr, PutReq req, StatusCallback cb) {
        EXPECT_EQ(HandleKey(req.handle), BlockKey(73, 0, kBlockSize));
        ++uploads;
        cb(Status::OK());
      });
  ChunkWriter writer(mock_hub_, kIno, 0);
  ASSERT_TRUE(WriteFullBlock(writer).ok());
  EXPECT_EQ(uploads, 1);
  EXPECT_TRUE(Flush(writer).ok());
}

TEST_F(SliceWriterLocalCacheTest,
       FirstFullBlockLocalMissPrefetchesAndReusesId) {
  EXPECT_CALL(*static_cast<Metadata*>(mock_meta_system_), TryNewSliceIdLocal)
      .Times(2)
      .WillRepeatedly(Return(false));
  std::promise<void> finish_prefetch;
  auto gate = finish_prefetch.get_future();
  EXPECT_CALL(*mock_meta_system_, NewSliceId)
      .WillOnce([&](ContextSPtr, Ino, uint64_t* id) {
        gate.wait();
        *id = 74;
        return Status::OK();
      });
  int uploads = 0;
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](ContextSPtr, PutReq req, StatusCallback cb) {
        EXPECT_EQ(HandleKey(req.handle), BlockKey(74, 0, kBlockSize));
        ++uploads;
        cb(Status::OK());
      });
  ChunkWriter writer(mock_hub_, kIno, 0);
  EXPECT_TRUE(WriteFullBlock(writer).ok());
  finish_prefetch.set_value();
  WaitWriteBackgroundExecutorIdle();
  EXPECT_EQ(uploads, 0);
  EXPECT_TRUE(Flush(writer).ok());
  EXPECT_EQ(uploads, 1);
}

TEST_F(SliceWriterLocalCacheTest,
       FirstFullBlockLocalMissThenRefillStreamsBeforeFlush) {
  EXPECT_CALL(*static_cast<Metadata*>(mock_meta_system_), TryNewSliceIdLocal)
      .WillOnce(Return(false))
      .WillOnce(DoAll(SetArgPointee<0>(75u), Return(true)));
  EXPECT_CALL(*mock_meta_system_, NewSliceId).Times(0);
  int uploads = 0;
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](ContextSPtr, PutReq req, StatusCallback cb) {
        EXPECT_EQ(HandleKey(req.handle), BlockKey(75, 0, kBlockSize));
        ++uploads;
        cb(Status::OK());
      });
  ChunkWriter writer(mock_hub_, kIno, 0);
  ASSERT_TRUE(WriteFullBlock(writer).ok());
  EXPECT_EQ(uploads, 1);
  EXPECT_TRUE(Flush(writer).ok());
  EXPECT_EQ(uploads, 1);
}

TEST_F(SliceWriterLocalCacheTest,
       ThrottledPrefetchResumesStreamingViaLocalIdCache) {
  BlockingLane lane(3, 8);
  lane.Start();
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane));
  ASSERT_TRUE(mock_hub_->TryAcquirePrepareSliceIdSlot(1));
  auto release =
      MakeScopedCleanup([&] { mock_hub_->ReleasePrepareSliceIdSlot(); });
  EXPECT_CALL(*mock_meta_system_, NewSliceId).Times(0);
  EXPECT_CALL(*static_cast<Metadata*>(mock_meta_system_), TryNewSliceIdLocal)
      .WillOnce(Return(false))
      .WillOnce(DoAll(SetArgPointee<0>(73u), Return(true)));
  auto writer = MakeStreamingWriter();
  EXPECT_EQ(writer->SliceId(), 0u);

  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([](ContextSPtr, PutReq req, StatusCallback cb) {
        EXPECT_EQ(HandleKey(req.handle), BlockKey(73, 0, kBlockSize));
        cb(Status::OK());
      });
  auto block = MakeBuf(kBlockSize);
  ASSERT_TRUE(Write(writer, block.data(), kBlockSize, 0).ok());
  WaitCBExecutorIdle();
  EXPECT_EQ(writer->SliceId(), 73u);
}

TEST_F(SliceWriterStreamingTest,
       FallbackNewSliceIdFailureUsesConcurrentPrefetchWinner) {
  std::promise<void> entered, resume;
  EXPECT_CALL(*mock_meta_system_, NewSliceId)
      .WillOnce([&](ContextSPtr, Ino, uint64_t*) {
        entered.set_value();
        resume.get_future().wait();
        return Status::IoError("fallback failed");
      })
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  auto writer = std::make_shared<SliceWriter>(*context_, mock_hub_, 0);
  ASSERT_TRUE(Write(writer, "x", 1, 0).ok());
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([](ContextSPtr, PutReq req, StatusCallback cb) {
        EXPECT_EQ(HandleKey(req.handle).id, 42u);
        cb(Status::OK());
      });
  std::promise<Status> flushed;
  writer->FlushAsync([&](Status s) { flushed.set_value(std::move(s)); });
  entered.get_future().wait();
  writer->StartPrepareSliceId();
  WaitWriteBackgroundExecutorIdle();
  EXPECT_EQ(writer->SliceId(), 42u);
  resume.set_value();
  EXPECT_TRUE(flushed.get_future().get().ok());
}

// UT-1: Write 10MB (2.5 blocks). Write path uploads block[0,1] via streaming.
//       FlushAsync uploads the remaining block[2] (partial).
TEST_F(SliceWriterStreamingTest, UT1_FlushUpTo_OnlyFullBlocks) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  std::vector<uint32_t> uploaded_indices;
  std::mutex mu;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lk(mu);
          uploaded_indices.push_back(HandleIndex(req.handle));
        }
        cb(Status::OK());
      }));

  auto sw = MakeStreamingWriter(0);
  WaitWriteBackgroundExecutorIdle();  // slice_id_ = 42

  // Write 10MB = 2 full blocks (4MB each) + 2MB partial
  auto buf = MakeBuf(10 * 1024 * 1024);
  ASSERT_TRUE(Write(sw, buf.data(), 10 * 1024 * 1024, 0).ok());
  WaitCBExecutorIdle();

  // After Write: streaming uploaded block[0] and block[1]
  {
    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(uploaded_indices.size(), 2u);
    std::sort(uploaded_indices.begin(), uploaded_indices.end());
    EXPECT_EQ(uploaded_indices[0], 0u);
    EXPECT_EQ(uploaded_indices[1], 1u);
  }

  // FlushAsync should upload block[2] (the partial block)
  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  {
    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(uploaded_indices.size(), 3u);
    std::sort(uploaded_indices.begin(), uploaded_indices.end());
    EXPECT_EQ(uploaded_indices[2], 2u);
  }
  EXPECT_TRUE(sw->IsFlushCompleted());
  EXPECT_EQ(sw->GetCommitSlice().id, 42u);
}

// UT-2: PrepareSliceId blocked via promise. First Write skips streaming.
//       After slice_id arrives, second Write compensates and uploads all.
TEST_F(SliceWriterStreamingTest, UT2_SliceId_DelayedArrival_CatchUp) {
  std::promise<void> proceed;
  auto proceed_future = proceed.get_future();

  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(Invoke([&](ContextSPtr, Ino, uint64_t* id) {
        proceed_future.wait();  // Block until test releases
        *id = 77;
        return Status::OK();
      }));

  std::vector<uint32_t> uploaded_indices;
  std::mutex mu;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lk(mu);
          uploaded_indices.push_back(HandleIndex(req.handle));
        }
        cb(Status::OK());
      }));

  auto sw = MakeStreamingWriter(0);
  // Do NOT WaitWriteBackgroundExecutorIdle — PrepareSliceId is blocked

  // Write 8MB = 2 full blocks. slice_id_==0, FlushUpTo skips.
  auto buf1 = MakeBuf(8 * 1024 * 1024);
  ASSERT_TRUE(Write(sw, buf1.data(), 8 * 1024 * 1024, 0).ok());

  {
    std::lock_guard<std::mutex> lk(mu);
    EXPECT_EQ(uploaded_indices.size(), 0u);  // No streaming happened
  }

  // Release PrepareSliceId
  proceed.set_value();
  WaitWriteBackgroundExecutorIdle();  // slice_id_ = 77

  // Write 4MB more. FlushUpTo(12MB) catches up: block[0](end=4<=12),
  // block[1](end=8<=12), block[2](end=12<=12) — all uploaded.
  auto buf2 = MakeBuf(4 * 1024 * 1024);
  ASSERT_TRUE(Write(sw, buf2.data(), 4 * 1024 * 1024, 8 * 1024 * 1024).ok());
  WaitCBExecutorIdle();

  {
    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(uploaded_indices.size(), 3u);
    std::sort(uploaded_indices.begin(), uploaded_indices.end());
    EXPECT_EQ(uploaded_indices[0], 0u);
    EXPECT_EQ(uploaded_indices[1], 1u);
    EXPECT_EQ(uploaded_indices[2], 2u);
  }

  // FlushAsync — no remaining blocks (all 12MB = 3 full blocks uploaded)
  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();
  EXPECT_TRUE(sw->IsFlushCompleted());
}

// UT-3: Second PutAsync returns error. FlushAsync callback receives error.
TEST_F(SliceWriterStreamingTest, UT3_UploadError_Propagation) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  std::atomic<int> put_count{0};
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq, StatusCallback cb) {
        int n = put_count.fetch_add(1);
        if (n == 1) {
          cb(Status::IoError("disk full"));
        } else {
          cb(Status::OK());
        }
      }));

  auto sw = MakeStreamingWriter(0);
  WaitWriteBackgroundExecutorIdle();

  // Write 8MB = 2 blocks. block[0] OK, block[1] fails.
  auto buf = MakeBuf(8 * 1024 * 1024);
  ASSERT_TRUE(Write(sw, buf.data(), 8 * 1024 * 1024, 0).ok());
  WaitCBExecutorIdle();

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_FALSE(s.ok());
    waiter.Done();
  });
  waiter.Wait();
}

// UT-5: Write 100KB (< block_size). No streaming upload during Write.
//       DoFlush handles everything.
TEST_F(SliceWriterStreamingTest, UT5_SmallFile_NoStreamingUpload) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  std::atomic<int> put_during_write{0};
  std::atomic<bool> flush_phase{false};
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq, StatusCallback cb) {
        if (!flush_phase.load()) put_during_write.fetch_add(1);
        cb(Status::OK());
      }));

  auto sw = MakeStreamingWriter(0);
  WaitWriteBackgroundExecutorIdle();

  auto buf = MakeBuf(100 * 1024);  // 100KB
  ASSERT_TRUE(Write(sw, buf.data(), 100 * 1024, 0).ok());
  WaitCBExecutorIdle();

  // No PutAsync during Write (len_ < block_size)
  EXPECT_EQ(put_during_write.load(), 0);

  flush_phase.store(true);
  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  EXPECT_TRUE(sw->IsFlushCompleted());
  EXPECT_EQ(sw->GetCommitSlice().id, 42u);
}

// UT-6: Four consecutive 4MB writes. Each Write triggers exactly one
//       streaming upload (one block at a time).
TEST_F(SliceWriterStreamingTest, UT6_MultipleWrites_StreamingOneByOne) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  std::atomic<int> put_count{0};
  std::vector<uint32_t> uploaded_indices;
  std::mutex mu;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lk(mu);
          uploaded_indices.push_back(HandleIndex(req.handle));
        }
        put_count.fetch_add(1);
        cb(Status::OK());
      }));

  auto sw = MakeStreamingWriter(0);
  WaitWriteBackgroundExecutorIdle();

  const int32_t kBSize = 4 * 1024 * 1024;
  for (int i = 0; i < 4; i++) {
    auto buf = MakeBuf(kBSize, 'A' + i);
    ASSERT_TRUE(Write(sw, buf.data(), kBSize, i * kBSize).ok());
    WaitCBExecutorIdle();
    // Each Write should trigger exactly one streaming upload
    EXPECT_EQ(put_count.load(), i + 1) << "After Write #" << i;
  }

  {
    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(uploaded_indices.size(), 4u);
    EXPECT_EQ(uploaded_indices[0], 0u);
    EXPECT_EQ(uploaded_indices[1], 1u);
    EXPECT_EQ(uploaded_indices[2], 2u);
    EXPECT_EQ(uploaded_indices[3], 3u);
  }

  // FlushAsync — no remaining blocks (4*4MB = 4 full blocks, no partial)
  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();
  EXPECT_TRUE(sw->IsFlushCompleted());
}

// UT-7: PrepareSliceId fails. Write skips streaming. DoFlush retries
//       NewSliceId synchronously and succeeds.
TEST_F(SliceWriterStreamingTest, UT7_SliceId_PreallocFail_SyncFallback) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(Return(Status::IoError("MDS unavailable")))  // PrepareSliceId
      .WillOnce(DoAll(SetArgPointee<2>(99u), Return(Status::OK())));  // DoFlush

  std::vector<uint32_t> uploaded_indices;
  std::mutex mu;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lk(mu);
          uploaded_indices.push_back(HandleIndex(req.handle));
        }
        cb(Status::OK());
      }));

  auto sw = MakeStreamingWriter(0);
  WaitWriteBackgroundExecutorIdle();  // PrepareSliceId fails,
                                      // alloc_failed_=true

  // Write 8MB = 2 blocks. FlushUpTo skips (alloc_failed).
  auto buf = MakeBuf(8 * 1024 * 1024);
  ASSERT_TRUE(Write(sw, buf.data(), 8 * 1024 * 1024, 0).ok());
  WaitCBExecutorIdle();

  {
    std::lock_guard<std::mutex> lk(mu);
    EXPECT_EQ(uploaded_indices.size(), 0u);  // No streaming upload
  }

  // FlushAsync → DoFlush retries NewSliceId synchronously → id=99
  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  {
    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(uploaded_indices.size(), 2u);
    std::sort(uploaded_indices.begin(), uploaded_indices.end());
    EXPECT_EQ(uploaded_indices[0], 0u);
    EXPECT_EQ(uploaded_indices[1], 1u);
  }
  EXPECT_TRUE(sw->IsFlushCompleted());
  EXPECT_EQ(sw->GetCommitSlice().id, 99u);
}

// UT-8: Single Write of 10MB triggers FlushUpTo uploading multiple blocks at
// once.
TEST_F(SliceWriterStreamingTest, UT8_SingleWrite_MultiBlockFlushUpTo) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  std::vector<uint32_t> uploaded_indices;
  std::mutex mu;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lk(mu);
          uploaded_indices.push_back(HandleIndex(req.handle));
        }
        cb(Status::OK());
      }));

  auto sw = MakeStreamingWriter(0);
  WaitWriteBackgroundExecutorIdle();

  // 10MB = 2 full blocks (4MB each) + 2MB partial
  auto buf = MakeBuf(10 * 1024 * 1024);
  ASSERT_TRUE(Write(sw, buf.data(), 10 * 1024 * 1024, 0).ok());
  WaitCBExecutorIdle();

  {
    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(uploaded_indices.size(), 2u);
    std::sort(uploaded_indices.begin(), uploaded_indices.end());
    EXPECT_EQ(uploaded_indices[0], 0u);
    EXPECT_EQ(uploaded_indices[1], 1u);
  }

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  {
    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(uploaded_indices.size(), 3u);  // block[2] residual
  }
}

// UT-9: Multiple OnBlockUploaded callbacks arrive concurrently.
//       Verifies inflight counting and error collection thread safety.
TEST_F(SliceWriterStreamingTest, UT9_ConcurrentCallbacks_ThreadSafe) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  std::mutex cbs_mu;
  std::vector<StatusCallback> held_cbs;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq, StatusCallback cb) {
        std::lock_guard<std::mutex> lk(cbs_mu);
        held_cbs.push_back(std::move(cb));
      }));

  auto sw = MakeStreamingWriter(0);
  WaitWriteBackgroundExecutorIdle();

  // 20MB = 4 full blocks + 4MB partial. FlushUpTo uploads block[0..3].
  auto buf = MakeBuf(20 * 1024 * 1024);
  ASSERT_TRUE(Write(sw, buf.data(), 20 * 1024 * 1024, 0).ok());

  // Wait for 4 PutAsync callbacks to be held
  while (true) {
    std::lock_guard<std::mutex> lk(cbs_mu);
    if (held_cbs.size() >= 4) break;
  }

  // Fire all 4 from concurrent threads
  std::vector<StatusCallback> to_fire;
  {
    std::lock_guard<std::mutex> lk(cbs_mu);
    to_fire.swap(held_cbs);
  }
  std::vector<std::thread> threads;
  for (auto& cb : to_fire) {
    threads.emplace_back([cb = std::move(cb)]() mutable { cb(Status::OK()); });
  }
  for (auto& t : threads) t.join();
  WaitCBExecutorIdle();

  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();
  EXPECT_TRUE(sw->IsFlushCompleted());
}

// UT-10: Write streams some blocks, DoFlush uploads the rest.
//        Verifies mixed streaming + DoFlush residual path.
TEST_F(SliceWriterStreamingTest, UT10_MixedStreamAndFlushResidual) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  std::atomic<int> put_during_write{0};
  std::atomic<int> put_during_flush{0};
  std::atomic<bool> flush_phase{false};
  std::vector<uint32_t> all_indices;
  std::mutex mu;

  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        if (flush_phase.load()) {
          put_during_flush.fetch_add(1);
        } else {
          put_during_write.fetch_add(1);
        }
        {
          std::lock_guard<std::mutex> lk(mu);
          all_indices.push_back(HandleIndex(req.handle));
        }
        cb(Status::OK());
      }));

  auto sw = MakeStreamingWriter(0);
  WaitWriteBackgroundExecutorIdle();

  // 6MB = 1 full block (4MB) + 2MB partial
  auto buf = MakeBuf(6 * 1024 * 1024);
  ASSERT_TRUE(Write(sw, buf.data(), 6 * 1024 * 1024, 0).ok());
  WaitCBExecutorIdle();

  // block[0] streamed during Write
  EXPECT_EQ(put_during_write.load(), 1);

  // block[1] (partial) uploaded by DoFlush
  flush_phase.store(true);
  test::AsyncWaiter waiter;
  waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    waiter.Done();
  });
  waiter.Wait();

  EXPECT_EQ(put_during_flush.load(), 1);
  {
    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(all_indices.size(), 2u);
    std::sort(all_indices.begin(), all_indices.end());
    EXPECT_EQ(all_indices[0], 0u);
    EXPECT_EQ(all_indices[1], 1u);
  }
  EXPECT_TRUE(sw->IsFlushCompleted());
}

// An error from a final upload must be propagated by the barrier when that
// upload removes the last inflight entry.
TEST_F(SliceWriterStreamingTest, UT12_WaitingAllLateErrorPropagates) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  std::mutex callback_mutex;
  StatusCallback held_callback;
  std::promise<void> submitted;
  auto submitted_future = submitted.get_future();
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillOnce(Invoke([&](ContextSPtr, PutReq, StatusCallback cb) {
        {
          std::lock_guard<std::mutex> lg(callback_mutex);
          held_callback = std::move(cb);
        }
        submitted.set_value();
      }));

  auto sw = MakeStreamingWriter(0);
  WaitWriteBackgroundExecutorIdle();

  auto buf = MakeBuf(100 * 1024);
  ASSERT_TRUE(Write(sw, buf.data(), buf.size(), 0).ok());

  test::AsyncWaiter flush_waiter;
  flush_waiter.Expect(1);
  std::atomic<int> flush_calls{0};
  sw->FlushAsync([&](Status s) {
    EXPECT_FALSE(s.ok());
    flush_calls.fetch_add(1);
    flush_waiter.Done();
  });
  ASSERT_EQ(submitted_future.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);

  StatusCallback cb;
  {
    std::lock_guard<std::mutex> lg(callback_mutex);
    cb = std::move(held_callback);
  }
  ASSERT_TRUE(static_cast<bool>(cb));
  cb(Status::IoError("late remaining upload failure"));
  flush_waiter.Wait(std::chrono::seconds(5));
  EXPECT_EQ(flush_calls.load(), 1);
}

TEST_F(SliceWriterStreamingTest,
       UT13_AbortedFlushDrainsAfterWriterAndFlushExecutorShutdown) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  std::mutex callbacks_mutex;
  std::map<uint32_t, StatusCallback> callbacks;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
        std::lock_guard<std::mutex> lock(callbacks_mutex);
        callbacks.emplace(HandleIndex(req.handle), std::move(cb));
      }));

  auto take_callback = [&](uint32_t index) {
    std::lock_guard<std::mutex> lock(callbacks_mutex);
    auto it = callbacks.find(index);
    EXPECT_NE(it, callbacks.end());
    if (it == callbacks.end()) return StatusCallback{};
    StatusCallback cb = std::move(it->second);
    callbacks.erase(it);
    return cb;
  };

  auto sw = MakeStreamingWriter(0);
  std::weak_ptr<SliceWriter> weak_writer = sw;
  WaitWriteBackgroundExecutorIdle();

  auto buf = MakeBuf(8 * 1024 * 1024);
  ASSERT_TRUE(Write(sw, buf.data(), buf.size(), 0).ok());

  StatusCallback failed = take_callback(0);
  ASSERT_TRUE(static_cast<bool>(failed));
  failed(Status::IoError("streaming failure"));
  WaitCBExecutorIdle();

  std::promise<Status> completion;
  auto result = completion.get_future();
  sw->FlushAsync([&](Status s) { completion.set_value(std::move(s)); });

  // Stop() joins the flush threads, so the DoFlush task -- the only async
  // holder of a SliceWriter reference -- is destroyed before the expiry check.
  // A drain task is not a barrier here: the pool has 2 threads, so it can
  // finish on the idle thread while DoFlush is still unwinding on the other.
  EXPECT_TRUE(flush_executor_->Stop());

  sw.reset();
  EXPECT_TRUE(weak_writer.expired());

  WaitCBExecutorIdle();
  EXPECT_EQ(std::future_status::timeout,
            result.wait_for(std::chrono::seconds(0)));
  StatusCallback late = take_callback(1);
  ASSERT_TRUE(static_cast<bool>(late));
  late(Status::OK());
  ASSERT_EQ(std::future_status::ready,
            result.wait_for(std::chrono::seconds(5)));
  EXPECT_TRUE(result.get().IsIoError());
}

// A sealed barrier must not retain SliceWriter while the storage callback is
// missing. Completion still honors the caller callback after the writer dies.
TEST_F(SliceWriterStreamingTest,
       UT14_MissingUploadCallbackDoesNotCreateWriterBarrierCycle) {
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  StatusCallback held_callback;
  std::promise<void> submitted;
  auto submitted_future = submitted.get_future();
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillOnce(Invoke([&](ContextSPtr, PutReq, StatusCallback cb) {
        held_callback = std::move(cb);
        submitted.set_value();
      }));

  auto sw = MakeStreamingWriter(0);
  std::weak_ptr<SliceWriter> weak_writer = sw;
  WaitWriteBackgroundExecutorIdle();
  auto buf = MakeBuf(100 * 1024);
  ASSERT_TRUE(Write(sw, buf.data(), buf.size(), 0).ok());

  test::AsyncWaiter callback_waiter;
  callback_waiter.Expect(1);
  sw->FlushAsync([&](Status s) {
    EXPECT_TRUE(s.ok());
    callback_waiter.Done();
  });
  ASSERT_EQ(submitted_future.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);

  // Stop() joins the flush threads, so the DoFlush task -- the only async
  // holder of a SliceWriter reference -- is destroyed before the expiry check
  // (see UT13; a drain task is not a barrier on the 2-thread pool).
  ASSERT_TRUE(flush_executor_->Stop());

  sw.reset();
  EXPECT_TRUE(weak_writer.expired());

  ASSERT_TRUE(static_cast<bool>(held_callback));
  held_callback(Status::OK());
  callback_waiter.Wait(std::chrono::seconds(5));
}

TEST_F(SliceWriterStreamingTest,
       UT15_DelayedPrepareSliceIdAfterFallbackAndWriterDestructionIsSafe) {
  std::promise<void> entered, resume;
  EXPECT_CALL(*mock_meta_system_, NewSliceId(_, _, _))
      .WillOnce(Invoke([&](ContextSPtr, Ino, uint64_t* id) {
        entered.set_value();
        resume.get_future().wait();
        *id = 77;
        return Status::OK();
      }))
      .WillOnce(DoAll(SetArgPointee<2>(42u), Return(Status::OK())));

  auto sw = MakeStreamingWriter();
  std::weak_ptr<SliceWriter> weak_writer = sw;
  SCOPED_CLEANUP({
    resume.set_value();
    WaitWriteBackgroundExecutorIdle();
  });
  ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(5)),
            std::future_status::ready);

  std::promise<Status> completed;
  sw->FlushAsync([&](Status s) { completed.set_value(std::move(s)); });
  ASSERT_TRUE(flush_executor_->Stop());
  WaitCBExecutorIdle();
  auto result = completed.get_future();
  ASSERT_EQ(result.wait_for(std::chrono::seconds(0)),
            std::future_status::ready);
  EXPECT_TRUE(result.get().ok());
  EXPECT_EQ(sw->GetCommitSlice().id, 42u);
  sw.reset();
  EXPECT_TRUE(weak_writer.expired());
}

TEST_F(SliceWriterStreamingTest,
       UT16_MakeFlushCompletionPreservesDeliveryDomainAndWeakExpiry) {
  using Domain = blockaccess::CallbackDomain;
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = true;
  const auto caller = std::this_thread::get_id();
  std::promise<std::thread::id> cb_worker;
  cb_executor_->Execute(
      [&] { cb_worker.set_value(std::this_thread::get_id()); });
  const auto cb_thread = cb_worker.get_future().get();
  ASSERT_NE(caller, cb_thread);

  for (const auto& [inline_completion, domain] :
       {std::make_pair(false, Domain::kNormalWorker),
        std::make_pair(true, Domain::kNormalWorker),
        std::make_pair(false, Domain::kPollerSensitive)}) {
    SCOPED_TRACE(testing::Message() << "inline=" << inline_completion
                                    << " domain=" << static_cast<int>(domain));
    FLAGS_vfs_inline_completion = inline_completion;
    ON_CALL(*mock_block_store_, GetCallbackDomain())
        .WillByDefault(Return(domain));
    auto sw = MakeStreamingWriter();
    WaitWriteBackgroundExecutorIdle();

    // An empty flush isolates the final delivery hop from upload dispatch.
    std::promise<std::thread::id> delivered;
    sw->FlushAsync(
        [&](Status s) {
          EXPECT_TRUE(s.ok());
          EXPECT_TRUE(sw->IsFlushCompleted());
          delivered.set_value(std::this_thread::get_id());
        },
        ExecHint::kInlineSubmit);
    WaitCBExecutorIdle();
    auto result = delivered.get_future();
    ASSERT_EQ(result.wait_for(std::chrono::seconds(0)),
              std::future_status::ready);
    EXPECT_EQ(result.get(),
              inline_completion || domain == Domain::kPollerSensitive
                  ? caller
                  : cb_thread);
  }
}

TEST_F(SliceWriterStreamingTest, InlineLateUploadDeliversAfterWriterExpiry) {
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = true;
  FLAGS_vfs_inline_completion = true;

  for (bool abort_flush : {false, true}) {
    SCOPED_TRACE(testing::Message() << "abort_flush=" << abort_flush);
    StatusCallback late;
    EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
        .Times(abort_flush ? 2 : 1)
        .WillRepeatedly(Invoke([&](ContextSPtr, PutReq req, StatusCallback cb) {
          if (abort_flush && HandleIndex(req.handle) == 0) {
            cb(Status::IoError("streaming failure"));
          } else {
            late = std::move(cb);
          }
        }));
    auto sw = MakeStreamingWriter();
    WaitWriteBackgroundExecutorIdle();
    auto buf = MakeBuf(abort_flush ? 2 * kBlockSize : kPageSize);
    ASSERT_TRUE(Write(sw, buf.data(), buf.size(), 0).ok());
    const auto caller = std::this_thread::get_id();
    std::promise<Status> completed;
    auto result = completed.get_future();
    sw->FlushAsync(
        [&](Status s) {
          EXPECT_EQ(std::this_thread::get_id(), caller);
          completed.set_value(std::move(s));
        },
        ExecHint::kInlineSubmit);

    std::weak_ptr<SliceWriter> weak_writer = sw;
    sw.reset();
    EXPECT_TRUE(weak_writer.expired());
    EXPECT_EQ(result.wait_for(std::chrono::seconds(0)),
              std::future_status::timeout);
    ASSERT_TRUE(late);
    late(Status::OK());
    ASSERT_EQ(result.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    Status status = result.get();
    EXPECT_TRUE(abort_flush ? status.IsIoError() : status.ok());
  }
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
