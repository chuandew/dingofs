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

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "common/sync_point.h"
#include "test/unit/common/writemempool/write_mem_pool_test_peer.h"
#include "utils/scoped_cleanup.h"

namespace dingofs {

namespace {

using namespace std::chrono_literals;

class CountingObserver : public WritePressureObserver {
 public:
  void OnWritePressure() override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++event_count_;
    cv_.notify_all();
  }

  bool WaitForEvent() {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, 5s, [this] { return event_count_ != 0; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  int event_count_{0};
};

class BlockingObserver : public WritePressureObserver {
 public:
  void OnWritePressure() override {
    std::unique_lock<std::mutex> lock(mutex_);
    entered_ = true;
    cv_.notify_all();
    cv_.wait(lock, [this] { return released_; });
  }

  bool WaitUntilEntered() {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, 5s, [this] { return entered_; });
  }

  void Release() {
    std::lock_guard<std::mutex> lock(mutex_);
    released_ = true;
    cv_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool entered_{false};
  bool released_{false};
};

TEST(WriteMemPoolDeathTest, RejectsZeroPageSizeBeforeDivision) {
  EXPECT_DEATH({ WriteMemPool pool(4096, 0); }, "page_size > 0");
}

TEST(WriteMemPoolDeathTest, RejectsCapacitySmallerThanOnePage) {
  EXPECT_DEATH({ WriteMemPool pool(4096, 8192); }, "total_bytes >= page_size");
}

TEST(WriteMemPoolDeathTest, RejectsNonIntegralPageCapacity) {
  EXPECT_DEATH({ WriteMemPool pool(10 * 1024, 4096); }, "exact multiple");
}

TEST(WriteMemPoolTest, GeometryAndCreditAccounting) {
  constexpr int64_t kPage = 4096;
  WriteMemPool pool(kPage * 4, kPage);
  EXPECT_EQ(pool.GetPageSize(), kPage);
  EXPECT_EQ(pool.GetTotalBytes(), kPage * 4);
  EXPECT_EQ(pool.BufferCount(), 4);
  EXPECT_EQ(pool.TotalSize(), kPage * 4);
  EXPECT_NE(pool.BaseAddr(), nullptr);

  {
    WriteCredit credit;
    ASSERT_TRUE(pool.Reserve(2, &credit).ok());
    EXPECT_EQ(credit.Remaining(), 2);
    EXPECT_EQ(pool.GetUsedBytes(), kPage * 2);
  }
  EXPECT_EQ(pool.GetUsedBytes(), 0);
}

TEST(WriteMemPoolTest, ZeroPageOperations) {
  WriteMemPool pool(4096, 4096);
  WriteCredit credit;
  auto check_no_op = [&] {
    const auto used = pool.GetUsedBytes();
    EXPECT_TRUE(pool.Reserve(0, &credit).ok());
    EXPECT_TRUE(pool.TryReserve(0, &credit).ok());
    EXPECT_TRUE(pool.Allocate(&credit, nullptr, 0).ok());
    EXPECT_TRUE(credit.Empty());
    EXPECT_EQ(pool.GetUsedBytes(), used);
  };
  check_no_op();

  WriteCredit held;
  ASSERT_TRUE(pool.Reserve(1, &held).ok());
  pool.Close();
  check_no_op();
  EXPECT_TRUE(pool.Reserve(1, &credit).IsStop());
  EXPECT_TRUE(pool.TryReserve(1, &credit).IsStop());

  char* stolen = WriteMemPoolTestPeer::RemovePhysicalPage(&pool);
  char* page;
  EXPECT_TRUE(pool.Allocate(&held, &page, 1).IsInternal());
  check_no_op();
  EXPECT_TRUE(pool.Allocate(&held, nullptr, 0).ok());
  EXPECT_EQ(held.Remaining(), 1);
  EXPECT_TRUE(pool.Reserve(1, &credit).IsInternal());
  EXPECT_TRUE(pool.TryReserve(1, &credit).IsInternal());
  held.Reset();
  WriteMemPoolTestPeer::ReturnPhysicalPage(&pool, stolen);
}

TEST(WriteMemPoolTest, MoveAndResetAcrossPools) {
  static_assert(sizeof(WriteCredit) == 16);
  WriteMemPool first(8192, 4096);
  WriteMemPool second(8192, 4096);
  WriteCredit a, b;
  ASSERT_TRUE(first.Reserve(2, &a).ok());
  ASSERT_TRUE(second.TryReserve(1, &b).ok());
  WriteCredit moved(std::move(a));
  EXPECT_TRUE(a.Empty());
  b = std::move(moved);
  EXPECT_TRUE(moved.Empty());
  EXPECT_TRUE(first.Owns(b));
  EXPECT_EQ(second.GetUsedBytes(), 0);
  auto& self = b;
  b = std::move(self);
  EXPECT_EQ(b.Remaining(), 2);
  EXPECT_EQ(first.GetUsedBytes(), 8192);
  b.Reset();
  b.Reset();
  EXPECT_FALSE(first.Owns(b));
  EXPECT_EQ(first.GetUsedBytes(), 0);
}

TEST(WriteMemPoolTest, AllocateTransfersPageOwnership) {
  constexpr int64_t kPage = 4096;
  WriteMemPool pool(kPage * 2, kPage);
  char* page = nullptr;
  {
    WriteCredit credit;
    ASSERT_TRUE(pool.Reserve(1, &credit).ok());
    ASSERT_TRUE(pool.Allocate(&credit, &page, 1).ok());
    EXPECT_TRUE(credit.Empty());
  }
  EXPECT_EQ(pool.GetUsedBytes(), kPage);
  pool.Release(&page, 1);
  EXPECT_EQ(pool.GetUsedBytes(), 0);
}

TEST(WriteMemPoolTest, RemovingObserverWaitsForInFlightNotification) {
  constexpr int64_t kPage = 4096;
  WriteMemPool pool(kPage, kPage);
  BlockingObserver observer;
  pool.SetPressureObserver(&observer);

  WriteCredit held;
  ASSERT_TRUE(pool.Reserve(1, &held).ok());
  auto blocked = std::async(std::launch::async, [&] {
    WriteCredit credit;
    return pool.Reserve(1, &credit);
  });
  if (!observer.WaitUntilEntered()) {
    observer.Release();
    pool.Close();
    FAIL() << "pressure notification did not start";
  }

  std::promise<void> unregister_started;
  auto unregister = std::async(std::launch::async, [&] {
    unregister_started.set_value();
    pool.SetPressureObserver(nullptr);
  });
  unregister_started.get_future().wait();
  EXPECT_EQ(unregister.wait_for(50ms), std::future_status::timeout);

  observer.Release();
  EXPECT_EQ(unregister.wait_for(5s), std::future_status::ready);
  unregister.get();

  pool.Close();
  EXPECT_TRUE(blocked.get().IsStop());
}

TEST(WriteMemPoolTest, TryReserveIsExactAndDoesNotBypassWaiter) {
  constexpr int64_t kPage = 4096;
  WriteMemPool pool(kPage * 2, kPage);
  CountingObserver observer;
  pool.SetPressureObserver(&observer);

  WriteCredit held;
  ASSERT_TRUE(pool.Reserve(2, &held).ok());

  auto blocked = std::async(std::launch::async, [&] {
    WriteCredit credit;
    return pool.Reserve(2, &credit);
  });
  ASSERT_TRUE(observer.WaitForEvent());

  WriteCredit opportunistic;
  Status s = pool.TryReserve(1, &opportunistic);
  EXPECT_TRUE(s.IsNotFit()) << s.ToString();

  held = WriteCredit();
  EXPECT_TRUE(blocked.get().ok());
  pool.SetPressureObserver(nullptr);
}

TEST(WriteMemPoolTest, UnmaterializedCreditDestructionGrantsWaitingAllocation) {
  WriteMemPool pool(4096, 4096);
  CountingObserver observer;
  pool.SetPressureObserver(&observer);
  std::optional<WriteCredit> held(std::in_place);
  ASSERT_TRUE(pool.Reserve(1, &*held).ok());
  auto waiter = std::async(std::launch::async, [&]() -> Status {
    WriteCredit credit;
    DINGOFS_RETURN_NOT_OK(pool.Reserve(1, &credit));
    char* page;
    DINGOFS_RETURN_NOT_OK(pool.Allocate(&credit, &page, 1));
    pool.Release(&page, 1);
    return Status::OK();
  });
  EXPECT_TRUE(observer.WaitForEvent());
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), 1);
  held.reset();
  EXPECT_TRUE(waiter.get().ok());
  pool.SetPressureObserver(nullptr);
  EXPECT_EQ(pool.GetUsedBytes(), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), 1);
}

