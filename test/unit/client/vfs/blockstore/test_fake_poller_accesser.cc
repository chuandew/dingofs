// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <array>
#include <future>
#include <set>
#include <thread>

#include "common/blockaccess/block_accesser.h"
#include "common/blockaccess/fake/fake_poller_accesser.h"

namespace dingofs::blockaccess {
using namespace std::chrono_literals;

TEST(FakePollerAccesserTest, ConcurrentOperationsShareFourPollers) {
  FakePollerAccesser accesser(4, 0);
  ASSERT_TRUE(accesser.Init());
  EXPECT_EQ(accesser.GetCallbackDomain(), CallbackDomain::kPollerSensitive);
  const auto payload = PutPayload::Build({{"x", 1}});
  constexpr int kProducers = 8;
  constexpr int kRounds = 32;
  std::mutex mu;
  std::set<std::thread::id> pollers;
  int completed = 0;
  auto complete = [&](const auto& op) {
    EXPECT_TRUE(op->status.ok());
    std::lock_guard<std::mutex> lock(mu);
    pollers.insert(std::this_thread::get_id());
    ++completed;
  };
  std::vector<std::thread> producers;
  for (int i = 0; i < kProducers; ++i) {
    producers.emplace_back([&] {
      for (int round = 0; round < kRounds; ++round) {
        auto put = std::make_shared<PutObjectAsyncContext>("k", payload);
        put->cb = complete;
        accesser.AsyncPut("k", put);
        auto get = std::make_shared<GetObjectAsyncContext>("k");
        get->len = 32;
        get->cb = [&](const auto& op) {
          EXPECT_EQ(op->actual_len, 32u);
          complete(op);
        };
        accesser.AsyncGet("k", get);
        auto del = std::make_shared<DeleteObjectAsyncContext>("k");
        del->cb = complete;
        accesser.AsyncDelete("k", del);
        auto batch = std::make_shared<BatchDeleteObjectAsyncContext>(
            std::list<std::string>{"k"});
        batch->cb = complete;
        accesser.AsyncBatchDelete(batch->origin_keys, batch);
      }
    });
  }
  for (auto& producer : producers) producer.join();
  EXPECT_TRUE(accesser.Destroy());
  EXPECT_EQ(pollers.size(), 4u);
  EXPECT_EQ(completed, kProducers * kRounds * 4);
}

TEST(FakePollerAccesserTest, RacingDestroyDeliversEachSubmissionExactlyOnce) {
  constexpr int kProducers = 8, kRounds = 64;
  for (auto latency_us : {0, 1000}) {
    FakePollerAccesser accesser(4, latency_us);
    ASSERT_TRUE(accesser.Init());
    std::array<std::atomic<int>, kProducers * kRounds> calls;
    for (auto& count : calls) count.store(0);
    std::atomic<int> ready{0};
    std::promise<void> start;
    auto gate = start.get_future().share();
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p) {
      producers.emplace_back([&, p] {
        for (int i = 0; i < kRounds; ++i) {
          auto op = std::make_shared<GetObjectAsyncContext>("key");
          op->cb = [&, slot = p * kRounds + i](const auto& ctx) {
            EXPECT_TRUE(ctx->status.ok() || ctx->status.IsAbort());
            ++calls[slot];
          };
          accesser.AsyncGet("key", op);
          if (i == kRounds / 2) {
            ++ready;
            gate.wait();
          }
        }
      });
    }
    while (ready.load() < kProducers) std::this_thread::yield();
    start.set_value();
    EXPECT_TRUE(accesser.Destroy());
    for (auto& producer : producers) producer.join();
    for (auto& count : calls) EXPECT_EQ(1, count.load());
  }
}

TEST(FakePollerAccesserTest, DelayedSubmissionsProceedWhilePollerIsBusy) {
  FakePollerAccesser accesser(0, 2000);
  ASSERT_TRUE(accesser.Init());
  std::promise<void> busy, release;
  auto released = release.get_future();
  auto first = std::make_shared<DeleteObjectAsyncContext>("first");
  const auto start = std::chrono::steady_clock::now();
  first->cb = [&](const auto&) {
    EXPECT_GE(std::chrono::steady_clock::now() - start, 2000us);
    busy.set_value();
    released.wait();
  };
  accesser.AsyncDelete("first", first);
  busy.get_future().wait();

  constexpr int kCount = 64;
  std::atomic<int> completed{0};
  std::promise<void> done;
  auto submissions = std::async(std::launch::async, [&] {
    for (int i = 0; i < kCount; ++i) {
      auto op = std::make_shared<GetObjectAsyncContext>("key");
      op->cb = [&](const auto& ctx) {
        EXPECT_TRUE(ctx->status.ok());
        if (++completed == kCount) done.set_value();
      };
      accesser.AsyncGet("key", op);
    }
  });
  EXPECT_EQ(submissions.wait_for(1s), std::future_status::ready);
  EXPECT_EQ(completed.load(), 0);
  release.set_value();
  submissions.get();
  done.get_future().wait();
  EXPECT_TRUE(accesser.Destroy());
}

