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

#include <gtest/gtest.h>

#include <atomic>
#include <future>
#include <thread>

#include "common/readmempool/read_mem_pool.h"

namespace dingofs {
namespace {

class ReadMemPoolWaiterTest : public ::testing::Test {
 protected:
  ReadMemPool pool{64 << 20};
};

TEST_F(ReadMemPoolWaiterTest, CountsActualCapacityAndWakesOnEitherReturnPath) {
  for (bool external : {false, true}) {
    auto slot = pool.Allocate(external ? 123 : 2 << 20);
    ASSERT_TRUE(slot);
    EXPECT_EQ(slot.capacity(), pool.OutstandingBytes());
    auto ticket = std::make_shared<WaiterTicket>();
    int calls = 0;
    ticket->wake_cb = [&](Status s) {
      ++calls;
      EXPECT_TRUE(s.ok());
      EXPECT_EQ(0u, pool.AsyncWaiterCount());
      EXPECT_FALSE(pool.CancelWaiter(ticket, Status::Abort("late")));
    };
    ASSERT_EQ(WaitResult::kEnqueued, pool.TryEnqueueWaiter(0, ticket, 1));
    EXPECT_EQ(1u, pool.AsyncWaiterCount());
    if (external) {
      pool.ReleaseExternal(slot.Disown());
    } else {
      slot = {};
    }
    EXPECT_EQ(0, pool.OutstandingBytes());
    EXPECT_EQ(1, calls);
  }
}

TEST_F(ReadMemPoolWaiterTest, CancelBeforeEnqueueLeavesTicketUnclaimed) {
  std::atomic<bool> cancelled{true};
  int calls = 0;
  auto ticket = std::make_shared<WaiterTicket>();
  ticket->cancelled = &cancelled;
  ticket->wake_cb = [&](Status) { ++calls; };

  EXPECT_FALSE(pool.CancelWaiter(ticket, Status::Abort("interrupted")));
  EXPECT_FALSE(ticket->claimed.load());
  EXPECT_EQ(0, calls);
  EXPECT_EQ(WaitResult::kCancelled, pool.TryEnqueueWaiter(0, ticket, 1));
  EXPECT_EQ(0u, pool.AsyncWaiterCount());
  EXPECT_EQ(0, calls);
}

TEST_F(ReadMemPoolWaiterTest, AdmissionChecksAndCancellationReturnCapacity) {
  auto ticket = std::make_shared<WaiterTicket>();
  EXPECT_EQ(WaitResult::kProceedNow, pool.TryEnqueueWaiter(0, ticket, 0));
  auto slot = pool.Allocate(4096);
  ASSERT_TRUE(slot);
  std::atomic<bool> cancelled{true};
  ticket->cancelled = &cancelled;
  EXPECT_EQ(WaitResult::kCancelled, pool.TryEnqueueWaiter(0, ticket, 1));
  cancelled = false;
  int calls = 0;
  ticket->wake_cb = [&](Status s) {
    ++calls;
    EXPECT_TRUE(s.IsTimeout());
  };
  ASSERT_EQ(WaitResult::kEnqueued, pool.TryEnqueueWaiter(0, ticket, 1));
  auto next = std::make_shared<WaiterTicket>();
  EXPECT_EQ(WaitResult::kQueueFull, pool.TryEnqueueWaiter(0, next, 1));
  EXPECT_TRUE(pool.CancelWaiter(ticket, Status::Timeout("deadline")));
  EXPECT_EQ(1, calls);
  next->wake_cb = [&](Status s) {
    ++calls;
    EXPECT_TRUE(s.IsAbort());
  };
  ASSERT_EQ(WaitResult::kEnqueued, pool.TryEnqueueWaiter(0, next, 1));
  pool.DrainAsyncWaiters();
  EXPECT_EQ(2, calls);
  EXPECT_EQ(WaitResult::kStopping, pool.TryEnqueueWaiter(0, ticket, 1));
}

TEST_F(ReadMemPoolWaiterTest, RemovingLowestWatermarkRechecksCapacity) {
  auto a = pool.Allocate(2 << 20);
  auto b = pool.Allocate(2 << 20);
  ASSERT_TRUE(a && b);
  auto low = std::make_shared<WaiterTicket>();
  auto high = std::make_shared<WaiterTicket>();
  low->wake_cb = [](Status status) { EXPECT_TRUE(status.IsTimeout()); };
  int wakes = 0;
  high->wake_cb = [&](Status status) {
    ++wakes;
    EXPECT_TRUE(status.ok());
  };
  ASSERT_EQ(WaitResult::kEnqueued, pool.TryEnqueueWaiter(0, low, 2));
  ASSERT_EQ(WaitResult::kEnqueued,
            pool.TryEnqueueWaiter(pool.UsageRatio() / 2, high, 2));
  a = {};
  EXPECT_EQ(0, wakes);
  EXPECT_TRUE(pool.CancelWaiter(low, Status::Timeout("deadline")));
  EXPECT_EQ(1, wakes);
  EXPECT_EQ(0u, pool.AsyncWaiterCount());
}

TEST_F(ReadMemPoolWaiterTest, RegisterRacingWithFreeNeverMissesCapacity) {
  for (int i = 0; i < 100; ++i) {
    auto slot = pool.Allocate(4096);
    ASSERT_TRUE(slot);
    auto ticket = std::make_shared<WaiterTicket>();
    std::atomic<int> wakes{0};
    ticket->wake_cb = [&](Status s) {
      EXPECT_TRUE(s.ok());
      ++wakes;
    };
    std::thread release([&] { slot = {}; });
    auto result = pool.TryEnqueueWaiter(0, ticket, 1);
    release.join();
    ASSERT_TRUE(result == WaitResult::kProceedNow ||
                result == WaitResult::kEnqueued);
    EXPECT_EQ(result == WaitResult::kEnqueued ? 1 : 0, wakes.load());
    ASSERT_EQ(0u, pool.AsyncWaiterCount());
  }
}

TEST_F(ReadMemPoolWaiterTest, FreeCancelAndDrainClaimExactlyOnce) {
  auto slot = pool.Allocate(4096);
  ASSERT_TRUE(slot);
  auto ticket = std::make_shared<WaiterTicket>();
  std::atomic<int> calls{0};
  ticket->wake_cb = [&](Status) { ++calls; };
  ASSERT_EQ(WaitResult::kEnqueued, pool.TryEnqueueWaiter(0, ticket, 1));
  std::promise<void> start;
  auto gate = start.get_future().share();
  std::thread cancel([&] {
    gate.wait();
    pool.CancelWaiter(ticket, Status::Timeout("deadline"));
  });
  std::thread drain([&] {
    gate.wait();
    pool.DrainAsyncWaiters();
  });
  start.set_value();
  slot = {};
  cancel.join();
  drain.join();
  EXPECT_EQ(1, calls.load());
  EXPECT_EQ(0u, pool.AsyncWaiterCount());
}

}  // namespace
}  // namespace dingofs
