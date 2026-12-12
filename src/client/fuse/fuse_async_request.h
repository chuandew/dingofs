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

#pragma once

#include <semaphore.h>

#include <atomic>
#include <cerrno>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "client/fuse/fuse_op.h"
#include "client/vfs/client_session.h"

namespace dingofs::client::fuse {

class FuseAsyncRequest : public std::enable_shared_from_this<FuseAsyncRequest> {
 public:
  explicit FuseAsyncRequest(fuse_req_t req) : req_(req) {}
  DataBuffer* ReadBuffer() {
    if (!read_buffer_) read_buffer_.emplace();
    return &*read_buffer_;
  }
  std::atomic<bool>* Cancelled() { return &cancelled_; }

  // An empty hint arms cancellation without starting the waiter dispatcher.
  // The pool rechecks cancelled_ under its queue lock on a later park.
  void SetInterruptHint(vfs::PostReadInterrupt post) {
    if (post) {
      std::lock_guard<std::mutex> lock(hint_mutex_);
      post_ = std::move(post);
      dispatcher_.store(&InterruptDispatcher::Instance(),
                        std::memory_order_seq_cst);
    }
    ArmInterrupt();
  }

  void FinishReadReply(Status s, uint64_t bytes,
                       ClientSession::AsyncOpToken token);

  void FinishStatusReply(Status s, ClientSession::AsyncOpToken token);

 private:
  bool BeginReply();
  void ArmInterrupt() {
    if (interrupt_armed_.exchange(true)) return;
    interrupt_self_ = shared_from_this();
    // Registration may deliver a pending interrupt before returning.
    fuse_req_interrupt_func(req_, OnFuseInterrupt, this);
  }

  // CompletionLane may lock to wake a sleeping worker. Bridge that wake via
  // an intrusive queue so the libfuse interrupt callback (under req->lock)
  // only publishes an existing node and signals a semaphore.
  class InterruptDispatcher {
   public:
    static InterruptDispatcher& Instance() {
      static InterruptDispatcher dispatcher;
      return dispatcher;
    }

    void Push(std::shared_ptr<FuseAsyncRequest> request) {
      auto* node = request.get();
      node->interrupt_owner_ = std::move(request);
      auto* head = pending_.load(std::memory_order_relaxed);
      do {
        node->next_ = head;
      } while (!pending_.compare_exchange_weak(
          head, node, std::memory_order_release, std::memory_order_relaxed));
      if (!head) sem_post(&wake_);
    }

   private:
    InterruptDispatcher() {
      CHECK_EQ(sem_init(&wake_, 0, 0), 0);
      worker_ = std::thread([this] { Run(); });
    }
    ~InterruptDispatcher() {
      stopping_.store(true);
      sem_post(&wake_);
      worker_.join();
      sem_destroy(&wake_);
    }
    void Run() {
      for (;;) {
        while (sem_wait(&wake_) != 0) CHECK_EQ(errno, EINTR);
        auto* node = pending_.exchange(nullptr, std::memory_order_acquire);
        while (node) {
          auto owner = std::move(node->interrupt_owner_);
          node = owner->next_;
          std::lock_guard<std::mutex> lock(owner->hint_mutex_);
          if (owner->post_) owner->post_(owner);
        }
        if (stopping_.load() && !pending_.load()) return;
      }
    }

    sem_t wake_;
    std::atomic<FuseAsyncRequest*> pending_{nullptr};
    std::atomic<bool> stopping_{false};
    std::thread worker_;
  };

  static void OnFuseInterrupt(fuse_req_t, void* data) {
    auto self = static_cast<FuseAsyncRequest*>(data)->interrupt_self_;
    if (self->cancelled_.exchange(true, std::memory_order_seq_cst)) return;
    if (auto* dispatcher = self->dispatcher_.load(std::memory_order_seq_cst)) {
      dispatcher->Push(std::move(self));
    }
  }

  enum class State { kRunning, kReplying, kReplied };
  fuse_req_t req_;
  std::atomic<State> state_{State::kRunning};
  std::atomic<bool> cancelled_{false};
  std::atomic<bool> interrupt_armed_{false};
  std::shared_ptr<FuseAsyncRequest> interrupt_self_;
  std::atomic<InterruptDispatcher*> dispatcher_{nullptr};
  FuseAsyncRequest* next_{nullptr};
  std::shared_ptr<FuseAsyncRequest> interrupt_owner_;
  std::mutex hint_mutex_;
  vfs::PostReadInterrupt post_;
  std::optional<DataBuffer> read_buffer_;
};

}  // namespace dingofs::client::fuse