TEST(WriteMemPoolTest, FifoHeadIsNotBypassedBySmallerRequest) {
  constexpr int64_t kPage = 4096;
  WriteMemPool pool(kPage * 3, kPage);
  CountingObserver observer;
  pool.SetPressureObserver(&observer);

  WriteCredit initial;
  ASSERT_TRUE(pool.Reserve(3, &initial).ok());
  std::array<char*, 3> pages{};
  ASSERT_TRUE(pool.Allocate(&initial, pages.data(), pages.size()).ok());

  std::promise<void> first_acquired;
  auto first_acquired_future = first_acquired.get_future();
  std::promise<void> release_first;
  auto release_first_future = release_first.get_future();
  auto first = std::async(std::launch::async, [&] {
    WriteCredit credit;
    Status s = pool.Reserve(2, &credit);
    first_acquired.set_value();
    release_first_future.wait();
    return s;
  });
  ASSERT_TRUE(observer.WaitForEvent());

  auto second = std::async(std::launch::async, [&] {
    WriteCredit credit;
    return pool.Reserve(1, &credit);
  });

  pool.Release(pages.data(), 1);
  EXPECT_EQ(second.wait_for(50ms), std::future_status::timeout);

  pool.Release(pages.data() + 1, 1);
  ASSERT_EQ(first_acquired_future.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(second.wait_for(50ms), std::future_status::timeout);
  release_first.set_value();
  EXPECT_TRUE(first.get().ok());
  EXPECT_TRUE(second.get().ok());

  pool.Release(pages.data() + 2, 1);
  pool.SetPressureObserver(nullptr);
}

TEST(WriteMemPoolTest, CloseWakesQueuedReserveAndRejectsNewAdmission) {
  constexpr int64_t kPage = 4096;
  WriteMemPool pool(kPage, kPage);
  CountingObserver observer;
  pool.SetPressureObserver(&observer);
  WriteCredit held;
  ASSERT_TRUE(pool.Reserve(1, &held).ok());

  auto blocked = std::async(std::launch::async, [&] {
    WriteCredit credit;
    return pool.Reserve(1, &credit);
  });
  ASSERT_TRUE(observer.WaitForEvent());
  pool.Close();

  Status waiting = blocked.get();
  EXPECT_TRUE(waiting.IsStop()) << waiting.ToString();
  WriteCredit rejected;
  EXPECT_TRUE(pool.Reserve(1, &rejected).IsStop());
}

TEST(WriteMemPoolTest, OversizedRequestsFailWithoutQueueing) {
  WriteMemPool pool(2 * 4096, 4096);
  WriteCredit credit;
  EXPECT_TRUE(pool.Reserve(3, &credit).IsNoSpace());
  EXPECT_TRUE(pool.TryReserve(3, &credit).IsNotFit());
  EXPECT_FALSE(pool.IsPressured());
}

TEST(WriteMemPoolTest, ConcurrentReserveAndReleaseReturnsToZero) {
  constexpr int kThreads = 16;
  constexpr int kIterations = 2000;
  constexpr int64_t kPage = 4096;
  WriteMemPool pool(kThreads * kPage, kPage);

  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      for (int j = 0; j < kIterations; ++j) {
        WriteCredit credit;
        Status status = pool.Reserve(1, &credit);
        ASSERT_TRUE(status.ok()) << status.ToString();
      }
    });
  }
  for (auto& thread : threads) thread.join();
  EXPECT_EQ(pool.GetUsedBytes(), 0);
}

