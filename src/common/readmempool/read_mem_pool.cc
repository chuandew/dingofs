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

#include "common/readmempool/read_mem_pool.h"

#include <glog/logging.h>

#include <utility>
#include <vector>

namespace dingofs {

// Note: ReadBuf::Reset() is defined in read_buf.cc.

ReadMemPool::ReadMemPool(size_t budget_bytes) {
  arena_ = Arena::Create(budget_bytes, kMaxOrderBytes);
  if (arena_ == nullptr) {
    LOG(ERROR) << "ReadMemPool: arena create failed, budget=" << budget_bytes;
    return;
  }
  buddy_ = std::make_unique<BuddyAllocator>(arena_->Base(), arena_->Total());
  slab_ = std::make_unique<SlabAllocator>(buddy_.get(), arena_->Base(),
                                          arena_->Total());
  tls_ = std::make_unique<TlsCacheSet>(buddy_.get());
  LOG(INFO) << "ReadMemPool ready: total=" << arena_->Total()
            << " huge=" << arena_->HasHugePage();
}

ReadBuf ReadMemPool::Allocate(size_t len) {
  if (!Valid() || len == 0) return {};
  alloc_num_ << 1;

  // Small class: slab (fixed regions, compresses buddy's 2^k internal frag).
  if (len <= kSlabMax) {
    size_t cap = 0;
    uint64_t off = slab_->Allocate(len, &cap);
    if (off == SlabAllocator::kInvalid) {
      // tier-2: buddy can't hand slab a fresh 2MB block. Reclaim idle-but-carved
      // memory (TLS cache + retained-empty slab blocks), coalesce, retry once.
      DrainIdle();
      off = slab_->Allocate(len, &cap);
    }
    if (off == SlabAllocator::kInvalid) {  // genuinely exhausted
      alloc_fail_num_ << 1;
      return {};
    }
    OnAllocated(len, cap);
    return ReadBuf(this, arena_->Base() + off, off, cap, MakeMeta(kSlab, 0));
  }

  // Large/mid class: buddy (try the TLS fast path first).
  int order = BytesToOrder(len);
  if (order < 0) {  // > 64M, oversize (the caller should split by chunk)
    alloc_fail_num_ << 1;
    return {};
  }

  uint64_t off = tls_->TryAlloc(order);
  if (off == BuddyAllocator::kInvalid) off = buddy_->Allocate(order);
  if (off == BuddyAllocator::kInvalid) {
    // tier-2: idle slots cached in TLS / retained-empty slab blocks fragment the
    // arena so buddy can't find a contiguous block. Reclaim them, coalesce,
    // retry once. (DrainIdle empties TLS, so go straight to buddy on retry.)
    DrainIdle();
    off = buddy_->Allocate(order);
  }
  if (off == BuddyAllocator::kInvalid) {  // genuinely exhausted
    alloc_fail_num_ << 1;
    return {};
  }

  OnAllocated(len, OrderBytes(order));

  return ReadBuf(this, arena_->Base() + off, off, OrderBytes(order),
                   MakeMeta(kBuddy, order));
}

void ReadMemPool::FreeBuddy(uint64_t off, int order) {
  if (!tls_->TryFree(order, off)) buddy_->Free(off, order);
}

void ReadMemPool::ReturnSlot(uint64_t off, uint32_t meta) {
  uint32_t source = meta >> 7;
  int order = static_cast<int>(meta & 0x7F);
  if (source == kSlab) {
    OnFreed(slab_->Free(off));  // slab Free returns the region_bytes
  } else {
    FreeBuddy(off, order);
    OnFreed(OrderBytes(order));
  }
}

void ReadMemPool::ReleaseExternal(void* p) {
  if (!Valid() || p == nullptr) return;
  uint64_t off =
      static_cast<uint64_t>(static_cast<uint8_t*>(p) - arena_->Base());
  DCHECK_LT(off, arena_->Total());
  // Reverse-lookup source by address: inside a slab block -> slab; else buddy.
  if (slab_->OwnsBlock(off)) {
    OnFreed(slab_->Free(off));
  } else {
    int order = buddy_->OrderAt(off);  // capture before FreeBuddy mutates tags
    FreeBuddy(off, order);
    OnFreed(OrderBytes(order));
  }
}

WaitResult ReadMemPool::TryEnqueueWaiter(double watermark,
                                         std::shared_ptr<WaiterTicket> ticket,
                                         size_t max_waiters) {
  std::lock_guard<std::mutex> lock(waiter_mutex_);
  if (stopping_) return WaitResult::kStopping;
  if (ticket->claimed.load() ||
      (ticket->cancelled &&
       ticket->cancelled->load(std::memory_order_acquire))) {
    return WaitResult::kCancelled;
  }

  // Publish interest before sampling usage. OnFreed publishes capacity before
  // sampling interest, so one side always observes the other.
  waiter_count_.fetch_add(1);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (UsageRatio() <= watermark) {
    waiter_count_.fetch_sub(1, std::memory_order_relaxed);
    return WaitResult::kProceedNow;
  }
  if (waiters_.size() >= max_waiters) {
    waiter_count_.fetch_sub(1, std::memory_order_relaxed);
    return WaitResult::kQueueFull;
  }
  wake_watermark_.store(std::min(watermark, wake_watermark_.load()));
  waiters_.push_back({watermark, std::move(ticket)});
  return WaitResult::kEnqueued;
}

void ReadMemPool::EraseWaiterLocked(std::deque<Waiter>::iterator it) {
  const double removed = it->watermark;
  waiters_.erase(it);
  waiter_count_.fetch_sub(1, std::memory_order_relaxed);
  if (waiters_.empty()) {
    wake_watermark_.store(1.0);
  } else if (removed == wake_watermark_.load() &&
             waiters_.front().watermark != removed) {
    // The usual single configured watermark needs no scan.
    double lowest = 1.0;
    for (const auto& w : waiters_) {
      lowest = std::min(lowest, w.watermark);
      if (lowest == removed) break;
    }
    wake_watermark_.store(lowest);
  }
}

void ReadMemPool::MaybeWakeWaiters() {
  if (AsyncWaiterCount() == 0 || UsageRatio() > wake_watermark_.load()) return;
  std::vector<std::shared_ptr<WaiterTicket>> ready;
  {
    std::lock_guard<std::mutex> lock(waiter_mutex_);
    while (!waiters_.empty() && UsageRatio() <= wake_watermark_.load()) {
      auto& ticket = waiters_.front().ticket;
      if (!ticket->claimed.exchange(true, std::memory_order_acq_rel)) {
        ready.push_back(std::move(ticket));
      }
      EraseWaiterLocked(waiters_.begin());
    }
  }
  for (auto& ticket : ready) ticket->wake_cb(Status::OK());
}

bool ReadMemPool::CancelWaiter(const std::shared_ptr<WaiterTicket>& ticket,
                               const Status& status) {
  {
    std::lock_guard<std::mutex> lock(waiter_mutex_);
    auto it = std::find_if(waiters_.begin(), waiters_.end(),
                           [&](const Waiter& w) { return w.ticket == ticket; });
    if (it == waiters_.end() ||
        ticket->claimed.exchange(true, std::memory_order_acq_rel)) {
      return false;
    }
    EraseWaiterLocked(it);
  }
  // Removing the lowest watermark may unblock the remaining waiters.
  MaybeWakeWaiters();
  ticket->wake_cb(status);
  return true;
}

void ReadMemPool::DrainAsyncWaiters(const Status& status) {
  std::deque<Waiter> drained;
  {
    std::lock_guard<std::mutex> lock(waiter_mutex_);
    stopping_ = true;
    drained.swap(waiters_);
    waiter_count_.store(0, std::memory_order_relaxed);
  }
  for (auto& w : drained) {
    if (!w.ticket->claimed.exchange(true, std::memory_order_acq_rel)) {
      w.ticket->wake_cb(status);
    }
  }
}

}  // namespace dingofs
