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

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/cleanup_executor.h"
#include "client/vfs/common/completion_lane.h"

namespace dingofs::client::vfs {
namespace {

TEST(CompletionLaneTest, ConcurrentProducersPreserveShardOrder) {
  constexpr int kShards = 4, kProducers = 8, kRounds = 128;
  CompletionLane lane(kShards);
  lane.Start();
  EXPECT_EQ(kShards, lane.NumShards());
  EXPECT_FALSE(lane.IsOnCompletionLane());
  std::array<std::array<int, kProducers>, kShards> next{};
  std::vector<std::thread> producers;
  for (int p = 0; p < kProducers; ++p) {
    producers.emplace_back([&, p] {
      for (int i = 0; i < kRounds; ++i) {
        for (int key = 0; key < kShards; ++key) {
          ASSERT_TRUE(lane.Post(key, [&, key, p, i] {
            EXPECT_TRUE(lane.IsOnCompletionLane());
            EXPECT_EQ(i, next[key][p]++);
          }));
        }
      }
    });
  }
  for (auto& thread : producers) thread.join();
  lane.Stop();
  for (const auto& shard : next) {
    for (int count : shard) EXPECT_EQ(kRounds, count);
  }
  EXPECT_EQ(0, lane.PendingTasks());
  EXPECT_FALSE(lane.Post(0, [] {}));
}

TEST(CompletionLaneTest, CountsBlockedTasksAcrossSixteenIdleWorkers) {
  constexpr int kShards = 16;
  CompletionLane lane(kShards);
  lane.Start();
  for (int round = 0; round < 8; ++round) {
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::array<std::promise<void>, kShards> entered;
    for (int key = 0; key < kShards; ++key) {
      EXPECT_TRUE(lane.Post(key, [&, key, gate] {
        entered[key].set_value();
        gate.wait();
      }));
    }
    for (auto& worker : entered) worker.get_future().wait();
    EXPECT_EQ(kShards, lane.PendingTasks());
    release.set_value();
    while (lane.PendingTasks() != 0) std::this_thread::yield();
  }
  lane.Stop();
}

TEST(CompletionLaneTest, EveryPostRacingWithStopIsAccountedFor) {
  CompletionLane lane(16);
  lane.Start();
  std::atomic<int> executed{0}, accepted{0};
  std::vector<std::thread> producers;
  for (int p = 0; p < 4; ++p) {
    producers.emplace_back([&, p] {
      int key = p;
      while (lane.Post(key, [&] { ++executed; })) {
        ++accepted;
        key = (key + 4) % 16;
      }
    });
  }
  while (accepted.load() < 64) std::this_thread::yield();
  lane.Stop();
  for (auto& producer : producers) producer.join();
  EXPECT_EQ(accepted.load(), executed.load());
  EXPECT_EQ(0, lane.PendingTasks());
}

TEST(CompletionLaneTest, ContinuationCanCrossShardsDuringStop) {
  CompletionLane lane(2);
  lane.Start();
  std::promise<void> entered, resume;
  auto gate = resume.get_future();
  bool continued = false;
  ASSERT_TRUE(lane.Post(0, [&] {
    entered.set_value();
    gate.wait();
    EXPECT_TRUE(lane.PostContinuation(1, [&] { continued = true; }));
  }));
  entered.get_future().wait();
  EXPECT_EQ(1, lane.PendingTasks());
  std::thread stopper([&] { lane.Stop(); });
  while (!lane.IsStopping()) std::this_thread::yield();
  EXPECT_FALSE(lane.Post(1, [] {}));
  resume.set_value();
  stopper.join();
  EXPECT_TRUE(continued);
  EXPECT_FALSE(lane.PostContinuation(0, [] {}));
}

TEST(BlockingLaneTest, MetadataSurvivesIoQueuePressureAndIoDrain) {
  BlockingLane lane(1, 1);
  lane.Start();
  EXPECT_FALSE(lane.IsOnBlockingLane());
  std::promise<void> entered, resume;
  auto gate = resume.get_future();
  ASSERT_TRUE(lane.PostIoProducer([&] {
    EXPECT_TRUE(lane.IsOnBlockingLane());
    entered.set_value();
    gate.wait();
  }));
  entered.get_future().wait();
  int io = 0, metadata = 0;
  EXPECT_TRUE(lane.PostIoProducer([&] { ++io; }));
  EXPECT_FALSE(lane.PostIoProducer([] {}));
  EXPECT_TRUE(lane.PostMetadata([&] { ++metadata; }));
  resume.set_value();
  lane.DrainIoProducers();
  EXPECT_EQ(1, io);
  EXPECT_FALSE(lane.PostIoProducer([] {}));
  EXPECT_TRUE(lane.PostMetadata([&] { ++metadata; }));
  lane.Stop();
  EXPECT_EQ(2, metadata);
  EXPECT_FALSE(lane.PostMetadata([] {}));
}

TEST(CleanupExecutorTest, DrainsFirstCloseErrorAndKeepsMemoryAdmissionOpen) {
  CleanupExecutor executor(1);
  executor.Start();
  EXPECT_FALSE(executor.IsOnCleanupExecutor());
  ASSERT_TRUE(executor.PostClose([&] {
    EXPECT_TRUE(executor.IsOnCleanupExecutor());
    return Status::IoError("first close");
  }));
  ASSERT_TRUE(executor.PostClose([] { return Status::Abort("second close"); }));
  EXPECT_TRUE(executor.DrainAndStopIoPhase().IsIoError());
  EXPECT_FALSE(executor.PostClose([] { return Status::OK(); }));
  bool cleaned = false;
  EXPECT_TRUE(executor.PostMemoryCleanup([&] { cleaned = true; }));
  executor.Stop();
  EXPECT_TRUE(cleaned);
  EXPECT_FALSE(executor.PostMemoryCleanup([] {}));
  EXPECT_TRUE(executor.DrainAndStopIoPhase().IsIoError());
}

}  // namespace
}  // namespace dingofs::client::vfs
