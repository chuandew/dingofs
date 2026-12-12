// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#include <fcntl.h>
#include <glog/logging.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <map>
#include <string_view>
#include <thread>

#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/cleanup_executor.h"
#include "client/vfs/common/completion_lane.h"
#include "client/vfs/data/reader/file_reader.h"
#include "client/vfs/data/writer/file_writer.h"
#include "client/vfs/vfs_impl.h"
#include "common/const.h"
#include "dingofs/error.pb.h"
#include "test/unit/client/vfs/test_base.h"

namespace dingofs::client::vfs {
using namespace std::chrono_literals;
using testing::_;
using testing::Return;

namespace {
class CopyMetaSystem : public test::MockMetaSystem {
 public:
  bool local_ids = false;
  std::atomic<uint64_t> next_id{1};
  bool TryNewSliceIdLocal(uint64_t* id) override {
    if (!local_ids) return false;
    *id = next_id.fetch_add(1);
    return true;
  }
  bool blocking = false;
  bool IsWriteSliceBlocking() const override { return blocking; }
  Status copy_status;
  MOCK_METHOD(bool, TryGetAttrLocal, (ContextSPtr, Ino, Attr*), (override));
  Status CopyFileRange(ContextSPtr, Ino, uint64_t, Ino, uint64_t, uint64_t len,
                       uint32_t, uint64_t* copied) override {
    *copied = copy_status.ok() ? len : 0;
    return copy_status;
  }
};
}  // namespace

class VFSAsyncFlushTest : public test::VFSTestBase {
 protected:
  VFSAsyncFlushTest() : VFSTestBase(std::make_unique<CopyMetaSystem>()) {}

  static constexpr Ino kIno = 401;
  void SetUp() override {
    lane_.Start();
    cleanup_.Start();
    ON_CALL(*mock_hub_, GetTraceManager()).WillByDefault(Return(&trace_));
    ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(&lane_));
    ON_CALL(*mock_hub_, GetCleanupExecutor()).WillByDefault(Return(&cleanup_));
    vfs_.reset(new VFSImpl(std::move(hub_uptr_), trace_));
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
    auto result = std::make_shared<std::promise<Status>>();
    auto future = result->get_future();
    submit([result](Status s) { result->set_value(std::move(s)); });
    if (future.wait_for(5s) != std::future_status::ready) {
      return Status::Timeout("VFS callback");
    }
    return future.get();
  }

  // A deadlocked lane cannot be joined in TearDown. Re-exec with a watchdog
  // so even a synchronous stall during submission fails only this test.
  void RunBounded(const std::function<void()>& scenario) {
    const auto style = ::testing::FLAGS_gtest_death_test_style;
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_EXIT(
        {
          alarm(20);
          scenario();
          TearDown();
          testing::Mock::VerifyAndClearExpectations(mock_meta_system_);
          testing::Mock::VerifyAndClearExpectations(mock_block_store_);
          _exit(HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
    ::testing::FLAGS_gtest_death_test_style = style;
  }

  bool ReaderClosing(FileReader* reader) { return reader->closing_.load(); }

  FileWriter* Writer(uint64_t fh) {
    return handle_manager_->FindHandlerGuard(fh)->resources.writer;
  }

  bool GateClosed(FileWriter* writer) {
    return writer->gate_state_.load() & FileWriter::kGateExclusiveBit;
  }

  // Reproduce the interval between the last active writer's decrement and
  // MaybeDispatchNextExclusive. A contending Write now performs the dispatch.
  void PauseLastTicketDispatch(FileWriter::WriteTicket ticket) {
    auto* writer = ticket.release();
    ASSERT_EQ(writer->gate_state_.fetch_sub(1),
              FileWriter::kGateExclusiveBit + 1);
  }

  size_t GateWaiters(FileWriter* writer) {
    std::lock_guard<std::mutex> lock(writer->gate_mutex_);
    return writer->gate_waiters_.size();
  }

  ChunkWriter* GetChunkWriter(FileWriter* writer, int64_t index) {
    std::lock_guard<std::mutex> lock(writer->mutex_);
    return writer->chunk_writers_.at(index);
  }

  enum class Writeback { kFlush, kFsync, kRelease };
  void CheckReadOffload(int dirty_lookups, bool stop_offload = false);
  void CheckFailedWriteback(Writeback op);
  void CheckDistinctDrainFailure(bool sync, bool release);

  bool DrainingAbortedChunks(FileWriter* writer) {
    std::lock_guard<std::mutex> lock(writer->mutex_);
    return GateClosed(writer) && !writer->GetStatus().ok() &&
           writer->inflight_flushes_ != 0;
  }

  void CheckFlushedGeneration(FileWriter* writer) {
    std::lock_guard<std::mutex> lock(writer->mutex_);
    EXPECT_GT(writer->write_generation_, 0u);
    EXPECT_EQ(writer->write_generation_, writer->flushed_generation_);
  }

  uint64_t SizeEpoch(uint64_t fh) {
    auto handle = handle_manager_->FindHandlerGuard(fh);
    return handle->resources.reader->size_invalidate_epoch_.load();
  }

  bool HasExclusiveBarrier() {
    return vfs_->write_barrier_.shards_[kIno & 63].state.load() ==
           InodeWriteBarrier::kExclusiveFlag;
  }

  uint64_t ReaderEpoch(uint64_t fh) {
    auto handle = handle_manager_->FindHandlerGuard(fh);
    auto* reader = handle->resources.reader;
    std::lock_guard<std::mutex> lock(reader->mutex_);
    return reader->invalidate_epoch_;
  }

  // Pause the real write in metadata, then in the reader's invalidation lock.
  // Observe the exclusive claimant before letting either phase advance.
  void CheckWriteOrdering(std::function<void(uint64_t)> mutate) {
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
    auto exclusive = std::async(std::launch::async, mutate, fh);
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

TEST_F(VFSAsyncFlushTest, StatsFsyncSkipsMetadataForBothModes) {
  uint64_t fh = 0;
  ASSERT_TRUE(vfs_->Open(ctx_, kStatsIno, O_RDONLY, &fh, nullptr).ok());
  EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
  EXPECT_CALL(*mock_meta_system_, TryFlushLocal).Times(0);
  EXPECT_CALL(*mock_hub_, GetBlockingLane()).Times(0);
  for (int datasync : {0, 1}) {
    EXPECT_TRUE(vfs_->Fsync(ctx_, kStatsIno, datasync, fh).ok());
    EXPECT_TRUE(Await([&](auto cb) {
                  vfs_->FsyncAsync(ctx_, kStatsIno, datasync, fh, cb);
                }).ok());
  }
  EXPECT_TRUE(vfs_->Release(ctx_, kStatsIno, fh).ok());
}

TEST_F(VFSAsyncFlushTest, FlushByInoAndDirtyCheckRespectWriterLifecycle) {
  RunBounded([&] {
    const auto fh = Open(O_WRONLY);
    Write(fh);
    EXPECT_TRUE(writer_table_->HasDirtyWriter(kIno));
    EXPECT_CALL(*mock_meta_system_, WriteSlice).Times(1);
    ASSERT_TRUE(handle_manager_->FlushByIno(kIno).ok());
    EXPECT_FALSE(writer_table_->HasDirtyWriter(kIno));
    ASSERT_TRUE(handle_manager_->FlushByIno(kIno).ok());
    Writer(fh)->SetStatusIfBroken(Status::IoError("writer failed"));
    EXPECT_TRUE(writer_table_->HasDirtyWriter(kIno));
    writer_table_->Stop();
    EXPECT_FALSE(writer_table_->HasDirtyWriter(kIno));
    EXPECT_EQ(writer_table_->PeekWriter(kIno), nullptr);
  });
}

TEST_F(VFSAsyncFlushTest, FlushByInoReturnsStickyErrorWithoutDirtyChunks) {
  const auto fh = Open(O_WRONLY);
  auto* writer = Writer(fh);
  ASSERT_TRUE(writer->TryFastCleanCheck());
  const auto error = Status::IoError("background failure");
  writer->SetStatusIfBroken(error);
  ASSERT_TRUE(writer->Flush().ok());
  EXPECT_EQ(handle_manager_->FlushByIno(kIno).ToString(), error.ToString());
}

TEST_F(VFSAsyncFlushTest, ReadyReadWithCleanWriterDoesNotArmInterrupt) {
  auto fh = Open(O_RDWR);
  auto& meta = static_cast<CopyMetaSystem&>(*mock_meta_system_);
  EXPECT_CALL(meta, TryGetAttrLocal(_, kIno, _))
      .Times(2)
      .WillRepeatedly([](auto, auto, Attr* attr) {
        attr->length = 4096;
        return true;
      });
  DataBuffer first, hit;
  uint64_t bytes = 0;
  ASSERT_TRUE(vfs_->Read(ctx_, kIno, &first, 4096, 0, fh, &bytes).ok());
  ASSERT_EQ(bytes, 4096u);
  std::promise<Status> reply;
  auto result = reply.get_future();
  vfs_->ReadAsync(
      ctx_, kIno, &hit, 4096, 0, fh, nullptr,
      [&](Status s, uint64_t n) {
        EXPECT_EQ(n, 4096u);
        reply.set_value(std::move(s));
      },
      [](auto) { ADD_FAILURE() << "unexpected interrupt registration"; });
  EXPECT_EQ(result.wait_for(0s), std::future_status::ready);
  EXPECT_TRUE(result.get().ok());
}

TEST_F(VFSAsyncFlushTest, ReadArmsInterruptBeforeDirtyWriterFlush) {
  auto fh = Open(O_RDWR);
  Write(fh);
  std::atomic<bool> cancelled{false};
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](auto, auto, StatusCallback cb) {
        EXPECT_TRUE(cancelled.load());
        cb(Status::OK());
      });
  EXPECT_CALL(*mock_meta_system_, GetAttr).Times(0);
  DataBuffer out;
  auto status = Await([&](auto cb) {
    vfs_->ReadAsync(
        ctx_, kIno, &out, 1, 0, fh, &cancelled,
        [cb](Status s, uint64_t bytes) {
          EXPECT_EQ(bytes, 0u);
          cb(std::move(s));
        },
        [&](PostReadInterrupt post) {
          EXPECT_FALSE(post);
          cancelled = true;
        });
  });
  EXPECT_TRUE(status.IsAbort());
}

void VFSAsyncFlushTest::CheckReadOffload(int dirty_lookups, bool stop_offload) {
  gflags::FlagSaver flags;
  FLAGS_vfs_inline_submit = true;
  FLAGS_vfs_inline_completion = true;
  CompletionLane completion(2);
  completion.Start();
  ON_CALL(*mock_hub_, GetCompletionLane()).WillByDefault(Return(&completion));
  // Without metadata hops an inline read would issue GET on the PUT thread.
  ON_CALL(*mock_hub_, GetBlockingLane()).WillByDefault(Return(nullptr));
  auto& meta = static_cast<CopyMetaSystem&>(*mock_meta_system_);
  meta.local_ids = true;
  const auto fh = Open(O_RDWR);
  if (!dirty_lookups) Write(fh);
  const int uploads = std::max(1, dirty_lookups);
  std::vector<std::promise<StatusCallback>> puts(uploads);
  std::atomic<int> index{0};
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .Times(uploads)
      .WillRepeatedly([&](auto, auto, StatusCallback cb) {
        puts[index++].set_value(std::move(cb));
      });
  EXPECT_CALL(*mock_block_store_, MayHoldThrottleInCallback())
      .Times(uploads)
      .WillRepeatedly(Return(true));
  int lookups = 0;
  EXPECT_CALL(meta, TryGetAttrLocal(_, kIno, _))
      .Times(dirty_lookups + (stop_offload ? 0 : 1))
      .WillRepeatedly([&](auto, auto, Attr* attr) {
        if (!dirty_lookups || lookups > 0)
          EXPECT_TRUE(completion.IsOnShard(kIno));
        if (lookups++ < dirty_lookups) {
          Write(fh);
        } else {
          EXPECT_EQ(GateClosed(Writer(fh)), dirty_lookups == 3);
        }
        attr->length = 1;
        return true;
      });
  EXPECT_CALL(meta, ReadSlice)
      .Times(stop_offload ? 0 : 1)
      .WillRepeatedly([](auto, auto, auto, auto, std::vector<Slice>* slices,
                         uint64_t& version) {
        version = 0;
        slices->push_back({1, 1, 0, 1, 0});
        return Status::OK();
      });
  std::promise<void> put_returned;
  auto released = put_returned.get_future();
  const auto put_thread = std::this_thread::get_id();
  EXPECT_CALL(*mock_block_store_, RangeAsync)
      .Times(stop_offload ? 0 : 1)
      .WillRepeatedly([&](auto, RangeReq req, StatusCallback cb) {
        EXPECT_TRUE(completion.IsOnShard(kIno));
        EXPECT_NE(std::this_thread::get_id(), put_thread);
        EXPECT_EQ(released.wait_for(5s), std::future_status::ready);
        *req.dst.data() = 'x';
        cb(Status::OK());
      });
  DataBuffer out;
  std::promise<Status> reply;
  auto result = reply.get_future();
  vfs_->ReadAsync(ctx_, kIno, &out, 1, 0, fh, nullptr,
                  [&](Status s, uint64_t bytes) {
                    EXPECT_EQ(bytes, stop_offload ? 0u : 1u);
                    reply.set_value(std::move(s));
                  });
  for (auto& put : puts) {
    auto pending = put.get_future();
    ASSERT_EQ(pending.wait_for(5s), std::future_status::ready);
    if (stop_offload && &put == &puts.back()) {
      completion.Stop();
      read_executor_->Stop();
    }
    pending.get()(Status::OK());
  }
  put_returned.set_value();
  ASSERT_EQ(result.wait_for(5s), std::future_status::ready);
  auto status = result.get();
  EXPECT_TRUE(stop_offload ? status.IsAbort() : status.ok());
  EXPECT_FALSE(GateClosed(Writer(fh)));
  completion.Stop();
}

TEST_F(VFSAsyncFlushTest, DirtyReadFromPutCallbackOffloadsBeforeGet) {
  CheckReadOffload(0);
}

TEST_F(VFSAsyncFlushTest, SecondaryFlushOffloadsBeforeGet) {
  CheckReadOffload(1);
}

TEST_F(VFSAsyncFlushTest, ExclusiveSnapshotFlushOffloadsBeforeGet) {
  CheckReadOffload(3);
}

TEST_F(VFSAsyncFlushTest, StoppedOffloadReleasesExclusiveReadSnapshot) {
  CheckReadOffload(3, true);
}

TEST_F(VFSAsyncFlushTest, WritableLocalFlushBypassesBlockingLane) {
  const auto fh = Open(O_RDWR);
  EXPECT_CALL(*mock_meta_system_, TryFlushLocal(_, kIno, fh, _))
      .WillOnce([](auto, auto, auto, Status* out) {
        *out = Status::OK();
        return true;
      });
  EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
  EXPECT_CALL(*mock_hub_, GetBlockingLane()).Times(0);
  bool done = false;
  vfs_->FlushAsync(ctx_, kIno, fh, [&](Status s) {
    EXPECT_TRUE(s.ok());
    done = true;
  });
  EXPECT_TRUE(done);
}

TEST_F(VFSAsyncFlushTest, WritableFlushAndCloseReuseBlockingWorker) {
  const auto fh = Open(O_RDWR);
  EXPECT_CALL(*mock_meta_system_, TryFlushLocal).WillOnce(Return(false));
  EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, fh)).Times(1);
  EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _))
      .WillOnce(testing::DoAll(testing::SetArgPointee<3>(false),
                               Return(Status::OK())));
  EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh)).Times(1);
  std::promise<void> flushed, closed, checked;
  ASSERT_TRUE(lane_.PostPostCommit([&] {
    vfs_->FlushAsync(ctx_, kIno, fh, [&](Status s) {
      EXPECT_TRUE(s.ok());
      flushed.set_value();
    });
    EXPECT_EQ(flushed.get_future().wait_for(0s), std::future_status::ready);
    vfs_->ReleaseAsync(ctx_, kIno, fh, [&](Status s) {
      EXPECT_TRUE(s.ok());
      closed.set_value();
    });
    EXPECT_EQ(closed.get_future().wait_for(0s), std::future_status::ready);
    checked.set_value();
  }));
  EXPECT_EQ(checked.get_future().wait_for(5s), std::future_status::ready);
  lane_.Stop();
}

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

