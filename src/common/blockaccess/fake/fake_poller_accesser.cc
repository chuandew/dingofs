// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#include "common/blockaccess/fake/fake_poller_accesser.h"

#include <pthread.h>

#include <algorithm>
#include <queue>
#include <system_error>
#include <thread>

#include "utils/concurrent/mpsc_worker_queue.h"

namespace dingofs::blockaccess {
namespace {
constexpr int kSpinPauses = 128;
using Clock = std::chrono::steady_clock;

struct Task {
  Clock::time_point due;
  std::function<void(Status)> complete;
  bool operator>(const Task& other) const { return due > other.due; }
};

template <typename Context>
auto Complete(Context ctx) {
  return [ctx = std::move(ctx)](Status s) {
    ctx->status = std::move(s);
    ctx->cb(ctx);
  };
}
}  // namespace

struct alignas(64) FakePollerAccesser::Shard {
  MpscWorkerQueue<Task> incoming;
  std::atomic<int64_t> posters{0};
  std::atomic<int64_t> pending{0};
  std::thread worker;
};

FakePollerAccesser::FakePollerAccesser(int num_threads, uint32_t latency_us)
    : num_shards_(std::max(1, num_threads)),
      latency_(latency_us),
      shards_(std::make_unique<Shard[]>(num_shards_)) {}

FakePollerAccesser::~FakePollerAccesser() { Destroy(); }

bool FakePollerAccesser::Init() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  if (running_) return true;
  stop_workers_.store(false);
  try {
    for (size_t i = 0; i < num_shards_; ++i) {
      auto& shard = shards_[i];
      shard.worker = std::thread(&FakePollerAccesser::Run, this, i);
    }
  } catch (const std::system_error&) {
    StopPollers();
    return false;
  }
  running_ = true;
  return true;
}

bool FakePollerAccesser::Destroy() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  if (!running_.load()) return true;
  running_.store(false, std::memory_order_seq_cst);
  StopPollers();
  return true;
}

int64_t FakePollerAccesser::TotalPosters() const {
  int64_t total = 0;
  for (size_t i = 0; i < num_shards_; ++i) total += shards_[i].posters.load();
  return total;
}

void FakePollerAccesser::StopPollers() {
  while (TotalPosters() != 0) std::this_thread::yield();
  stop_workers_.store(true);
  for (size_t i = 0; i < num_shards_; ++i) shards_[i].incoming.Wake();
  for (size_t i = 0; i < num_shards_; ++i) {
    auto& worker = shards_[i].worker;
    if (worker.joinable()) worker.join();
  }
}

void FakePollerAccesser::Submit(std::function<void(Status)> complete) {
  const size_t index =
      shards_[0].pending.load(std::memory_order_relaxed) == 0
          ? 0
          : rr_.fetch_add(1, std::memory_order_relaxed) % num_shards_;
  auto& shard = shards_[index];
  // Publish admission before testing running_, paired with Destroy's scan.
  shard.posters.fetch_add(1, std::memory_order_seq_cst);
  bool accepted = running_.load(std::memory_order_seq_cst);
  if (accepted) {
    const auto due =
        latency_.count() ? Clock::now() + latency_ : Clock::time_point{};
    shard.pending.fetch_add(1, std::memory_order_relaxed);
    shard.incoming.Push({due, std::move(complete)});
  }
  shard.posters.fetch_sub(1, std::memory_order_release);
  if (!accepted) complete(Status::Abort("fake poller stopping"));
}

void FakePollerAccesser::Run(size_t index) {
  auto name = "fake_poller_" + std::to_string(index);
  pthread_setname_np(pthread_self(), name.c_str());
  auto& shard = shards_[index];
  auto& incoming = shard.incoming;
  auto should_wait = [&] { return !stop_workers_.load(); };

  if (latency_.count() == 0) {
    for (;;) {
      // Observe shutdown before popping: a final admitted task may have
      // arrived between an earlier empty pop and the shutdown notification.
      bool stopping = stop_workers_.load();
      if (auto* task = incoming.PopWithSpin(kSpinPauses)) {
        task->complete(Status::OK());
        task->complete = nullptr;
        shard.pending.fetch_sub(1, std::memory_order_relaxed);
      } else if (stopping) {
        return;
      } else {
        incoming.Wait(should_wait);
      }
    }
  }

  std::priority_queue<Task, std::vector<Task>, std::greater<Task>> delayed;
  for (;;) {
    bool stopping = stop_workers_.load();
    auto* task = incoming.PopWithSpin(kSpinPauses);
    if (task) delayed.push(std::move(*task));

    auto now = Clock::now();
    while (!delayed.empty()) {
      bool mature = delayed.top().due <= now;
      if (!mature && !stopping) break;
      delayed.top().complete(mature ? Status::OK()
                                    : Status::Abort("fake poller stopping"));
      delayed.pop();
      shard.pending.fetch_sub(1, std::memory_order_relaxed);
      now = Clock::now();
    }
    if (task) continue;
    if (stopping) return;
    if (delayed.empty()) {
      incoming.Wait(should_wait);
    } else {
      const auto remaining = delayed.top().due - now;
      const auto seconds =
          std::chrono::duration_cast<std::chrono::seconds>(remaining);
      const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
          remaining - seconds);
      const timespec timeout{seconds.count(), nanos.count()};
      incoming.Wait(should_wait, &timeout);
    }
  }
}

void FakePollerAccesser::AsyncPut(const std::string&,
                                  PutObjectAsyncContextSPtr ctx) {
  Submit(Complete(std::move(ctx)));
}

void FakePollerAccesser::AsyncGet(const std::string&,
                                  GetObjectAsyncContextSPtr ctx) {
  Submit([ctx = std::move(ctx)](Status s) {
    // Fault writable backing for fake reads just as a storage read would.
    constexpr size_t kHugePageStride = 2ULL * 1024 * 1024;
    if (s.ok() && ctx->buf != nullptr) {
      for (size_t off = 0; off < ctx->len; off += kHugePageStride) {
        ctx->buf[off] = 0;
      }
    }
    ctx->actual_len = s.ok() ? ctx->len : 0;
    ctx->status = std::move(s);
    ctx->cb(ctx);
  });
}

void FakePollerAccesser::AsyncDelete(const std::string&,
                                     DeleteObjectAsyncContextSPtr ctx) {
  Submit(Complete(std::move(ctx)));
}

void FakePollerAccesser::AsyncBatchDelete(
    const std::list<std::string>&, BatchDeleteObjectAsyncContextSPtr ctx) {
  Submit(Complete(std::move(ctx)));
}

}  // namespace dingofs::blockaccess
