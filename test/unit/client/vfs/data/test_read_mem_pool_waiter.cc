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

#include <absl/synchronization/barrier.h>
#include <gtest/gtest.h>

#include <atomic>
#include <future>
#include <thread>
#include <vector>

#include "common/readmempool/read_mem_pool.h"

namespace dingofs {
namespace {

static_assert(alignof(ReadMemPool) >= 64);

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

TEST_F(ReadMemPoolWaiterTest, WakeBudgetTracksFreedBytesAndRelaysUnusedSpace) {
  constexpr size_t kPage = 4096;
  constexpr size_t kWaiters = 500;
  size_t wakes = 0;
  std::vector<ReadBuf> slots;
  while (pool.UsageRatio() <= 0.5) {
    slots.push_back(pool.Allocate(kPage));
    ASSERT_TRUE(slots.back());
  }
  for (size_t i = 0; i < kWaiters; ++i) {
    auto ticket = std::make_shared<WaiterTicket>();
    ticket->requested_bytes = kPage;
    ticket->wake_cb = [&, i](Status s) {
      if (s.IsAbort()) return;
      EXPECT_TRUE(s.ok());
      EXPECT_EQ(wakes++, i);
    };
    ASSERT_EQ(WaitResult::kEnqueued,
              pool.TryEnqueueWaiter(0.5, std::move(ticket), kWaiters));
  }

  // Admission requires usage strictly above the watermark.
  slots.pop_back();
  ASSERT_EQ(pool.UsageRatio(), 0.5);
  ASSERT_EQ(wakes, 1u);
  slots.pop_back();
  EXPECT_EQ(pool.OutstandingBytes(), pool.TotalSize() / 2 - kPage);
  EXPECT_EQ(wakes, 3u);  // Just two more for the single page below the limit.
  pool.RelayWaiters();
  EXPECT_EQ(wakes, 5u);
  EXPECT_EQ(pool.AsyncWaiterCount(), kWaiters - wakes);
  pool.DrainAsyncWaiters();
}

TEST_F(ReadMemPoolWaiterTest, ReverseCancellationPreservesFifoAndOwnership) {
  constexpr size_t kPairs = 4096;
  auto slot = pool.Allocate(4096);
  ASSERT_TRUE(slot);
  std::vector<std::shared_ptr<WaiterTicket>> cancel;
  size_t cancelled = 0, woken = 0;
  for (size_t i = 0; i < kPairs; ++i) {
    auto keep = std::make_shared<WaiterTicket>();
    keep->wake_cb = [&, i](Status s) {
      EXPECT_TRUE(s.ok());
      EXPECT_EQ(woken++, i);
    };
    ASSERT_EQ(WaitResult::kEnqueued,
              pool.TryEnqueueWaiter(0, std::move(keep), 2 * kPairs));
    auto ticket = std::make_shared<WaiterTicket>();
    ticket->wake_cb = [&](Status s) {
      EXPECT_TRUE(s.IsAbort());
      ++cancelled;
    };
    ASSERT_EQ(WaitResult::kEnqueued,
              pool.TryEnqueueWaiter(0, ticket, 2 * kPairs));
    cancel.push_back(std::move(ticket));
  }
  const auto abort = Status::Abort("cancel");
  for (auto it = cancel.rbegin(); it != cancel.rend(); ++it) {
    ASSERT_TRUE(pool.CancelWaiter(*it, abort));
    EXPECT_FALSE(pool.CancelWaiter(*it, abort));
  }
  EXPECT_EQ(cancelled, kPairs);
  EXPECT_EQ(woken, 0u);
  EXPECT_EQ(pool.AsyncWaiterCount(), kPairs);
  slot.Reset();
  EXPECT_EQ(woken, kPairs);
  EXPECT_EQ(pool.AsyncWaiterCount(), 0u);
}

TEST_F(ReadMemPoolWaiterTest, LaterLowWatermarkDoesNotDelayFrontWaiter) {
  int first = 0, second = 0;
  auto base = pool.Allocate(32 << 20);
  auto middle = pool.Allocate(8 << 20);
  auto extra = pool.Allocate(4 << 20);
  auto top = pool.Allocate(16 << 20);
  ASSERT_TRUE(base && middle && extra && top);
  auto high = std::make_shared<WaiterTicket>();
  auto low = std::make_shared<WaiterTicket>();
  high->wake_cb = [&](Status s) {
    EXPECT_TRUE(s.ok());
    ++first;
  };
  low->wake_cb = [&](Status s) {
    EXPECT_TRUE(s.ok());
    ++second;
  };
  ASSERT_EQ(WaitResult::kEnqueued, pool.TryEnqueueWaiter(0.8, high, 2));
  ASSERT_EQ(WaitResult::kEnqueued, pool.TryEnqueueWaiter(0.5, low, 2));
  top.Reset();  // 44/64, approximately 0.7
  EXPECT_EQ(first, 1);
  EXPECT_EQ(second, 0);
  EXPECT_EQ(pool.AsyncWaiterCount(), 1u);
  middle.Reset();
  EXPECT_EQ(second, 0);
  extra.Reset();  // 32/64
  EXPECT_EQ(first, 1);
  EXPECT_EQ(second, 1);
  EXPECT_EQ(pool.AsyncWaiterCount(), 0u);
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

TEST_F(ReadMemPoolWaiterTest,
       CancelLowestWatermarkRacingWithFreeWakesRemainingWaiter) {
  std::atomic<int> wakes{0};
  auto held = pool.Allocate(2 << 20);
  ASSERT_TRUE(held);
  const double high_watermark = pool.UsageRatio() * 1.5;
  for (int i = 0; i < 200; ++i) {
    SCOPED_TRACE(i);
    auto slot = pool.Allocate(2 << 20);
    ASSERT_TRUE(slot);
    auto low = std::make_shared<WaiterTicket>();
    auto high = std::make_shared<WaiterTicket>();
    low->wake_cb = [](Status s) { EXPECT_TRUE(s.IsTimeout()); };
    wakes = 0;
    high->wake_cb = [&](Status s) {
      EXPECT_TRUE(s.ok());
      ++wakes;
    };
    ASSERT_EQ(WaitResult::kEnqueued, pool.TryEnqueueWaiter(0, low, 2));
    ASSERT_EQ(WaitResult::kEnqueued,
              pool.TryEnqueueWaiter(high_watermark, high, 2));

    absl::Barrier start(2);
    std::thread cancel([&] {
      start.Block();
      EXPECT_TRUE(pool.CancelWaiter(low, Status::Timeout("deadline")));
    });
    start.Block();
    slot.Reset();
    cancel.join();
    // Check before freeing the held buffer can trigger another wake.
    ASSERT_EQ(wakes.load(), 1);
    ASSERT_EQ(pool.AsyncWaiterCount(), 0u);
  }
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