TEST_F(VFSAsyncFlushTest, WritableMetadataCommitHoldsOnlyWriterGate) {
  for (const std::string op : {"fsync", "flush", "fsync_async", "flush_async",
                               "release", "release_async"}) {
    SCOPED_TRACE(op);
    const auto fh = Open(O_RDWR);
    Write(fh);
    auto* writer = Writer(fh);
    auto commit = [&](auto&&...) {
      EXPECT_TRUE(GateClosed(writer));
      EXPECT_FALSE(HasExclusiveBarrier());
      return Status::OK();
    };
    const bool closing = op == "release" || op == "release_async";
    if (op == "release_async") {
      EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _))
          .WillOnce([&](auto&&...) {
            EXPECT_TRUE(GateClosed(writer));
            EXPECT_FALSE(HasExclusiveBarrier());
            return Status::OK();
          });
    }
    if (closing) {
      EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh)).WillOnce(commit);
    } else {
      EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, fh)).WillOnce(commit);
    }
    if (op == "fsync") {
      EXPECT_TRUE(vfs_->Fsync(ctx_, kIno, 0, fh).ok());
    } else if (op == "flush") {
      EXPECT_TRUE(vfs_->Flush(ctx_, kIno, fh).ok());
    } else if (op == "release") {
      EXPECT_TRUE(vfs_->Release(ctx_, kIno, fh).ok());
    } else {
      EXPECT_TRUE(Await([&](auto cb) {
                    if (op == "fsync_async")
                      return vfs_->FsyncAsync(ctx_, kIno, 0, fh, cb);
                    if (op == "flush_async")
                      return vfs_->FlushAsync(ctx_, kIno, fh, cb);
                    vfs_->ReleaseAsync(ctx_, kIno, fh, cb);
                  }).ok());
    }
    EXPECT_FALSE(HasExclusiveBarrier());
    if (!closing) handle_manager_->ReleaseHandler(fh);
  }
}

TEST_F(VFSAsyncFlushTest, QueuedMetadataRechecksSharedWriterAfterFailedFlush) {
  EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
  for (const std::string op : {"flush", "fsync", "release"}) {
    SCOPED_TRACE(op);
    const auto a = Open(O_RDWR);
    const auto b = Open(O_RDWR);
    // Queue A behind a gate owner while B reports a writeback failure.
    auto* writer = Writer(b);
    auto gate = writer->AcquireMetaExclusive();
    std::promise<Status> result;
    auto cb = [&](Status s) { result.set_value(s); };
    if (op == "release") {
      EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, a, _)).Times(0);
      testing::InSequence order;
      EXPECT_CALL(*mock_meta_system_, RollbackFile(_, kIno, a))
          .WillOnce(Return(Status::OK()));
      EXPECT_CALL(*mock_meta_system_, Close(_, kIno, a))
          .WillOnce(Return(Status::Internal("close")));
      vfs_->ReleaseAsync(ctx_, kIno, a, cb);
    } else if (op == "fsync") {
      vfs_->FsyncAsync(ctx_, kIno, 0, a, cb);
    } else {
      vfs_->FlushAsync(ctx_, kIno, a, cb);
    }
    writer->SetStatusIfBroken(Status::IoError("writeback"));
    auto done = result.get_future();
    EXPECT_EQ(done.wait_for(0s), std::future_status::timeout);
    gate.reset();
    ASSERT_EQ(done.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(done.get().IsIoError());
    if (op != "release") handle_manager_->ReleaseHandler(a);
    handle_manager_->ReleaseHandler(b);
    ASSERT_EQ(writer_table_->Size(), 0u);
  }
}

TEST_F(VFSAsyncFlushTest,
       MetaFlushAbortsDrainsAndRollsBackPreExistingBackgroundFailure) {
  RunBounded([&] {
    gflags::FlagSaver flags;
    FLAGS_vfs_inline_completion = false;
    static_cast<CopyMetaSystem&>(*mock_meta_system_).local_ids = true;
    EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
    EXPECT_CALL(*mock_meta_system_, WriteSlice(_, kIno, 1, _, _)).Times(0);
    EXPECT_CALL(*mock_meta_system_, WriteSlice(_, kIno, 2, _, _)).Times(0);
    for (bool async : {false, true}) {
      for (const std::string op : {"flush", "fsync", "datasync"}) {
        SCOPED_TRACE(async);
        SCOPED_TRACE(op);
        const auto fh = Open(O_RDWR);
        auto* writer = Writer(fh);
        Write(fh);
        // Hold only chunk 0's successful callback. Later background flushes
        // can finish on the normal callback executor before VFS sees success.
        std::promise<void> committed, resume;
        auto proceed = resume.get_future();
        ASSERT_TRUE(read_cleanup_executor_->Execute([&] {
          EXPECT_EQ(proceed.wait_for(5s), std::future_status::ready);
        }));
        testing::Expectation committed_slice =
            EXPECT_CALL(*mock_meta_system_, WriteSlice(_, kIno, 0, _, _))
                .WillOnce(Return(Status::OK()));
        EXPECT_CALL(*mock_hub_, GetCBExecutor())
            .After(committed_slice)
            .WillOnce([&] {
              committed.set_value();
              return read_cleanup_executor_.get();
            })
            .RetiresOnSaturation();
        std::promise<StatusCallback> failed, sibling;
        const auto error = Status::IoError("background upload");
        EXPECT_CALL(*mock_block_store_, PutAsync)
            .WillOnce([](auto, auto, StatusCallback cb) { cb(Status::OK()); })
            .WillOnce([&](auto, auto, StatusCallback cb) {
              failed.set_value(std::move(cb));
            })
            .WillOnce([&](auto, auto, StatusCallback cb) {
              sibling.set_value(std::move(cb));
            });
        std::atomic<bool> drained{false}, rolled_back{false};
        EXPECT_CALL(*mock_meta_system_, RollbackFile(_, kIno, fh))
            .WillOnce([&](auto&&...) {
              EXPECT_TRUE(GateClosed(writer));
              EXPECT_TRUE(drained.load());
              EXPECT_FALSE(DrainingAbortedChunks(writer));
              rolled_back = true;
              return Status::OK();
            });

        auto done = std::async(std::launch::async, [&] {
          auto ctx = std::make_shared<Context>("foreground");
          const int datasync = op == "datasync";
          if (!async) {
            return op == "flush" ? vfs_->Flush(ctx, kIno, fh)
                                 : vfs_->Fsync(ctx, kIno, datasync, fh);
          }
          return Await([&](StatusCallback cb) {
            if (op == "flush") return vfs_->FlushAsync(ctx, kIno, fh, cb);
            vfs_->FsyncAsync(ctx, kIno, datasync, fh, cb);
          });
        });
        ASSERT_EQ(committed.get_future().wait_for(5s),
                  std::future_status::ready);
        uint64_t written = 0;
        const uint64_t chunk_size = mock_hub_->GetChunkSize();
        ASSERT_TRUE(
            vfs_->Write(ctx_, kIno, "y", 1, chunk_size, fh, &written).ok());
        std::promise<Status> background;
        writer->FlushDirtyAsync([&](Status s) { background.set_value(s); });
        auto failure = failed.get_future();
        ASSERT_EQ(failure.wait_for(5s), std::future_status::ready);
        // The background snapshot excludes chunk 2. Keep its upload in
        // flight while the foreground flush observes the sticky error.
        ASSERT_TRUE(
            vfs_->Write(ctx_, kIno, "z", 1, 2 * chunk_size, fh, &written).ok());
        GetChunkWriter(writer, 2)->TriggerFlush();
        auto upload = sibling.get_future();
        ASSERT_EQ(upload.wait_for(5s), std::future_status::ready);
        failure.get()(error);
        EXPECT_TRUE(background.get_future().get().IsIoError());
        EXPECT_TRUE(writer->GetStatus().IsIoError());
        resume.set_value();
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!DrainingAbortedChunks(writer) &&
               done.wait_for(0s) != std::future_status::ready &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::yield();
        }
        EXPECT_TRUE(DrainingAbortedChunks(writer));
        EXPECT_FALSE(rolled_back.load());
        EXPECT_EQ(done.wait_for(0s), std::future_status::timeout);
        drained = true;
        upload.get()(Status::OK());
        ASSERT_EQ(done.wait_for(5s), std::future_status::ready);
        EXPECT_EQ(done.get().ToString(), error.ToString());
        EXPECT_TRUE(rolled_back.load());
        handle_manager_->ReleaseHandler(fh);
      }
    }
  });
}

