// Copyright (c) 2026 dingodb.com, Inc.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <set>
#include <vector>

#include "client/vfs/metasystem/mds/id_cache.h"

namespace dingofs::client::vfs::meta {
namespace {

using namespace std::chrono_literals;

TEST(IdCacheTest, TryGenIDLocalDoesNotBlockDuringSlowRefillRpc) {
  std::promise<void> entered, resume;
  int calls = 0;
  IdCache cache(
      "slice",
      [&](uint32_t size, uint64_t* id) {
        EXPECT_EQ(size, 10u);
        if (++calls == 1) {
          *id = 1;
        } else {
          entered.set_value();
          resume.get_future().wait();
          *id = 11;
        }
        return Status::OK();
      },
      10);

  uint64_t id = 0;
  ASSERT_TRUE(cache.GenID(id));
  ASSERT_EQ(id, 1u);
  for (uint64_t expected = 2; expected <= 5; ++expected) {
    ASSERT_TRUE(cache.TryGenIDLocal(id));
    EXPECT_EQ(id, expected);
  }

  auto refill =
      std::async(std::launch::async, [&] { return cache.GenID(8, id); });
  EXPECT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
  auto local = std::async(std::launch::async, [&] {
    uint64_t cached = 0;
    for (uint64_t expected = 6; expected <= 10; ++expected) {
      EXPECT_TRUE(cache.TryGenIDLocal(cached));
      EXPECT_EQ(cached, expected);
    }
    EXPECT_FALSE(cache.TryGenIDLocal(cached));
  });
  EXPECT_EQ(local.wait_for(5s), std::future_status::ready);
  resume.set_value();
  local.get();
  ASSERT_TRUE(refill.get());
  EXPECT_EQ(id, 11u);
  EXPECT_TRUE(cache.TryGenIDLocal(id));
  EXPECT_EQ(id, 19u);
}

TEST(IdCacheTest, ConcurrentGenIDOnExhaustedCacheCoalescesToSingleRpc) {
  constexpr int kCallers = 16;
  std::promise<void> start, all_calling;
  auto start_gate = start.get_future().share();
  auto rpc_gate = all_calling.get_future().share();
  std::atomic<int> calls{0};
  IdCache cache(
      "slice",
      [&](uint32_t size, uint64_t* id) {
        EXPECT_EQ(size, 100u);
        *id = 1 + calls.fetch_add(1) * size;
        rpc_gate.wait();
        return Status::OK();
      },
      100);

  std::atomic<int> calling{0};
  std::vector<std::future<uint64_t>> results;
  for (int i = 0; i < kCallers; ++i) {
    results.push_back(std::async(std::launch::async, [&] {
      start_gate.wait();
      if (++calling == kCallers) all_calling.set_value();
      uint64_t id = 0;
      EXPECT_TRUE(cache.GenID(1, id));
      return id;
    }));
  }
  start.set_value();

  std::set<uint64_t> ids;
  for (auto& result : results) ids.insert(result.get());
  EXPECT_EQ(calls.load(), 1);
  EXPECT_EQ(ids.size(), kCallers);
  EXPECT_EQ(*ids.begin(), 1u);
  EXPECT_EQ(*ids.rbegin(), kCallers);
}

TEST(IdCacheTest, LargeRequestPreservesExistingCachedRange) {
  uint64_t next = 10;
  IdCache cache(
      "slice",
      [&](uint32_t size, uint64_t* start) {
        *start = next;
        next += size;
        return Status::OK();
      },
      4);

  uint64_t id = 0;
  ASSERT_TRUE(cache.GenID(id));
  EXPECT_EQ(id, 10u);
  ASSERT_TRUE(cache.GenID(5, id));
  EXPECT_EQ(id, 14u);
  for (uint64_t expected = 11; expected < 14; ++expected) {
    ASSERT_TRUE(cache.TryGenIDLocal(id));
    EXPECT_EQ(id, expected);
  }
  EXPECT_FALSE(cache.TryGenIDLocal(id));
}

TEST(IdCacheTest, RejectsZeroOrOverflowAllocStart) {
  constexpr auto kMax = std::numeric_limits<uint64_t>::max();
  uint64_t start = 0;
  IdCache cache(
      "slice",
      [&](uint32_t, uint64_t* id) {
        *id = start;
        return Status::OK();
      },
      2);

  uint64_t id = 0;
  EXPECT_FALSE(cache.GenID(id));
  EXPECT_FALSE(cache.TryGenIDLocal(id));
  start = kMax - 1;
  EXPECT_FALSE(cache.GenID(id));
  EXPECT_FALSE(cache.TryGenIDLocal(id));
  start = kMax - 2;
  ASSERT_TRUE(cache.GenID(id));
  EXPECT_EQ(id, start);
  ASSERT_TRUE(cache.TryGenIDLocal(id));
  EXPECT_EQ(id, kMax - 1);
  EXPECT_FALSE(cache.TryGenIDLocal(id));
}

TEST(IdCacheTest, FailedRpcLeavesCacheCleanAndRetryable) {
  int calls = 0;
  IdCache cache(
      "slice",
      [&](uint32_t, uint64_t* id) {
        if (++calls == 1) return Status::IoError("allocation failed");
        *id = 42;
        return Status::OK();
      },
      2);

  uint64_t id = 0;
  EXPECT_FALSE(cache.GenID(id));
  EXPECT_FALSE(cache.TryGenIDLocal(id));
  EXPECT_TRUE(cache.GenID(id));
  EXPECT_EQ(id, 42u);
  EXPECT_TRUE(cache.TryGenIDLocal(id));
  EXPECT_EQ(id, 43u);
  EXPECT_FALSE(cache.TryGenIDLocal(id));
  EXPECT_EQ(calls, 2);
}

}  // namespace
}  // namespace dingofs::client::vfs::meta
