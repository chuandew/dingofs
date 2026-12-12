// Copyright (c) 2026 dingodb.com, Inc.
// SPDX-License-Identifier: Apache-2.0

#ifndef DINGOFS_UTILS_CONCURRENT_MPSC_WORKER_QUEUE_H_
#define DINGOFS_UTILS_CONCURRENT_MPSC_WORKER_QUEUE_H_

#include <bthread/sys_futex.h>

#include <atomic>
#include <thread>
#include <utility>

namespace dingofs {

// FIFO for a single worker. Only producers exchange head_; only the worker
// advances tail_ and retires the previous stub after seeing its link.
template <typename T>
class MpscWorkerQueue {
 public:
  ~MpscWorkerQueue() {
    while (tail_) {
      auto* next = tail_->next.load(std::memory_order_relaxed);
      delete tail_;
      tail_ = next;
    }
  }

  void Push(T value) {
    auto* node = new Node{nullptr, std::move(value)};
    auto* prev = head_.exchange(node, std::memory_order_seq_cst);
    prev->next.store(node, std::memory_order_release);
    Wake();
  }

  void Wake() {
    if (sleeping_.load(std::memory_order_seq_cst) != 0 &&
        sleeping_.exchange(0, std::memory_order_acq_rel) != 0) {
      bthread::futex_wake_private(&sleeping_, 1);
    }
  }

  // The returned value remains valid until the consumer's next successful pop.
  T* PopWithSpin(int spin_pauses) {
    auto* value = Pop();
    for (int i = 0; !value && i < spin_pauses; ++i) {
      CpuRelax();
      value = Pop();
    }
    if (!value && head_.load(std::memory_order_acquire) != tail_) {
      // A producer owns the missing link. Yield only if it stays preempted.
      for (unsigned i = 1; !value; ++i) {
        CpuRelax();
        value = Pop();
        if (!value && i % 64 == 0) std::this_thread::yield();
      }
    }
    return value;
  }

  template <typename ShouldWait>
  void Wait(ShouldWait should_wait, const timespec* timeout = nullptr) {
    sleeping_.store(1, std::memory_order_seq_cst);
    // Paired with the producer's SC head exchange then sleeping load: either
    // we observe its node or it observes our intent to sleep and wakes us.
    if (head_.load(std::memory_order_seq_cst) == tail_ && should_wait()) {
      bthread::futex_wait_private(&sleeping_, 1, timeout);
    }
    sleeping_.store(0, std::memory_order_relaxed);
  }

 private:
  static void CpuRelax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
  }

  struct Node {
    std::atomic<Node*> next{nullptr};
    T value{};
  };

  T* Pop() {
    auto* next = tail_->next.load(std::memory_order_acquire);
    if (!next) return nullptr;
    delete tail_;
    tail_ = next;
    return &next->value;
  }

  Node* tail_ = new Node;
  std::atomic<int> sleeping_{0};
  alignas(64) std::atomic<Node*> head_{tail_};
};

}  // namespace dingofs

#endif  // DINGOFS_UTILS_CONCURRENT_MPSC_WORKER_QUEUE_H_