void VFSAsyncFlushTest::CheckDistinctDrainFailure(bool sync, bool release) {
  struct DrainWarning : google::LogSink {
    void send(google::LogSeverity severity, const char*, const char*, int,
              const google::LogMessageTime&, const char* data,
              size_t size) override {
      const std::string_view message(data, size);
      if (severity == google::GLOG_WARNING &&
          message.find("drain flush failed") != std::string_view::npos &&
          message.find("chunk writer stopped") != std::string_view::npos) {
        ++count;
      }
    }
    std::atomic<int> count{0};
  } sink;
  const auto fh = Open(O_RDWR);
  auto* writer = Writer(fh);
  Write(fh);
  const auto error = Status::IoError("late upload");
  auto fail = [&] {
    GetChunkWriter(writer, 0)->Stop();
    writer->SetStatusIfBroken(error);
  };
  if (release) {
    ASSERT_TRUE(writer->Flush().ok());
    EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh)).Times(1);
  } else {
    EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, fh))
        .WillOnce([&](auto&&...) {
          fail();
          return Status::OK();
        });
  }
  EXPECT_CALL(*mock_meta_system_, RollbackFile(_, kIno, fh)).Times(1);
  google::AddLogSink(&sink);
  Status status;
  if (sync) {
    status = vfs_->Flush(ctx_, kIno, fh);
  } else if (release) {
    status = Await([&](auto cb) {
      auto gate = writer->AcquireMetaExclusive();
      vfs_->ReleaseAsync(ctx_, kIno, fh, cb);
      EXPECT_EQ(GateWaiters(writer), 1u);
      fail();
    });
  } else {
    status = Await([&](auto cb) { vfs_->FlushAsync(ctx_, kIno, fh, cb); });
  }
  google::RemoveLogSink(&sink);
  EXPECT_EQ(status.ToString(), error.ToString());
  EXPECT_EQ(sink.count.load(), 1);
}

TEST_F(VFSAsyncFlushTest, DistinctDrainFailureLogsAndPreservesFirstError) {
  CheckDistinctDrainFailure(/*sync=*/false, /*release=*/false);
}

TEST_F(VFSAsyncFlushTest, SyncFlushLogsDistinctDrainFailure) {
  CheckDistinctDrainFailure(/*sync=*/true, /*release=*/false);
}

TEST_F(VFSAsyncFlushTest, ReleaseAsyncLogsDistinctDrainFailure) {
  CheckDistinctDrainFailure(/*sync=*/false, /*release=*/true);
}

TEST_F(VFSAsyncFlushTest, QueuedFlushDrainsNewWriteBeforeMetadata) {
  const auto a = Open(O_RDWR);
  const auto b = Open(O_RDWR);
  Write(a);
  testing::InSequence order;
  EXPECT_CALL(*mock_meta_system_, WriteSlice(_, kIno, _, _, _))
      .WillOnce([&](auto&&...) {
        Write(b);
        return Status::OK();
      })
      .WillOnce([&](auto&&...) {
        EXPECT_TRUE(GateClosed(Writer(b)));
        return Status::IoError("second drain");
      });
  EXPECT_CALL(*mock_meta_system_, RollbackFile(_, kIno, a))
      .WillOnce([&](auto&&...) {
        EXPECT_TRUE(GateClosed(Writer(b)));
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
  std::promise<Status> result;
  auto done = result.get_future();
  vfs_->FlushAsync(ctx_, kIno, a, [&](Status s) { result.set_value(s); });
  ASSERT_EQ(done.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(done.get().IsIoError());
  EXPECT_FALSE(GateClosed(Writer(b)));
}

TEST_F(VFSAsyncFlushTest,
       FlushFsyncReleaseAsyncNoDeadlockOnSingleThreadBlockingLane) {
  RunBounded([&] {
    gflags::FlagSaver flags;
    FLAGS_vfs_inline_completion = true;
    FLAGS_vfs_inline_submit = true;
    static_cast<CopyMetaSystem&>(*mock_meta_system_).blocking = true;
    const auto sibling = Open(O_RDWR);
    for (const std::string op : {"flush", "fsync", "release"}) {
      SCOPED_TRACE(op);
      const auto fh = Open(O_RDWR);
      Write(fh);
      std::promise<StatusCallback> first, second;
      EXPECT_CALL(*mock_block_store_, PutAsync)
          .WillOnce([&](auto, auto, StatusCallback cb) {
            first.set_value(std::move(cb));
          })
          .WillOnce([&](auto, auto, StatusCallback cb) {
            second.set_value(std::move(cb));
          });
      EXPECT_CALL(*mock_meta_system_, WriteSlice)
          .Times(2)
          .WillRepeatedly([&](auto&&...) {
            EXPECT_TRUE(lane_.IsOnBlockingLane());
            return Status::OK();
          });
      if (op == "release") {
        EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _))
            .WillOnce(Return(Status::OK()));
        EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh)).Times(1);
      } else {
        EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, fh)).Times(1);
      }
      std::promise<Status> result;
      auto done = result.get_future();
      auto cb = [&](Status s) { result.set_value(s); };
      if (op == "flush") {
        vfs_->FlushAsync(ctx_, kIno, fh, cb);
      } else if (op == "fsync") {
        vfs_->FsyncAsync(ctx_, kIno, 0, fh, cb);
      } else {
        vfs_->ReleaseAsync(ctx_, kIno, fh, cb);
      }

      // Complete both uploads off the lane. The first commit runs on the
      // sole worker and must return so the second commit can use it too.
      auto upload = first.get_future();
      ASSERT_EQ(upload.wait_for(5s), std::future_status::ready);
      Write(sibling);
      std::thread complete(upload.get(), Status::OK());
      complete.join();
      upload = second.get_future();
      ASSERT_EQ(upload.wait_for(5s), std::future_status::ready);
      EXPECT_TRUE(GateClosed(Writer(sibling)));
      upload.get()(Status::OK());
      ASSERT_EQ(done.wait_for(5s), std::future_status::ready);
      EXPECT_TRUE(done.get().ok());
      EXPECT_FALSE(GateClosed(Writer(sibling)));
      if (op != "release") handle_manager_->ReleaseHandler(fh);
    }
  });
}

TEST_F(VFSAsyncFlushTest,
       ReleaseAndFlushAsyncNoCrashOnStoppedBlockingLaneInCommitCallback) {
  RunBounded([&] {
    gflags::FlagSaver flags;
    FLAGS_vfs_inline_completion = true;
    FLAGS_vfs_inline_submit = true;
    // Cached slice IDs let the upload run even after I/O admission stops.
    static_cast<CopyMetaSystem&>(*mock_meta_system_).local_ids = true;
    lane_.Stop();
    const auto sibling = Open(O_RDWR);
    for (bool release : {false, true}) {
      const auto fh = Open(O_RDWR);
      Write(fh);
      std::promise<Status> queued, result;
      EXPECT_CALL(*mock_meta_system_, WriteSlice)
          .WillOnce([&](auto&&...) {
            // Queue an already-completed empty batch behind the fake header
            // before dirtying the writer again. This forces has_more.
            vfs_->FsyncAsync(ctx_, kIno, 1, sibling,
                             [&](Status s) { queued.set_value(s); });
            Write(sibling);
            return Status::OK();
          })
          .WillOnce(Return(Status::OK()));
      auto done = result.get_future();
      auto cb = [&](Status s) { result.set_value(s); };
      if (release) {
        EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _))
            .WillOnce(Return(Status::OK()));
        EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh)).Times(1);
        vfs_->ReleaseAsync(ctx_, kIno, fh, cb);
      } else {
        vfs_->FlushAsync(ctx_, kIno, fh, cb);
      }
      ASSERT_EQ(done.wait_for(5s), std::future_status::ready);
      auto status = done.get();
      EXPECT_TRUE(release ? status.ok() : status.IsAbort());
      auto drained = queued.get_future();
      ASSERT_EQ(drained.wait_for(5s), std::future_status::ready);
      EXPECT_TRUE(drained.get().ok());
      EXPECT_FALSE(GateClosed(Writer(sibling)));
    }
  });
}

TEST_F(VFSAsyncFlushTest, SingleLaneCompletionSubmitsAsyncFlushThenWrites) {
  RunBounded([&] {
    gflags::FlagSaver flags;
    FLAGS_vfs_inline_completion = true;
    const auto a = Open(O_RDWR);
    const auto b = Open(O_RDWR);
    auto* writer = Writer(a);
    ASSERT_EQ(writer, Writer(b));
    for (bool blocking : {false, true}) {
      SCOPED_TRACE(blocking);
      static_cast<CopyMetaSystem&>(*mock_meta_system_).blocking = blocking;
      EXPECT_CALL(*mock_meta_system_, WriteSlice).WillOnce([&](auto&&...) {
        if (blocking) {
          EXPECT_TRUE(lane_.IsOnBlockingLane());
        }
        return Status::OK();
      });
      std::promise<Status> second;
      auto done = second.get_future();
      auto first = Await([&](auto cb) {
        vfs_->FlushAsync(ctx_, kIno, a, [&, cb](Status status) {
          EXPECT_TRUE(lane_.IsOnBlockingLane());
          vfs_->FlushAsync(std::make_shared<Context>("second"), kIno, b,
                           [&](Status s) { second.set_value(s); });
          EXPECT_FALSE(GateClosed(writer));
          EXPECT_EQ(GateWaiters(writer), 1u);
          Write(a);
          cb(status);
        });
      });
      ASSERT_TRUE(first.ok());
      ASSERT_EQ(done.wait_for(5s), std::future_status::ready);
      EXPECT_TRUE(done.get().ok());
      EXPECT_FALSE(GateClosed(writer));
      EXPECT_EQ(GateWaiters(writer), 0u);
    }
  });
}