TEST(FakePollerAccesserTest, ShutdownAbortsFutureDeadlinesAndClosesAdmission) {
  FakePollerAccesser accesser(2, 5000000);
  ASSERT_TRUE(accesser.Init());
  std::atomic<int> aborted{0};
  auto submit = [&] {
    auto op = std::make_shared<GetObjectAsyncContext>("key");
    op->cb = [&](const auto& ctx) {
      EXPECT_TRUE(ctx->status.IsAbort());
      ++aborted;
    };
    accesser.AsyncGet("key", op);
  };
  for (int i = 0; i < 128; ++i) submit();
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(accesser.Destroy());
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
  EXPECT_EQ(aborted.load(), 128);
  submit();
  EXPECT_EQ(aborted.load(), 129);
}

class BlockAccesserDrainTest : public ::testing::Test {
 protected:
  void CheckThrottles(const BlockAccesserImpl& accesser, bool rate,
                      bool bytes) {
    EXPECT_EQ(accesser.throttle_ != nullptr, rate);
    EXPECT_EQ(accesser.inflight_bytes_throttle_ != nullptr, bytes);
  }

  gflags::FlagSaver restore;
};

TEST_F(BlockAccesserDrainTest, ThrottlesAreIndependentAndOptional) {
  FLAGS_use_fake_poller_accesser = true;
  for (bool rate : {false, true}) {
    for (bool bytes : {false, true}) {
      BlockAccessOptions options{};
      options.throttle_options.iopsReadLimit = rate ? 1000 : 0;
      options.throttle_options.maxAsyncRequestInflightBytes = bytes ? 1024 : 0;
      BlockAccesserImpl accesser(options);
      ASSERT_TRUE(accesser.Init().ok());
      CheckThrottles(accesser, rate, bytes);
    }
  }
}

TEST_F(BlockAccesserDrainTest, SubmittersRaceConcurrentDestroy) {
  FLAGS_use_fake_poller_accesser = true;
  FLAGS_fake_poller_latency_us = 100;
  BlockAccesserImpl accesser(BlockAccessOptions{});
  ASSERT_TRUE(accesser.Init().ok());
  EXPECT_EQ(accesser.GetCallbackDomain(), CallbackDomain::kPollerSensitive);
  const auto payload = PutPayload::Build({{"x", 1}});
  std::atomic<int> ready{0};
  std::vector<std::thread> submitters;
  for (int i = 0; i < 8; ++i) {
    submitters.emplace_back([&, i] {
      bool first = true;
      for (;;) {
        std::promise<Status> done;
        auto cb = [&](const auto& op) { done.set_value(op->status); };
        if (i % 2) {
          auto op = std::make_shared<PutObjectAsyncContext>("k", payload);
          op->cb = cb;
          accesser.AsyncPut("k", op);
        } else {
          auto op = std::make_shared<GetObjectAsyncContext>("k");
          op->cb = cb;
          accesser.AsyncGet("k", op);
        }
        auto status = done.get_future().get();
        if (first) {
          EXPECT_TRUE(status.ok());
          ++ready;
          first = false;
        }
        if (status.IsStop()) break;
        EXPECT_TRUE(status.ok() || status.IsAbort());
      }
    });
  }
  while (ready.load() < 8) std::this_thread::yield();
  std::thread other_destroyer([&] { EXPECT_TRUE(accesser.Destroy().ok()); });
  EXPECT_TRUE(accesser.Destroy().ok());
  other_destroyer.join();
  for (auto& thread : submitters) thread.join();
  EXPECT_FALSE(accesser.ContainerExist());
  EXPECT_FALSE(accesser.BlockExist("k"));
  EXPECT_TRUE(accesser.Put("k", payload).IsStop());
  EXPECT_TRUE(accesser.BatchDelete({"k"}).IsStop());
}

}  // namespace dingofs::blockaccess