TEST(WriteMemPoolTest, ReleaseAfterCloseRestoresAccounting) {
  constexpr int64_t kPage = 4096;
  WriteMemPool pool(2 * kPage, kPage);
  WriteCredit credit;
  ASSERT_TRUE(pool.Reserve(2, &credit).ok());
  std::array<char*, 2> pages{};
  pool.Close();
  ASSERT_TRUE(pool.Allocate(&credit, pages.data(), pages.size()).ok());
  pool.Release(pages.data(), pages.size());

  EXPECT_EQ(pool.GetUsedBytes(), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), 2);
  WriteCredit rejected;
  EXPECT_TRUE(pool.TryReserve(1, &rejected).IsStop());
}

TEST(WriteMemPoolTest, AllocateOverlappingCloseCompletesCleanly) {
#ifndef NDEBUG
  WriteMemPool pool(4096, 4096);
  WriteCredit credit;
  ASSERT_TRUE(pool.Reserve(1, &credit).ok());
  std::promise<void> entered, resume;
  auto gate = resume.get_future();
  auto* sp = SyncPoint::GetInstance();
  sp->SetCallBack("WritePagePool::RequireBatchExact:after_enter", [&](void*) {
    entered.set_value();
    gate.wait();
  });
  sp->EnableProcessing();
  SCOPED_CLEANUP({
    sp->DisableProcessing();
    sp->ClearAllCallBacks();
  });

  char* page = nullptr;
  auto allocation = std::async(
      std::launch::async, [&] { return pool.Allocate(&credit, &page, 1); });
  EXPECT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
  pool.Close();
  resume.set_value();
  ASSERT_TRUE(allocation.get().ok());
  EXPECT_TRUE(credit.Empty());
  pool.Release(&page, 1);
  EXPECT_EQ(pool.GetUsedBytes(), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), pool.BufferCount());
  EXPECT_TRUE(pool.TryReserve(1, &credit).IsStop());