TEST_F(VFSAsyncFlushTest, SingleLaneCompletionCanWriteAndFlushAheadOfWaiter) {
  RunBounded([&] {
    const auto a = Open(O_RDWR);
    const auto b = Open(O_RDWR);
    auto* writer = Writer(a);
    ASSERT_EQ(writer, Writer(b));
    std::promise<void> entered, submitted;
    auto resume = submitted.get_future();
    std::promise<Status> first, second, nested;
    auto done_a = first.get_future();
    auto done_b = second.get_future();
    auto done_nested = nested.get_future();
    vfs_->FlushAsync(ctx_, kIno, a, [&](Status s) {
      EXPECT_TRUE(lane_.IsOnBlockingLane());
      entered.set_value();
      EXPECT_EQ(resume.wait_for(5s), std::future_status::ready);
      EXPECT_FALSE(GateClosed(writer));
      EXPECT_EQ(GateWaiters(writer), 1u);
      Write(a);
      auto guard = writer->AcquireMetaExclusive();
      EXPECT_TRUE(guard);
      guard.reset();
      vfs_->FlushAsync(std::make_shared<Context>("nested"), kIno, a,
                       [&](Status result) { nested.set_value(result); });
      first.set_value(s);
    });

    ASSERT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
    vfs_->FlushAsync(std::make_shared<Context>("second"), kIno, b,
                     [&](Status s) { second.set_value(s); });
    submitted.set_value();
    ASSERT_EQ(done_a.wait_for(5s), std::future_status::ready);
    ASSERT_EQ(done_b.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(done_a.get().ok());
    EXPECT_TRUE(done_b.get().ok());
    ASSERT_EQ(done_nested.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(done_nested.get().ok());
    Write(b);
    EXPECT_TRUE(vfs_->Flush(ctx_, kIno, b).ok());
  });
}

TEST_F(VFSAsyncFlushTest, CompletionRunsBeforeQueuedBlockingFlush) {
  const auto fh = Open(O_RDWR);
  auto* writer = Writer(fh);
  auto first = writer->AcquireMetaExclusive();
  std::promise<void> entered, resume;
  auto release = resume.get_future();
  EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, fh)).WillOnce([&](auto&&...) {
    entered.set_value();
    EXPECT_EQ(release.wait_for(5s), std::future_status::ready);
    return Status::OK();
  });
  std::promise<Status> second;
  auto result = second.get_future();
  vfs_->FlushAsync(ctx_, kIno, fh, [&](Status s) { second.set_value(s); });
  ASSERT_EQ(GateWaiters(writer), 1u);
  std::atomic<bool> completed{false};
  first.ReleaseAndRun([&] {
    EXPECT_EQ(GateWaiters(writer), 1u);
    completed = true;
  });
  EXPECT_TRUE(completed.load());
  EXPECT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
  EXPECT_EQ(result.wait_for(0s), std::future_status::timeout);
  resume.set_value();
  ASSERT_EQ(result.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(result.get().ok());
}

TEST_F(VFSAsyncFlushTest, CompletionOwnerWaiterRunsBeforeExternalQueue) {
  RunBounded([&] {
    auto* writer = Writer(Open(O_RDWR));
    int next = 0;
    auto first = writer->AcquireMetaExclusive();
    first.ReleaseAndRun([&] {
      auto ticket = writer->AcquireWriteTicket();
      std::thread submit([&] {
        writer->AcquireMetaExclusiveAsync([&](auto) { EXPECT_EQ(++next, 3); });
      });
      submit.join();
      writer->AcquireMetaExclusiveAsync([&](auto) { EXPECT_EQ(++next, 4); });
      EXPECT_FALSE(GateClosed(writer));
      EXPECT_EQ(GateWaiters(writer), 2u);
      std::thread release([&] {
        while (!GateClosed(writer)) std::this_thread::yield();
        ticket.reset();
      });
      auto guard = writer->AcquireMetaExclusive();
      release.join();
      EXPECT_EQ(++next, 1);
      guard.reset();
      EXPECT_FALSE(GateClosed(writer));
      EXPECT_EQ(++next, 2);
    });
    EXPECT_EQ(next, 4);
    EXPECT_FALSE(GateClosed(writer));
  });
}

TEST_F(VFSAsyncFlushTest, WriterGateDrainsInlineWaitersInOrderAndWakesWrites) {
  RunBounded([&] {
    const auto fh = Open(O_RDWR);
    auto* writer = Writer(fh);
    auto ticket = writer->AcquireWriteTicket();
    FileWriter::MetaExclusiveGuard first;
    writer->AcquireMetaExclusiveAsync(
        [&](auto gate) { first = std::move(gate); });
    constexpr int kWaiters = 1024;
    int next = 0;
    for (int i = 0; i < kWaiters; ++i) {
      writer->AcquireMetaExclusiveAsync([&, i](auto gate) {
        EXPECT_EQ(i, next++);
        gate.reset();
        // Synchronous guard release must not recurse into the next callback.
        EXPECT_EQ(next, i + 1);
      });
    }
    ASSERT_FALSE(first);
    ticket.reset();
    ASSERT_TRUE(first);
    auto copy = first;
    first.reset();
    EXPECT_EQ(next, 0);
    std::promise<void> started;
    auto waiting = std::async(std::launch::async, [&] {
      started.set_value();
      auto retry = writer->AcquireWriteTicket();
      return next;
    });
    ASSERT_EQ(started.get_future().wait_for(5s), std::future_status::ready);
    EXPECT_EQ(waiting.wait_for(0s), std::future_status::timeout);
    copy.reset();
    ASSERT_EQ(waiting.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(waiting.get(), kWaiters);
    EXPECT_FALSE(GateClosed(writer));
  });
}

TEST_F(VFSAsyncFlushTest, PerWriterGateNoCrossInodeBlocking) {
  const auto fh = Open(O_RDWR);
  constexpr Ino kOther = kIno + 64;
  uint64_t other = 0;
  ASSERT_TRUE(vfs_->Open(ctx_, kOther, O_RDWR, &other, nullptr).ok());
  for (bool async : {false, true}) {
    std::promise<void> entered, resume;
    auto proceed = resume.get_future();
    EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, fh))
        .WillOnce([&](auto&&...) {
          entered.set_value();
          EXPECT_EQ(proceed.wait_for(5s), std::future_status::ready);
          return Status::OK();
        });
    auto sync = std::async(std::launch::async, [&] {
      if (!async) return vfs_->Fsync(ctx_, kIno, 0, fh);
      return Await([&](auto cb) { vfs_->FsyncAsync(ctx_, kIno, 0, fh, cb); });
    });
    ASSERT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
    auto write = std::async(std::launch::async, [&] {
      uint64_t bytes = 0;
      return vfs_->Write(std::make_shared<Context>("other"), kOther, "y", 1, 0,
                         other, &bytes);
    });
    EXPECT_EQ(write.wait_for(2s), std::future_status::ready);
    resume.set_value();
    EXPECT_TRUE(write.get().ok());
    EXPECT_TRUE(sync.get().ok());
  }
}

TEST_F(VFSAsyncFlushTest,
       FirstFlushFailureRollbackWaitsForInflightSiblingWrite) {
  RunBounded([&] {
    for (bool async : {false, true}) {
      const auto fh = Open(O_RDWR);
      const auto sibling = Open(O_RDWR);
      auto* writer = Writer(fh);
      std::promise<void> entered, resume;
      auto proceed = resume.get_future();
      std::atomic<bool> published{false};
      EXPECT_CALL(*mock_meta_system_, Write(_, kIno, _, 0, 1, sibling))
          .WillOnce([&](auto&&...) {
            entered.set_value();
            EXPECT_EQ(proceed.wait_for(5s), std::future_status::ready);
            published = true;
            return Status::OK();
          });
      EXPECT_CALL(*mock_meta_system_, WriteSlice)
          .WillOnce(Return(Status::IoError("first drain")));
      EXPECT_CALL(*mock_meta_system_, RollbackFile(_, kIno, fh))
          .WillOnce([&](auto&&...) {
            EXPECT_TRUE(published.load());
            EXPECT_TRUE(GateClosed(writer));
            return Status::OK();
          });
      auto write = std::async(std::launch::async, [&] { Write(sibling); });
      ASSERT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
      auto flush = std::async(std::launch::async, [&] {
        auto ctx = std::make_shared<Context>("flush");
        if (!async) return vfs_->Flush(ctx, kIno, fh);
        return Await([&](auto cb) { vfs_->FlushAsync(ctx, kIno, fh, cb); });
      });
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      while (!GateClosed(writer) &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
      }
      EXPECT_TRUE(GateClosed(writer));
      EXPECT_EQ(flush.wait_for(0s), std::future_status::timeout);
      resume.set_value();
      write.get();
      ASSERT_EQ(flush.wait_for(5s), std::future_status::ready);
      EXPECT_TRUE(flush.get().IsIoError());
      handle_manager_->ReleaseHandler(fh);
      handle_manager_->ReleaseHandler(sibling);
    }
  });
}

TEST_F(VFSAsyncFlushTest,
       ReadAsyncFlushesConcurrentExtendingWriteBeforeReadingSlices) {
  const auto reader = Open(O_RDONLY);
  const auto writer = Open(O_WRONLY);
  const std::string payload(4096, 'x');
  std::string stored(payload.size(), 0);
  std::vector<Slice> committed;
  std::promise<void> lookup, resume;
  auto proceed = resume.get_future();
  uint64_t length = 0;
  EXPECT_CALL(*mock_meta_system_, Write(_, kIno, _, 0, 4096, writer))
      .WillOnce([&](auto&&...) {
        length = payload.size();
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, kIno, _))
      .WillOnce([&](auto, auto, Attr* attr) {
        lookup.set_value();
        EXPECT_EQ(proceed.wait_for(5s), std::future_status::ready);
        attr->length = length;
        return Status::OK();
      })
      .WillOnce([&](auto, auto, Attr* attr) {
        attr->length = length;
        return Status::OK();
      });
  EXPECT_CALL(*mock_block_store_, PutAsync)
      .WillOnce([&](auto, PutReq req, StatusCallback cb) {
        req.data.CopyTo(stored.data(), stored.size());
        cb(Status::OK());
      });
  EXPECT_CALL(*mock_meta_system_, WriteSlice)
      .WillOnce([&](auto, auto, auto, auto, const std::vector<Slice>& slices) {
        committed = slices;
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, ReadSlice)
      .WillOnce([&](auto, auto, auto, auto, std::vector<Slice>* slices,
                    uint64_t& version) {
        *slices = committed;
        version = 1;
        return Status::OK();
      });
  EXPECT_CALL(*mock_block_store_, RangeAsync)
      .WillOnce([&](auto, RangeReq req, StatusCallback cb) {
        std::memcpy(req.dst.data(), stored.data() + req.offset, req.length);
        cb(Status::OK());
      });
  DataBuffer out;
  std::promise<Status> result;
  auto done = result.get_future();
  vfs_->ReadAsync(ctx_, kIno, &out, payload.size(), 0, reader, nullptr,
                  [&](Status s, uint64_t n) {
                    EXPECT_EQ(n, payload.size());
                    result.set_value(s);
                  });
  ASSERT_EQ(lookup.get_future().wait_for(5s), std::future_status::ready);
  uint64_t written = 0;
  EXPECT_TRUE(vfs_->Write(std::make_shared<Context>("extend"), kIno,
                          payload.data(), payload.size(), 0, writer, &written)
                  .ok());
  EXPECT_TRUE(writer_table_->HasDirtyWriter(kIno));
  resume.set_value();
  ASSERT_EQ(done.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(done.get().ok());
  EXPECT_FALSE(writer_table_->HasDirtyWriter(kIno));
  std::string actual(payload.size(), 0);
  ASSERT_EQ(out.CopyTo(actual.data(), actual.size()), payload.size());
  EXPECT_EQ(actual, payload);
}

TEST_F(VFSAsyncFlushTest,
       ReadAsyncThreeConsecutiveExtendingWritesNeverReturnsZeroFill) {
  RunBounded([&] {
    static_cast<CopyMetaSystem&>(*mock_meta_system_).blocking = true;
    const auto reader = Open(O_RDONLY);
    const auto writer = Open(O_WRONLY);
    constexpr size_t kSize = 4096;
    const std::string payload = std::string(kSize, 'a') +
                                std::string(kSize, 'b') +
                                std::string(kSize, 'c');
    size_t length = 0;
    std::map<std::string, std::string> stored;
    std::vector<Slice> committed;
    std::promise<Status> synced;
    auto sync_done = synced.get_future();
    std::atomic<bool> meta_flushed{false};
    EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, writer))
        .WillOnce([&](auto&&...) {
          meta_flushed = true;
          return Status::OK();
        });
    EXPECT_CALL(*mock_meta_system_, GetAttr(_, kIno, _))
        .Times(4)
        .WillRepeatedly([&](auto, auto, Attr* attr) {
          EXPECT_TRUE(lane_.IsOnBlockingLane());
          if (length < payload.size()) {
            // Extend after the previous flush but before returning its EOF.
            EXPECT_FALSE(GateClosed(Writer(writer)));
            uint64_t written = 0;
            auto s = vfs_->Write(std::make_shared<Context>("extend"), kIno,
                                 payload.data() + length, kSize, length, writer,
                                 &written);
            EXPECT_TRUE(s.ok());
            EXPECT_EQ(written, kSize);
            length += written;
            EXPECT_TRUE(writer_table_->HasDirtyWriter(kIno));
          } else {
            EXPECT_TRUE(GateClosed(Writer(writer)));
            EXPECT_FALSE(writer_table_->HasDirtyWriter(kIno));
            // Hand off the snapshot gate to another task on this same lane.
            vfs_->FsyncAsync(std::make_shared<Context>("snapshot handoff"),
                             kIno, 0, writer,
                             [&](Status s) { synced.set_value(s); });
            EXPECT_EQ(GateWaiters(Writer(writer)), 1u);
          }
          attr->length = length;
          return Status::OK();
        });
    EXPECT_CALL(*mock_block_store_, PutAsync)
        .Times(3)
        .WillRepeatedly([&](auto, PutReq req, StatusCallback cb) {
          auto& data = stored[req.handle.Filename()];
          data.resize(kSize);
          req.data.CopyTo(data.data(), data.size());
          cb(Status::OK());
        });
    EXPECT_CALL(*mock_meta_system_, WriteSlice)
        .Times(3)
        .WillRepeatedly(
            [&](auto, auto, auto, auto, const std::vector<Slice>& slices) {
              committed.insert(committed.end(), slices.begin(), slices.end());
              return Status::OK();
            });
    EXPECT_CALL(*mock_meta_system_, ReadSlice)
        .WillOnce([&](auto, auto, auto, auto, std::vector<Slice>* slices,
                      uint64_t& version) {
          *slices = committed;
          version = 1;
          return Status::OK();
        });
    EXPECT_CALL(*mock_block_store_, RangeAsync)
        .Times(3)
        .WillRepeatedly([&](auto, RangeReq req, StatusCallback cb) {
          const auto& data = stored.at(req.handle.Filename());
          std::memcpy(req.dst.data(), data.data() + req.offset, req.length);
          cb(Status::OK());
        });
    DataBuffer out;
    auto status = Await([&](auto cb) {
      vfs_->ReadAsync(ctx_, kIno, &out, payload.size(), 0, reader, nullptr,
                      [&, cb](Status s, uint64_t n) {
                        EXPECT_EQ(n, payload.size());
                        cb(s);
                      });
    });
    ASSERT_TRUE(status.ok()) << status.ToString();
    ASSERT_EQ(sync_done.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(sync_done.get().ok());
    EXPECT_TRUE(meta_flushed.load());
    EXPECT_FALSE(GateClosed(Writer(writer)));
    std::string actual(payload.size(), 0);
    ASSERT_EQ(out.CopyTo(actual.data(), actual.size()), payload.size());
    EXPECT_EQ(actual, payload);
  });
}

TEST_F(VFSAsyncFlushTest, ExtendingMutationsInvalidateEofAndKeepPrefix) {
  const auto fh = Open(O_RDONLY);
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, kIno, _))
      .WillRepeatedly([](auto, auto, Attr* attr) {
        attr->length = 4096;
        return Status::OK();
      });
  DataBuffer first, hit;
  uint64_t bytes = 0;
  ASSERT_TRUE(vfs_->Read(ctx_, kIno, &first, 4096, 0, fh, &bytes).ok());
  ASSERT_EQ(bytes, 4096u);
  auto epoch = SizeEpoch(fh);
  constexpr uint64_t kOffset = 8 << 20;
  EXPECT_TRUE(
      vfs_->Fallocate(ctx_, kIno, FALLOC_FL_KEEP_SIZE, kOffset, 1).ok());
  EXPECT_EQ(SizeEpoch(fh), epoch);
  EXPECT_TRUE(vfs_->Fallocate(ctx_, kIno, 0, kOffset, 1).ok());
  EXPECT_EQ(SizeEpoch(fh), ++epoch);
  auto& meta = static_cast<CopyMetaSystem&>(*mock_meta_system_);
  for (bool uncertain : {false, true}) {
    if (uncertain) meta.copy_status = Status::Timeout("copy");
    uint64_t copied;
    auto s = vfs_->CopyFileRange(ctx_, kIno - 1, 0, 0, kIno, kOffset, fh, 1, 0,
                                 &copied);
    EXPECT_EQ(s.IsTimeout(), uncertain);
    EXPECT_EQ(SizeEpoch(fh), ++epoch);
  }
  ASSERT_TRUE(vfs_->Read(ctx_, kIno, &hit, 4096, 0, fh, &bytes).ok());
  ASSERT_EQ(bytes, 4096u);
  EXPECT_EQ(first.GatherIOVecs().front().iov_base,
            hit.GatherIOVecs().front().iov_base);
}

