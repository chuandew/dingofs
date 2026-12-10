// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#ifndef DINGOFS_SRC_UTILS_DRAIN_GATE_H_
#define DINGOFS_SRC_UTILS_DRAIN_GATE_H_

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace dingofs::utils {

// Admission and the active count share a word so closing cannot miss a caller.
// The owner serializes Open with CloseAndWait.
class DrainGate {
 public:
  void Open() {
    uint64_t closed = kClosing;
    state_.compare_exchange_strong(closed, 0);
  }

  bool TryEnter() {
    auto state = state_.load(std::memory_order_relaxed);
    while (!(state & kClosing)) {
      if (state_.compare_exchange_weak(state, state + 1,
                                       std::memory_order_acquire,
                                       std::memory_order_relaxed)) {
        return true;
      }
    }
    return false;
  }

  // Extend an admitted operation to cover an outstanding callback.
  void Retain() { state_.fetch_add(1, std::memory_order_relaxed); }

  void Leave() {
    auto state = state_.load(std::memory_order_relaxed);
    while (state != kClosing + 1) {
      if (state_.compare_exchange_weak(state, state - 1,
                                       std::memory_order_release,
                                       std::memory_order_relaxed))
        return;
    }
    // Finish notifying before the waiter can release this gate's storage.
    std::lock_guard<std::mutex> lock(mu_);
    if (state_.fetch_sub(1) == kClosing + 1) drained_.notify_all();
  }

  void CloseAndWait() {
    std::unique_lock<std::mutex> lock(mu_);
    state_.fetch_or(kClosing);
    drained_.wait(lock, [&] { return state_.load() == kClosing; });
  }

 private:
  static constexpr uint64_t kClosing = uint64_t{1} << 63;
  std::atomic<uint64_t> state_{kClosing};
  std::mutex mu_;
  std::condition_variable drained_;
};

}  // namespace dingofs::utils

#endif  // DINGOFS_SRC_UTILS_DRAIN_GATE_H_