#else
  GTEST_SKIP() << "Allocate/Close overlap requires TEST_SYNC_POINT.";
#endif
}

TEST(WriteMemPoolTest, ClosePreservesUnmaterializedCredit) {
  WriteMemPool pool(4096, 4096);
  {
    WriteCredit held, rejected;
    ASSERT_TRUE(pool.Reserve(1, &held).ok());
    pool.Close();
    EXPECT_TRUE(pool.Reserve(1, &rejected).IsStop());
    EXPECT_TRUE(pool.TryReserve(1, &rejected).IsStop());
    EXPECT_EQ(pool.GetUsedBytes(), 4096);
    EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), 1);
  }
  EXPECT_EQ(pool.GetUsedBytes(), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), 1);
}

TEST(WriteMemPoolTest, ConcurrentPhysicalShortWakesWaiters) {
  constexpr size_t kWorkers = 8;
  WriteMemPool pool(kWorkers * 4096, 4096);
  CountingObserver observer;
  pool.SetPressureObserver(&observer);
  std::array<char*, kWorkers> stolen;
  std::array<WriteCredit, kWorkers> credits;
  for (size_t i = 0; i < kWorkers; ++i) {
    ASSERT_TRUE(pool.Reserve(1, &credits[i]).ok());
    stolen[i] = WriteMemPoolTestPeer::RemovePhysicalPage(&pool);
  }
  WriteCredit rejected;
  auto waiter = std::async(std::launch::async,
                           [&] { return pool.Reserve(1, &rejected); });
  EXPECT_TRUE(observer.WaitForEvent());
#ifndef NDEBUG
  // Both workers must pass Allocate's broken-state check before either fails.
  std::atomic<int> entered{0};
  auto* sp = SyncPoint::GetInstance();
  sp->SetCallBack("WritePagePool::RequireBatchExact:after_enter", [&](void*) {
    ++entered;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (entered.load() < 2) {
      if (std::chrono::steady_clock::now() >= deadline) {
        ADD_FAILURE() << "a second materializer did not enter";
        return;
      }
      std::this_thread::yield();
    }
  });
  sp->EnableProcessing();
  SCOPED_CLEANUP({
    sp->DisableProcessing();
    sp->ClearAllCallBacks();
  });
#endif
  std::promise<void> start;
  auto gate = start.get_future().share();
  std::vector<std::future<Status>> results;
  for (auto& credit : credits) {
    results.push_back(std::async(std::launch::async, [&, gate] {
      gate.wait();
      char* page;
      return pool.Allocate(&credit, &page, 1);
    }));
  }
  start.set_value();
  for (auto& result : results) EXPECT_TRUE(result.get().IsInternal());
#ifndef NDEBUG
  EXPECT_GE(entered.load(), 2);
#endif
  const auto waiter_status = waiter.wait_for(5s);
  if (waiter_status != std::future_status::ready) pool.Close();
  ASSERT_EQ(waiter_status, std::future_status::ready);
  EXPECT_TRUE(waiter.get().IsInternal());
  EXPECT_TRUE(pool.TryReserve(1, &rejected).IsInternal());
  for (auto& credit : credits) {
    EXPECT_EQ(credit.Remaining(), 1);
    credit.Reset();
  }
  for (char* page : stolen)
    WriteMemPoolTestPeer::ReturnPhysicalPage(&pool, page);
  pool.SetPressureObserver(nullptr);
  EXPECT_EQ(pool.GetUsedBytes(), 0);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), kWorkers);
}

TEST(WriteMemPoolTest, StablePhysicalShortBreaksPool) {
  constexpr int64_t kPage = 4096;
  WriteMemPool pool(2 * kPage, kPage);
  char* stolen = WriteMemPoolTestPeer::RemovePhysicalPage(&pool);

  WriteCredit credit;
  ASSERT_TRUE(pool.Reserve(2, &credit).ok());
  std::array<char*, 2> pages;
  Status status = pool.Allocate(&credit, pages.data(), 2);
  EXPECT_TRUE(status.IsInternal()) << status.ToString();
  EXPECT_EQ(credit.Remaining(), 2);
  credit.Reset();
  EXPECT_EQ(pool.GetUsedBytes(), 0);

  WriteCredit rejected;
  EXPECT_TRUE(pool.Reserve(1, &rejected).IsInternal());
  WriteMemPoolTestPeer::ReturnPhysicalPage(&pool, stolen);
  EXPECT_EQ(WriteMemPoolTestPeer::FreePhysicalPages(&pool), pool.BufferCount());
}

}  // namespace
}  // namespace dingofs