TEST_F(VFSAsyncFlushTest, InternalMutationErrorsInvalidateReaders) {
  const auto fh = Open(O_RDONLY);
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, kIno, _))
      .WillRepeatedly([](auto, auto, Attr* attr) {
        attr->length = 4096;
        return Status::OK();
      });
  auto prime = [&] {
    DataBuffer data;
    uint64_t bytes = 0;
    EXPECT_TRUE(vfs_->Read(ctx_, kIno, &data, 4096, 0, fh, &bytes).ok());
    EXPECT_EQ(bytes, 4096u);
    return ReaderEpoch(fh);
  };
  const auto error = Status::Internal(pb::error::EBACKEND_STORE, "commit");
  auto epoch = prime();
  EXPECT_CALL(*mock_meta_system_, Fallocate(_, kIno, 0, 0, 4096))
      .WillOnce(Return(error));
  EXPECT_TRUE(vfs_->Fallocate(ctx_, kIno, 0, 0, 4096).IsInternal());
  EXPECT_GT(ReaderEpoch(fh), epoch);

  epoch = prime();
  static_cast<CopyMetaSystem&>(*mock_meta_system_).copy_status = error;
  uint64_t copied = 0;
  EXPECT_TRUE(
      vfs_->CopyFileRange(ctx_, kIno - 1, 0, 0, kIno, 0, fh, 4096, 0, &copied)
          .IsInternal());
  EXPECT_GT(ReaderEpoch(fh), epoch);

  epoch = prime();
  EXPECT_CALL(*mock_meta_system_, Open(_, kIno, O_RDWR | O_TRUNC, _, _))
      .WillOnce(Return(error));
  uint64_t other = 0;
  EXPECT_TRUE(
      vfs_->Open(ctx_, kIno, O_RDWR | O_TRUNC, &other, nullptr).IsInternal());
  EXPECT_GT(ReaderEpoch(fh), epoch);
}

TEST_F(VFSAsyncFlushTest, SetSizeInternalErrorStillInvalidatesReaders) {
  const auto fh = Open(O_RDONLY);
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, kIno, _))
      .WillOnce([](auto, auto, Attr* attr) {
        attr->length = 4096;
        return Status::OK();
      });
  DataBuffer data;
  uint64_t bytes;
  ASSERT_TRUE(vfs_->Read(ctx_, kIno, &data, 4096, 0, fh, &bytes).ok());
  const auto epoch = ReaderEpoch(fh);
  EXPECT_CALL(*mock_meta_system_, SetAttr(_, kIno, kSetAttrSize, _, _))
      .WillOnce(Return(Status::Internal("truncate")));
  Attr out;
  EXPECT_TRUE(
      vfs_->SetAttr(ctx_, kIno, kSetAttrSize, Attr{}, &out).IsInternal());
  EXPECT_GT(ReaderEpoch(fh), epoch);
}

TEST_F(VFSAsyncFlushTest, RollbackDeterministicErrorStillInvalidatesReaders) {
  const auto reader = Open(O_RDONLY);
  const auto writer = Open(O_RDWR);
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, kIno, _))
      .WillRepeatedly([](auto, auto, Attr* attr) {
        attr->length = 4096;
        return Status::OK();
      });
  DataBuffer data;
  uint64_t bytes;
  ASSERT_TRUE(vfs_->Read(ctx_, kIno, &data, 4096, 0, reader, &bytes).ok());
  Write(writer);
  const auto epoch = ReaderEpoch(reader);
  EXPECT_CALL(*mock_meta_system_, WriteSlice(_, kIno, _, _, _))
      .WillOnce(Return(Status::IoError("writeback")));
  EXPECT_CALL(*mock_meta_system_, RollbackFile(_, kIno, writer))
      .WillOnce(Return(Status::Internal("rollback")));
  EXPECT_TRUE(vfs_->Flush(ctx_, kIno, writer).IsIoError());
  EXPECT_GT(ReaderEpoch(reader), epoch);
}

TEST_F(VFSAsyncFlushTest, InternalAndReadOnlyFlush) {
  auto fh = Open(O_RDONLY);
  EXPECT_CALL(*mock_block_store_, PutAsync).Times(0);
  EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
  EXPECT_CALL(*mock_meta_system_, TryFlushLocal).Times(0);
  EXPECT_TRUE(
      Await([&](auto cb) { vfs_->FlushAsync(ctx_, kIno, fh, cb); }).ok());
  uint64_t stats = 0;
  ASSERT_TRUE(vfs_->Open(ctx_, kStatsIno, O_RDONLY, &stats, nullptr).ok());
  EXPECT_TRUE(Await([&](auto cb) {
                vfs_->FlushAsync(ctx_, kStatsIno, stats, cb);
              }).ok());
  EXPECT_TRUE(vfs_->Release(ctx_, kStatsIno, stats).ok());
}

TEST_F(VFSAsyncFlushTest, MetadataLaneRejectionReturnsAbort) {
  auto fh = Open(O_RDWR);
  EXPECT_CALL(*mock_meta_system_, TryFlushLocal(_, kIno, fh, _))
      .WillOnce(Return(false));
  lane_.Stop();
  EXPECT_TRUE(
      Await([&](auto cb) { vfs_->FlushAsync(ctx_, kIno, fh, cb); }).IsAbort());
}

TEST_F(VFSAsyncFlushTest,
       ReleaseAsyncWaitsForInflightWriteAndFlushesBeforeClosingSession) {
  RunBounded([&] {
    for (bool accepted : {true, false}) {
      const auto fh = Open(O_RDWR);
      auto* writer = Writer(fh);
      std::promise<void> entered, resume, next_gate;
      auto proceed = resume.get_future();
      // Pause inside FileWriter::Write before it creates the first chunk.
      // The initial flush sees an empty writer, but the ticket is live.
      EXPECT_CALL(*mock_hub_, GetWriteMemPool())
          .WillOnce([&] {
            entered.set_value();
            EXPECT_EQ(proceed.wait_for(5s), std::future_status::ready);
            return write_buf_mgr_.get();
          })
          .RetiresOnSaturation();
      auto check_close = [&] {
        EXPECT_TRUE(GateClosed(writer));
        CheckFlushedGeneration(writer);
        writer->AcquireMetaExclusiveAsync([&](auto) {
          EXPECT_FALSE(handle_manager_->FindHandlerForRelease(fh));
          next_gate.set_value();
        });
      };
      testing::InSequence sequence;
      EXPECT_CALL(*mock_meta_system_, Write(_, kIno, _, 0, 1, fh))
          .WillOnce(Return(Status::OK()));
      EXPECT_CALL(*mock_meta_system_, WriteSlice).WillOnce([&](auto&&...) {
        EXPECT_TRUE(GateClosed(writer));
        return Status::OK();
      });
      EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _))
          .WillOnce([&](auto, auto, auto, bool* result) {
            EXPECT_TRUE(GateClosed(writer));
            *result = accepted;
            if (accepted) check_close();
            return Status::OK();
          });
      if (!accepted) {
        EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh))
            .WillOnce([&](auto&&...) {
              EXPECT_TRUE(lane_.IsOnBlockingLane());
              check_close();
              return Status::OK();
            });
      }
      auto write = std::async(std::launch::async, [&] { Write(fh); });
      ASSERT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
      std::promise<Status> result;
      auto done = result.get_future();
      vfs_->ReleaseAsync(std::make_shared<Context>("release"), kIno, fh,
                         [&](Status s) { result.set_value(s); });
      EXPECT_TRUE(GateClosed(writer));
      EXPECT_EQ(done.wait_for(0s), std::future_status::timeout);
      resume.set_value();
      write.get();
      ASSERT_EQ(done.wait_for(5s), std::future_status::ready);
      EXPECT_TRUE(done.get().ok());
      EXPECT_EQ(next_gate.get_future().wait_for(5s), std::future_status::ready);
    }
  });
}

TEST_F(VFSAsyncFlushTest,
       FlushAndFsyncReturnBadFdWhenReleaseWinsExclusiveGate) {
  RunBounded([&] {
    EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
    for (bool async_release : {false, true}) {
      SCOPED_TRACE(async_release);
      const auto fh = Open(O_WRONLY);
      auto* writer = Writer(fh);
      std::promise<Status> async_flush, async_fsync;
      std::future<Status> flush, fsync;
      EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _))
          .Times(async_release ? 1 : 0);
      EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh))
          .WillOnce([&](auto&&...) {
            EXPECT_TRUE(GateClosed(writer));
            vfs_->FlushAsync(ctx_, kIno, fh,
                             [&](Status s) { async_flush.set_value(s); });
            vfs_->FsyncAsync(ctx_, kIno, 0, fh,
                             [&](Status s) { async_fsync.set_value(s); });
            flush = std::async(std::launch::async, [&] {
              return vfs_->Flush(std::make_shared<Context>("flush"), kIno, fh);
            });
            fsync = std::async(std::launch::async, [&] {
              return vfs_->Fsync(std::make_shared<Context>("fsync"), kIno, 0,
                                 fh);
            });
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (GateWaiters(writer) != 4 &&
                   std::chrono::steady_clock::now() < deadline) {
              std::this_thread::yield();
            }
            EXPECT_EQ(GateWaiters(writer), 4u);
            return Status::OK();
          });
      if (async_release) {
        ASSERT_TRUE(Await([&](auto cb) {
                      vfs_->ReleaseAsync(ctx_, kIno, fh, cb);
                    }).ok());
      } else {
        ASSERT_TRUE(vfs_->Release(ctx_, kIno, fh).ok());
      }
      EXPECT_FALSE(handle_manager_->FindHandlerForRelease(fh));
      EXPECT_TRUE(async_flush.get_future().get().IsBadFd());
      EXPECT_TRUE(async_fsync.get_future().get().IsBadFd());
      EXPECT_TRUE(flush.get().IsBadFd());
      EXPECT_TRUE(fsync.get().IsBadFd());
    }
  });
}

TEST_F(VFSAsyncFlushTest, ReleasedHandleSkipsRollbackAfterFailedFirstFlush) {
  RunBounded([&] {
    const auto fh = Open(O_RDWR);
    auto* writer = Writer(fh);
    Write(fh);
    std::future<Status> flush, fsync;
    std::promise<Status> async_flush, async_fsync;
    FileWriter::MetaExclusiveGuard hold;
    EXPECT_CALL(*mock_meta_system_, RollbackFile).Times(0);
    EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
    EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh))
        .WillOnce([&](auto&&...) {
          EXPECT_TRUE(GateClosed(writer));
          // Release has finished its own drain. Fail subsequent first
          // flushes while the old handle can still be pinned.
          writer->AbortAllChunks(Status::IoError("late upload"));
          writer->AcquireMetaExclusiveAsync(
              [&](auto gate) { hold = std::move(gate); });
          vfs_->FlushAsync(ctx_, kIno, fh,
                           [&](Status s) { async_flush.set_value(s); });
          vfs_->FsyncAsync(ctx_, kIno, 1, fh,
                           [&](Status s) { async_fsync.set_value(s); });
          flush = std::async(std::launch::async, [&] {
            return vfs_->Flush(std::make_shared<Context>("flush"), kIno, fh);
          });
          fsync = std::async(std::launch::async, [&] {
            return vfs_->Fsync(std::make_shared<Context>("fsync"), kIno, 0, fh);
          });
          const auto deadline = std::chrono::steady_clock::now() + 5s;
          while (GateWaiters(writer) != 5 &&
                 std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
          }
          EXPECT_EQ(GateWaiters(writer), 5u);
          return Status::OK();
        });
    EXPECT_TRUE(vfs_->Release(ctx_, kIno, fh).IsIoError());
    ASSERT_TRUE(hold);
    EXPECT_FALSE(handle_manager_->FindHandlerGuard(fh));
    const auto replacement = Open(O_RDWR);
    ASSERT_NE(replacement, fh);
    hold.reset();
    EXPECT_TRUE(flush.get().IsBadFd());
    EXPECT_TRUE(fsync.get().IsBadFd());
    EXPECT_TRUE(async_flush.get_future().get().IsBadFd());
    EXPECT_TRUE(async_fsync.get_future().get().IsBadFd());
    handle_manager_->ReleaseHandler(replacement);
  });
}

TEST_F(VFSAsyncFlushTest, ReadOnlyQueuedFlushDrainsOnSingleLaneBeforeClose) {
  RunBounded([&] {
    const auto fh = Open(O_RDONLY);
    std::promise<void> resume, queued;
    auto ready = resume.get_future();
    std::promise<Status> fsync, close;
    testing::InSequence sequence;
    EXPECT_CALL(*mock_meta_system_, TryFlushLocal(_, kIno, fh, _))
        .WillOnce(Return(false));
    EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, fh)).Times(1);
    EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _))
        .WillOnce(Return(Status::OK()));
    EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh)).Times(1);
    // Queue Fsync behind the worker currently issuing ReleaseAsync. Waiting
    // here for the gate to drain would deadlock that worker.
    ASSERT_TRUE(lane_.PostPostCommit([&] {
      ready.wait();
      vfs_->ReleaseAsync(ctx_, kIno, fh, [&](Status s) { close.set_value(s); });
      queued.set_value();
    }));
    vfs_->FsyncAsync(ctx_, kIno, 0, fh, [&](Status s) { fsync.set_value(s); });
    resume.set_value();
    queued.get_future().wait();
    EXPECT_TRUE(fsync.get_future().get().ok());
    EXPECT_TRUE(close.get_future().get().ok());
    EXPECT_FALSE(handle_manager_->FindHandlerForRelease(fh));
  });
}

TEST_F(VFSAsyncFlushTest, ReadOnlyCloseDrainsActiveFlushAndRejectsLaterFsync) {
  RunBounded([&] {
    for (bool async_flush : {false, true}) {
      for (bool async_close : {false, true}) {
        auto fh = Open(O_RDONLY);
        auto pin = handle_manager_->FindHandlerGuard(fh);
        std::promise<void> entered, resume;
        auto ready = resume.get_future();
        std::atomic<bool> flushed{false}, closed{false};
        EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, fh))
            .WillOnce([&](auto&&...) {
              entered.set_value();
              ready.wait();
              flushed = true;
              return Status::OK();
            });
        EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh))
            .WillOnce([&](auto&&...) {
              EXPECT_TRUE(flushed.load());
              closed = true;
              return Status::OK();
            });
        auto flush = std::async(std::launch::async, [&] {
          auto ctx = std::make_shared<Context>("flush");
          if (!async_flush) return vfs_->Fsync(ctx, kIno, 0, fh);
          return Await(
              [&](auto cb) { vfs_->FsyncAsync(ctx, kIno, 0, fh, cb); });
        });
        entered.get_future().wait();
        std::promise<Status> released;
        auto done = released.get_future();
        std::thread closer;
        if (async_close) {
          vfs_->ReleaseAsync(ctx_, kIno, fh,
                             [&](Status s) { released.set_value(s); });
        } else {
          closer = std::thread([&] {
            released.set_value(
                vfs_->Release(std::make_shared<Context>("close"), kIno, fh));
          });
          while (!pin->closing.load()) std::this_thread::yield();
        }
        EXPECT_FALSE(closed.load());
        EXPECT_EQ(done.wait_for(0s), std::future_status::timeout);
        EXPECT_TRUE(vfs_->Fsync(ctx_, kIno, 0, fh).IsBadFd());
        EXPECT_TRUE(Await([&](auto cb) {
                      vfs_->FsyncAsync(ctx_, kIno, 0, fh, cb);
                    }).IsBadFd());
        resume.set_value();
        EXPECT_TRUE(flush.get().ok());
        EXPECT_TRUE(done.get().ok());
        if (closer.joinable()) closer.join();
        EXPECT_TRUE(closed.load());
      }
    }
  });
}

TEST_F(VFSAsyncFlushTest, ReadOnlyFsyncRejectionLeavesCloseGate) {
  const auto fh = Open(O_RDONLY);
  lane_.Stop();
  EXPECT_TRUE(Await([&](auto cb) {
                vfs_->FsyncAsync(ctx_, kIno, 0, fh, cb);
              }).IsAbort());
  EXPECT_TRUE(
      Await([&](auto cb) { vfs_->ReleaseAsync(ctx_, kIno, fh, cb); }).ok());
}

TEST_F(VFSAsyncFlushTest, OnlyOneReleaseOwnsMetadataClose) {
  RunBounded([&] {
    for (int mode : {O_RDONLY, O_RDWR}) {
      for (bool async_owner : {true, false}) {
        const auto fh = Open(mode);
        std::promise<void> entered, resume;
        auto ready = resume.get_future();
        EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh))
            .WillOnce([&](auto&&...) {
              entered.set_value();
              ready.wait();
              return Status::OK();
            });
        auto owner = std::async(std::launch::async, [&] {
          auto ctx = std::make_shared<Context>("owner");
          if (!async_owner) return vfs_->Release(ctx, kIno, fh);
          return Await([&](auto cb) { vfs_->ReleaseAsync(ctx, kIno, fh, cb); });
        });
        entered.get_future().wait();
        EXPECT_TRUE(vfs_->Release(ctx_, kIno, fh).ok());
        EXPECT_TRUE(Await([&](auto cb) {
                      vfs_->ReleaseAsync(ctx_, kIno, fh, cb);
                    }).ok());
        resume.set_value();
        EXPECT_TRUE(owner.get().ok());
        EXPECT_FALSE(handle_manager_->FindHandlerForRelease(fh));
      }
    }
  });
}

TEST_F(VFSAsyncFlushTest,
       InternalNodeMismatchReturnsBadFdWithoutReleasingNormalHandle) {
  const auto fh = Open(O_RDWR);
  Write(fh);
  EXPECT_TRUE(vfs_->Release(ctx_, kStatsIno, fh).IsBadFd());
  EXPECT_TRUE(Await([&](auto cb) {
                vfs_->ReleaseAsync(ctx_, kStatsIno, fh, cb);
              }).IsBadFd());
  EXPECT_TRUE(vfs_->Flush(ctx_, kStatsIno, fh).IsBadFd());
  EXPECT_TRUE(vfs_->Fsync(ctx_, kStatsIno, 0, fh).IsBadFd());
  EXPECT_TRUE(Await([&](auto cb) {
                vfs_->FlushAsync(ctx_, kStatsIno, fh, cb);
              }).IsBadFd());
  EXPECT_TRUE(Await([&](auto cb) {
                vfs_->FsyncAsync(ctx_, kStatsIno, 1, fh, cb);
              }).IsBadFd());
  ASSERT_TRUE(handle_manager_->FindHandlerGuard(fh));
  EXPECT_CALL(*mock_meta_system_, WriteSlice).Times(1);
  EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh)).Times(1);
  ASSERT_TRUE(vfs_->Release(ctx_, kIno, fh).ok());

  EXPECT_CALL(*mock_meta_system_, Open).Times(0);
  EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
  EXPECT_CALL(*mock_meta_system_, TryFlushLocal).Times(0);
  EXPECT_CALL(*mock_meta_system_, TryAsyncClose).Times(0);
  EXPECT_CALL(*mock_meta_system_, Close).Times(0);
  uint64_t stats = 0;
  ASSERT_TRUE(vfs_->Open(ctx_, kStatsIno, O_RDONLY, &stats, nullptr).ok());
  DataBuffer buffer;
  uint64_t bytes = 0;
  EXPECT_TRUE(vfs_->Read(ctx_, kStatsIno, &buffer, 1, 0, stats, &bytes).ok());
  EXPECT_EQ(bytes, 1u);
  EXPECT_TRUE(vfs_->Flush(ctx_, kStatsIno, stats).ok());
  EXPECT_TRUE(vfs_->Fsync(ctx_, kStatsIno, 0, stats).ok());
  EXPECT_TRUE(Await([&](auto cb) {
                vfs_->ReleaseAsync(ctx_, kStatsIno, stats, cb);
              }).ok());
  EXPECT_FALSE(handle_manager_->FindHandlerGuard(stats));
  EXPECT_TRUE(vfs_->Flush(ctx_, kStatsIno, stats).IsBadFd());
  EXPECT_TRUE(vfs_->Release(ctx_, kStatsIno, stats).ok());
}

TEST_F(VFSAsyncFlushTest,
       WriteGateInlineCompletionCallbackCanSynchronouslyWriteSameWriter) {
  RunBounded([&] {
    const auto a = Open(O_RDWR);
    const auto b = Open(O_RDWR);
    const auto c = Open(O_RDWR);
    auto* writer = Writer(a);
    ASSERT_EQ(Writer(b), writer);
    ASSERT_EQ(Writer(c), writer);
    bool flushed = false;
    std::promise<void> closed;
    // The reentrant write now precedes the queued release. Its data must
    // finish flushing before the session closes.
    testing::Sequence commit;
    EXPECT_CALL(*mock_meta_system_, WriteSlice(_, kIno, _, _, _))
        .InSequence(commit)
        .WillOnce(Return(Status::OK()));
    EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, c, _))
        .InSequence(commit)
        .WillOnce(testing::DoAll(testing::SetArgPointee<3>(true),
                                 Return(Status::OK())));
    EXPECT_CALL(*mock_meta_system_, Close(_, kIno, a)).WillOnce([&](auto&&...) {
      EXPECT_TRUE(GateClosed(writer));
      vfs_->FlushAsync(ctx_, kIno, a, [&](Status s) {
        EXPECT_TRUE(s.IsBadFd());
        EXPECT_FALSE(GateClosed(writer));
        Write(b);
        flushed = true;
      });
      vfs_->ReleaseAsync(ctx_, kIno, c, [&](Status s) {
        EXPECT_TRUE(s.ok());
        EXPECT_FALSE(GateClosed(writer));
        closed.set_value();
      });
      EXPECT_EQ(GateWaiters(writer), 2u);
      return Status::OK();
    });
    ASSERT_TRUE(vfs_->Release(ctx_, kIno, a).ok());
    EXPECT_TRUE(flushed);
    ASSERT_EQ(closed.get_future().wait_for(5s), std::future_status::ready);
    EXPECT_FALSE(handle_manager_->FindHandlerGuard(c));
    EXPECT_TRUE(vfs_->Release(ctx_, kIno, b).ok());
  });
}

TEST_F(
    VFSAsyncFlushTest,
    SingleThreadBlockingLaneWriteGateHandoverDoesNotDeadlockOnReentrantWrite) {
  RunBounded([&] {
    for (bool inline_failure : {false, true}) {
      SCOPED_TRACE(inline_failure);
      const auto a = Open(O_RDWR);
      const auto b = Open(O_RDWR);
      auto* writer = Writer(a);
      ASSERT_EQ(writer, Writer(b));
      std::promise<Status> first, second, rejected;
      auto a_done = first.get_future();
      auto b_done = second.get_future();
      auto rejected_done = rejected.get_future();
      EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, a))
          .WillOnce([&](auto&&...) {
            EXPECT_TRUE(lane_.IsOnBlockingLane());
            EXPECT_TRUE(GateClosed(writer));
            if (inline_failure) {
              const auto c = Open(O_RDWR);
              vfs_->FlushAsync(ctx_, kIno, c, [&](Status s) {
                EXPECT_FALSE(GateClosed(writer));
                rejected.set_value(s);
              });
              handle_manager_->ReleaseHandler(c);
            }
            vfs_->FsyncAsync(ctx_, kIno, 0, b, [&](Status s) {
              EXPECT_FALSE(GateClosed(writer));
              second.set_value(s);
            });
            EXPECT_EQ(GateWaiters(writer), inline_failure ? 2u : 1u);
            return Status::OK();
          });
      EXPECT_CALL(*mock_meta_system_, Flush(_, kIno, b))
          .WillOnce([&](auto&&...) {
            EXPECT_TRUE(lane_.IsOnBlockingLane());
            EXPECT_TRUE(GateClosed(writer));
            return Status::OK();
          });
      vfs_->FlushAsync(ctx_, kIno, a, [&](Status s) {
        EXPECT_TRUE(lane_.IsOnBlockingLane());
        EXPECT_FALSE(GateClosed(writer));
        Write(b);
        first.set_value(s);
      });
      ASSERT_EQ(a_done.wait_for(5s), std::future_status::ready);
      EXPECT_TRUE(a_done.get().ok());
      ASSERT_EQ(b_done.wait_for(5s), std::future_status::ready);
      EXPECT_TRUE(b_done.get().ok());
      if (inline_failure) {
        ASSERT_EQ(rejected_done.wait_for(5s), std::future_status::ready);
        EXPECT_TRUE(rejected_done.get().IsBadFd());
      }
      ASSERT_TRUE(vfs_->Release(ctx_, kIno, a).ok());
      ASSERT_TRUE(vfs_->Release(ctx_, kIno, b).ok());
    }
  });
}

TEST_F(VFSAsyncFlushTest, SyncOperationsRejectMissingAndMismatchedHandles) {
  const auto fh = Open(O_RDWR);
  DataBuffer buffer;
  uint64_t bytes = 0;
  auto check = [&](Ino ino) {
    EXPECT_TRUE(vfs_->Read(ctx_, ino, &buffer, 1, 0, fh, &bytes).IsBadFd());
    EXPECT_TRUE(vfs_->Write(ctx_, ino, "x", 1, 0, fh, &bytes).IsBadFd());
    EXPECT_TRUE(vfs_->Flush(ctx_, ino, fh).IsBadFd());
    EXPECT_TRUE(vfs_->Fsync(ctx_, ino, 0, fh).IsBadFd());
  };
  check(kIno + 1);
  EXPECT_TRUE(vfs_->Release(ctx_, kIno + 1, fh).IsBadFd());
  ASSERT_TRUE(handle_manager_->FindHandlerGuard(fh));
  ASSERT_TRUE(vfs_->Release(ctx_, kIno, fh).ok());
  check(kIno);
  EXPECT_TRUE(vfs_->Release(ctx_, kIno, fh).ok());
}

TEST_F(VFSAsyncFlushTest, ReleaseRemovesHandleBeforeWakingQueuedWrite) {
  RunBounded([&] {
    const auto fh = Open(O_RDWR);
    auto pin = handle_manager_->FindHandlerGuard(fh);
    auto* writer = pin->resources.writer;
    std::future<Status> late_write;
    uint64_t written = 1;
    std::promise<void> next_gate;
    EXPECT_CALL(*mock_meta_system_, Write).Times(0);
    EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh))
        .WillOnce([&](auto&&...) {
          EXPECT_TRUE(GateClosed(writer));
          writer->AcquireMetaExclusiveAsync([&](auto) {
            EXPECT_FALSE(handle_manager_->FindHandlerForRelease(fh));
            next_gate.set_value();
          });
          const auto refs = pin->refs.load();
          late_write = std::async(std::launch::async, [&] {
            return vfs_->Write(std::make_shared<Context>("late"), kIno, "x", 1,
                               0, fh, &written);
          });
          const auto deadline = std::chrono::steady_clock::now() + 5s;
          while (pin->refs.load() == refs &&
                 std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
          }
          EXPECT_GT(pin->refs.load(), refs);
          return Status::OK();
        });
    ASSERT_TRUE(vfs_->Release(ctx_, kIno, fh).ok());
    EXPECT_EQ(next_gate.get_future().wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(late_write.get().IsBadFd());
    EXPECT_EQ(written, 0u);
    EXPECT_TRUE(vfs_->Write(ctx_, kIno, "x", 1, 0, fh, &written).IsBadFd());
  });
}

TEST_F(VFSAsyncFlushTest,
       BrokenWriterCloseDiscardsBufferedChunksWithoutUploading) {
  const auto fh = Open(O_RDWR);
  Write(fh);
  auto* writer = Writer(fh);
  EXPECT_CALL(*mock_block_store_, PutAsync).Times(0);
  EXPECT_CALL(*mock_meta_system_, WriteSlice).Times(0);
  writer->SetStatusIfBroken(Status::IoError("abandoned write"));
  writer->Close();
  handle_manager_->ReleaseHandler(fh);
}

void VFSAsyncFlushTest::CheckFailedWriteback(Writeback op) {
  RunBounded([&] {
    gflags::FlagSaver flags;
    FLAGS_vfs_inline_completion = true;
    FLAGS_vfs_inline_submit = true;
    static_cast<CopyMetaSystem&>(*mock_meta_system_).local_ids = true;
    EXPECT_CALL(*mock_meta_system_, WriteSlice).Times(0);
    EXPECT_CALL(*mock_meta_system_, TryAsyncClose).Times(0);
    EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
    for (bool async : {false, true}) {
      for (bool trigger : {false, true}) {
        SCOPED_TRACE(async);
        SCOPED_TRACE(trigger);
        const auto fh = Open(O_RDWR);
        auto* writer = Writer(fh);
        Write(fh);
        std::promise<StatusCallback> first, second;
        auto upload0 = first.get_future();
        auto upload1 = second.get_future();
        std::atomic<bool> released_upload{false}, rolled_back{false};
        EXPECT_CALL(*mock_block_store_, PutAsync)
            .Times(trigger ? 2 : 1)
            .WillRepeatedly([&](auto, PutReq req, StatusCallback cb) {
              char byte = 0;
              req.data.CopyTo(&byte, 1);
              (byte == 'x' ? first : second).set_value(std::move(cb));
            });
        {
          testing::InSequence sequence;
          EXPECT_CALL(*mock_meta_system_, RollbackFile(_, kIno, fh))
              .WillOnce([&](auto&&...) {
                EXPECT_TRUE(GateClosed(writer));
                EXPECT_FALSE(DrainingAbortedChunks(writer));
                EXPECT_TRUE(!trigger || released_upload.load());
                rolled_back = true;
                return Status::OK();
              });
          if (op == Writeback::kRelease) {
            EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh))
                .WillOnce([&](auto&&...) {
                  EXPECT_TRUE(GateClosed(writer));
                  return Status::Internal("close");
                });
          }
        }
        std::promise<Status> result;
        std::future<Status> done;
        auto ctx = std::make_shared<Context>("writeback");
        if (async) {
          done = result.get_future();
          auto cb = [&](Status s) { result.set_value(s); };
          if (op == Writeback::kFlush) {
            vfs_->FlushAsync(ctx, kIno, fh, cb);
          } else if (op == Writeback::kFsync) {
            vfs_->FsyncAsync(ctx, kIno, 0, fh, cb);
          } else {
            vfs_->ReleaseAsync(ctx, kIno, fh, cb);
          }
        } else {
          done = std::async(std::launch::async, [&] {
            if (op == Writeback::kFlush) return vfs_->Flush(ctx, kIno, fh);
            if (op == Writeback::kFsync) return vfs_->Fsync(ctx, kIno, 0, fh);
            return vfs_->Release(ctx, kIno, fh);
          });
        }
        ASSERT_EQ(upload0.wait_for(5s), std::future_status::ready);
        // The first flush has already taken its snapshot. Add a new chunk
        // while the only handle is still published.
        uint64_t written = 0;
        ASSERT_TRUE(vfs_->Write(ctx_, kIno, "y", 1, mock_hub_->GetChunkSize(),
                                fh, &written)
                        .ok());
        ASSERT_EQ(written, 1u);
        if (trigger) {
          GetChunkWriter(writer, 1)->TriggerFlush();
          ASSERT_EQ(upload1.wait_for(5s), std::future_status::ready);
          // The same chunk now has both an upload and a buffered tail.
          ASSERT_TRUE(vfs_->Write(ctx_, kIno, "z", 1,
                                  mock_hub_->GetChunkSize() + 1, fh, &written)
                          .ok());
          ASSERT_EQ(written, 1u);
        }
        const auto error = Status::IoError("chunk 0 upload");
        upload0.get()(error);
        if (trigger) {
          const auto deadline = std::chrono::steady_clock::now() + 5s;
          while (!rolled_back.load() && !DrainingAbortedChunks(writer) &&
                 std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
          }
          EXPECT_TRUE(DrainingAbortedChunks(writer));
          EXPECT_FALSE(rolled_back.load());
          EXPECT_EQ(done.wait_for(0s), std::future_status::timeout);
          released_upload = true;
          upload1.get()(Status::OK());
        }
        ASSERT_EQ(done.wait_for(5s), std::future_status::ready);
        EXPECT_EQ(done.get().ToString(), error.ToString());
        EXPECT_TRUE(rolled_back.load());
        if (op != Writeback::kRelease) {
          ASSERT_TRUE(handle_manager_->FindHandlerGuard(fh));
          EXPECT_FALSE(GateClosed(writer));
          handle_manager_->ReleaseHandler(fh);
        }
        EXPECT_FALSE(handle_manager_->FindHandlerForRelease(fh));
      }
    }
  });
}

TEST_F(VFSAsyncFlushTest,
       FailedReleaseAbortsAndDrainsNewChunkWriterBeforeClosingSession) {
  CheckFailedWriteback(Writeback::kRelease);
}

TEST_F(VFSAsyncFlushTest,
       FailedFlushAbortsAndDrainsNewChunkWriterBeforeRollback) {
  CheckFailedWriteback(Writeback::kFlush);
}

TEST_F(VFSAsyncFlushTest,
       FailedFsyncAbortsAndDrainsNewChunkWriterBeforeRollback) {
  CheckFailedWriteback(Writeback::kFsync);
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
      if (fail) {
        EXPECT_CALL(*mock_meta_system_, RollbackFile(_, kIno, fh))
            .WillOnce([&](auto&&...) {
              EXPECT_TRUE(lane_.IsOnBlockingLane());
              return Status::OK();
            });
        EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh))
            .WillOnce(Return(Status::Abort("close")));
      } else {
        EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _))
            .WillOnce(testing::DoAll(testing::SetArgPointee<3>(true),
                                     Return(Status::Abort("close"))));
      }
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

TEST_F(VFSAsyncFlushTest,
       PostRollbackRunsInlineWhenBlockingLaneUnavailableOnRelease) {
  RunBounded([&] {
    gflags::FlagSaver flags;
    FLAGS_vfs_inline_submit = true;
    FLAGS_vfs_inline_completion = true;
    static_cast<CopyMetaSystem&>(*mock_meta_system_).local_ids = true;
    const auto fh = Open(O_WRONLY);
    Write(fh);
    uint64_t written = 0;
    ASSERT_TRUE(
        vfs_->Write(ctx_, kIno, "y", 1, mock_hub_->GetChunkSize(), fh, &written)
            .ok());
    ASSERT_EQ(written, 1u);
    lane_.Stop();

    std::promise<StatusCallback> second;
    std::promise<void> committed;
    EXPECT_CALL(*mock_block_store_, PutAsync)
        .Times(2)
        .WillRepeatedly([&](auto, PutReq req, StatusCallback cb) {
          char byte = 0;
          req.data.CopyTo(&byte, 1);
          if (byte == 'x') return cb(Status::OK());
          EXPECT_EQ(byte, 'y');
          second.set_value(std::move(cb));
        });
    {
      testing::InSequence sequence;
      EXPECT_CALL(*mock_meta_system_, WriteSlice(_, kIno, 0, _, _))
          .WillOnce([&](auto&&...) {
            committed.set_value();
            return Status::OK();
          });
      EXPECT_CALL(*mock_meta_system_, RollbackFile(_, kIno, fh))
          .WillOnce(Return(Status::OK()));
      EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _)).Times(0);
      EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh))
          .WillOnce(Return(Status::OK()));
    }
    std::promise<Status> result;
    auto done = result.get_future();
    vfs_->ReleaseAsync(ctx_, kIno, fh, [&](Status s) { result.set_value(s); });
    auto upload = second.get_future();
    ASSERT_EQ(upload.wait_for(5s), std::future_status::ready);
    ASSERT_EQ(committed.get_future().wait_for(5s), std::future_status::ready);
    upload.get()(Status::IoError("chunk 1 upload"));
    ASSERT_EQ(done.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(done.get().IsIoError());
  });
}

TEST_F(VFSAsyncFlushTest, FlushRollsBackOnBlockingLaneBeforeReply) {
  auto fh = Open(O_RDWR);
  Write(fh);
  std::atomic<bool> rolled_back{false};
  testing::InSequence sequence;
  EXPECT_CALL(*mock_meta_system_, WriteSlice(_, kIno, _, _, _))
      .WillOnce(Return(Status::IoError("writeback")));
  EXPECT_CALL(*mock_meta_system_, RollbackFile(_, kIno, fh))
      .WillOnce([&](auto&&...) {
        EXPECT_TRUE(lane_.IsOnBlockingLane());
        rolled_back = true;
        return Status::OK();
      });
  EXPECT_CALL(*mock_meta_system_, Flush).Times(0);
  EXPECT_TRUE(Await([&](auto cb) {
                vfs_->FlushAsync(ctx_, kIno, fh, [&, cb](Status s) {
                  EXPECT_TRUE(rolled_back.load());
                  cb(std::move(s));
                });
              }).IsIoError());
}

TEST_F(VFSAsyncFlushTest, ReleaseFallsBackToCloseOnBlockingLane) {
  auto fh = Open(O_RDONLY);
  testing::InSequence sequence;
  EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _))
      .WillOnce(testing::DoAll(testing::SetArgPointee<3>(false),
                               Return(Status::OK())));
  EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh)).WillOnce([&](auto&&...) {
    EXPECT_TRUE(lane_.IsOnBlockingLane());
    return Status::IoError("close");
  });
  EXPECT_TRUE(Await([&](auto cb) {
                vfs_->ReleaseAsync(ctx_, kIno, fh, cb);
              }).IsIoError());
  EXPECT_FALSE(handle_manager_->FindHandlerForRelease(fh));
}

TEST_F(VFSAsyncFlushTest, ReleaseClosesInlineWhenBlockingLaneRejects) {
  auto fh = Open(O_RDONLY);
  lane_.Stop();
  testing::InSequence sequence;
  EXPECT_CALL(*mock_meta_system_, TryAsyncClose(_, kIno, fh, _))
      .WillOnce(testing::DoAll(testing::SetArgPointee<3>(false),
                               Return(Status::OK())));
  EXPECT_CALL(*mock_meta_system_, Close(_, kIno, fh))
      .WillOnce(Return(Status::IoError("close")));
  EXPECT_TRUE(Await([&](auto cb) {
                vfs_->ReleaseAsync(ctx_, kIno, fh, cb);
              }).IsIoError());
  EXPECT_FALSE(handle_manager_->FindHandlerForRelease(fh));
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

TEST_F(VFSAsyncFlushTest, AsyncFsyncDoesNotBlockCollidingInoWrite) {
  const Ino kCollidingIno = kIno + 64;
  auto fh1 = Open(O_RDWR);
  uint64_t fh2 = 0;
  ASSERT_TRUE(vfs_->Open(ctx_, kCollidingIno, O_RDWR, &fh2, nullptr).ok());
  Write(fh1);

  std::promise<void> put_started;
  StatusCallback captured_put_cb;
  EXPECT_CALL(*mock_block_store_, PutAsync(_, _, _))
      .WillOnce([&](auto, auto, StatusCallback cb) {
        captured_put_cb = std::move(cb);
        put_started.set_value();
      })
      .RetiresOnSaturation();

  std::promise<Status> fsync_done;
  vfs_->FsyncAsync(ctx_, kIno, 1, fh1,
                   [&](Status s) { fsync_done.set_value(std::move(s)); });
  ASSERT_EQ(put_started.get_future().wait_for(5s), std::future_status::ready);

  // While fh1's async fdatasync is suspended in storage I/O, a write and an
  // async fdatasync on a shard-colliding inode must not block on write_barrier_.
  uint64_t written = 0;
  EXPECT_TRUE(vfs_->Write(ctx_, kCollidingIno, "y", 1, 0, fh2, &written).ok());
  EXPECT_EQ(written, 1u);
  EXPECT_TRUE(
      Await([&](auto cb) { vfs_->FsyncAsync(ctx_, kCollidingIno, 1, fh2, cb); })
          .ok());

  ASSERT_TRUE(captured_put_cb);
  captured_put_cb(Status::OK());
  EXPECT_TRUE(fsync_done.get_future().get().ok());
}

TEST_F(VFSAsyncFlushTest, FlushCompletionCanMutateInodeOnTicketExitAndRetry) {
  RunBounded([&] {
    const auto fh = Open(O_RDWR);
    auto* writer = Writer(fh);
    EXPECT_CALL(*mock_meta_system_, TryFlushLocal(_, kIno, fh, _))
        .Times(6)
        .WillRepeatedly(Return(true));
    EXPECT_CALL(*mock_meta_system_, Write).Times(testing::AnyNumber());
    for (bool contention : {false, true}) {
      for (int operation = 0; operation < 3; ++operation) {
        std::promise<void> entered, resume;
        auto proceed = resume.get_future();
        std::future<void> write;
        FileWriter::WriteTicket ticket;
        if (contention) {
          ticket = writer->AcquireWriteTicket();
        } else {
          EXPECT_CALL(*mock_meta_system_, Write(_, kIno, _, 0, 1, fh))
              .WillOnce([&](auto&&...) {
                entered.set_value();
                proceed.wait();
                return Status::OK();
              })
              .RetiresOnSaturation();
          write = std::async(std::launch::async, [&] { Write(fh); });
          entered.get_future().wait();
          ASSERT_TRUE(handle_manager_->FlushByIno(kIno).ok());
        }
        std::promise<void> done;
        vfs_->FlushAsync(
            std::make_shared<Context>("flush"), kIno, fh, [&](Status s) {
              EXPECT_TRUE(s.ok());
              Attr attr{};
              if (operation == 0) {
                EXPECT_TRUE(
                    vfs_->SetAttr(ctx_, kIno, kSetAttrSize, attr, &attr).ok());
              } else if (operation == 1) {
                auto other = Open(O_RDWR | O_TRUNC);
                EXPECT_TRUE(vfs_->Release(ctx_, kIno, other).ok());
              } else {
                EXPECT_TRUE(vfs_->Fallocate(ctx_, kIno, 0, 0, 4096).ok());
              }
              done.set_value();
            });
        ASSERT_EQ(GateWaiters(writer), 1u);
        if (contention) {
          PauseLastTicketDispatch(std::move(ticket));
          Write(fh);
          EXPECT_TRUE(handle_manager_->FlushByIno(kIno).ok());
        } else {
          resume.set_value();
          write.get();
        }
        ASSERT_EQ(done.get_future().wait_for(0s), std::future_status::ready);
      }
    }
  });
}

TEST_F(VFSAsyncFlushTest, SetSizeWaitsForWriteInvalidation) {
  CheckWriteOrdering([&](uint64_t) {
    Attr attr{};
    EXPECT_TRUE(vfs_->SetAttr(ctx_, kIno, kSetAttrSize, attr, &attr).ok());
  });
}

TEST_F(VFSAsyncFlushTest, OpenTruncWaitsForWriteInvalidation) {
  CheckWriteOrdering([&](uint64_t) { Open(O_WRONLY | O_TRUNC); });
}

TEST_F(VFSAsyncFlushTest, CollapseInvalidatesCachedDataPastNonzeroOffset) {
  constexpr int64_t kChunk = 4 << 20;
  ON_CALL(*mock_hub_, GetFsInfo())
      .WillByDefault(Return(test::MakeTestFsInfo(kChunk, 4096)));
  EXPECT_CALL(*mock_meta_system_, GetAttr(_, kIno, _))
      .WillRepeatedly([](auto, auto, Attr* attr) {
        attr->length = 4 * kChunk;
        return Status::OK();
      });
  auto fh = Open(O_RDONLY);
  auto read = [&](DataBuffer& out) {
    uint64_t bytes = 0;
    ASSERT_TRUE(
        vfs_->Read(ctx_, kIno, &out, 4096, 2 * kChunk, fh, &bytes).ok());
    ASSERT_EQ(bytes, 4096u);
  };
  // Keep the old buffers pinned so a refetch cannot reuse their addresses.
  DataBuffer first, hit, fresh;
  read(first);
  read(hit);
  ASSERT_EQ(first.GatherIOVecs().front().iov_base,
            hit.GatherIOVecs().front().iov_base);
  EXPECT_CALL(*mock_meta_system_,
              Fallocate(_, kIno, FALLOC_FL_COLLAPSE_RANGE, kChunk, kChunk))
      .WillOnce(Return(Status::OK()));
  ASSERT_TRUE(
      vfs_->Fallocate(ctx_, kIno, FALLOC_FL_COLLAPSE_RANGE, kChunk, kChunk)
          .ok());
  read(fresh);
  EXPECT_NE(first.GatherIOVecs().front().iov_base,
            fresh.GatherIOVecs().front().iov_base);
}

TEST_F(VFSAsyncFlushTest, FallocateWaitsForWriteInvalidation) {
  CheckWriteOrdering([&](uint64_t) {
    EXPECT_TRUE(vfs_->Fallocate(ctx_, kIno, 0, 0, 1).ok());
  });
}

TEST_F(VFSAsyncFlushTest, CopyWaitsForDestinationWriteInvalidation) {
  CheckWriteOrdering([&](uint64_t) {
    uint64_t copied;
    EXPECT_TRUE(
        vfs_->CopyFileRange(ctx_, kIno - 1, 0, 0, kIno, 0, 0, 1, 0, &copied)
            .ok());
  });
}

TEST_F(VFSAsyncFlushTest, ConcurrentCopiesOrderAndDeduplicateShards) {
  std::promise<void> start;
  auto ready = start.get_future().share();
  auto copy = [&](Ino src, Ino dst) {
    ready.wait();
    for (int i = 0; i < 100; ++i) {
      uint64_t copied;
      EXPECT_TRUE(
          vfs_->CopyFileRange(ctx_, src, 0, 0, dst, 1, 0, 1, 0, &copied).ok());
      EXPECT_EQ(copied, 1u);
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
