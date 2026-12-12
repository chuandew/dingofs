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

#include "common/readmempool/slab_allocator.h"

#include <glog/logging.h>

#include <algorithm>
#include <new>

namespace dingofs {

int SlabAllocator::BinIndex(size_t len) {
  if (len == 0) return 0;
  if (len > kSlabMax) return -1;
  int i = 0;
  size_t s = kMinOrderBytes;  // 4K = class 0
  while (s < len) {
    s <<= 1;
    ++i;
  }
  return i;  // 0..4
}

size_t SlabAllocator::ShardCount(size_t total) {
  // Limit the top blocks pinned by one sparse class and the total space
  // retained by empty blocks across all classes.
  const size_t top_block_budget = total / (2 * kMaxOrderBytes);
  const size_t retention_budget =
      total / 4 / (kNumSlabClasses * kSlabBlockBytes);
  const size_t budget = std::min(top_block_budget, retention_budget);
  size_t count = 1;
  while (count < kMaxShards && count * 2 <= budget) count *= 2;
  return count;
}

SlabAllocator::SlabAllocator(BuddyAllocator* buddy, uint8_t* base, size_t total)
    : buddy_(buddy),
      base_(base),
      shard_count_(ShardCount(total)),
      shards_(std::make_unique<Shard[]>(shard_count_)),
      num_blocks_(total >> kSlabBlockShift),
      slab_owner_(std::make_unique<std::atomic<Slab*>[]>(num_blocks_)) {
  CHECK(buddy != nullptr && base != nullptr);
  CHECK_EQ(total % kSlabBlockBytes, 0u);
  for (size_t i = 0; i < shard_count_; ++i) {
    for (int bi = 0; bi < kNumSlabClasses; ++bi) {
      shards_[i].bins[bi].region_bytes =
          static_cast<uint32_t>(kMinOrderBytes << bi);
    }
  }
  for (size_t i = 0; i < num_blocks_; ++i) {
    slab_owner_[i].store(nullptr, std::memory_order_relaxed);
  }
}

SlabAllocator::~SlabAllocator() {
  for (size_t i = 0; i < num_blocks_; ++i) {
    delete slab_owner_[i].load(std::memory_order_relaxed);
  }
}

size_t SlabAllocator::HomeShard() const {
  if (shard_count_ == 1) return 0;
  static std::atomic<uint32_t> next_id{0};
  thread_local const uint32_t tid =
      next_id.fetch_add(1, std::memory_order_relaxed);
  return static_cast<size_t>(tid) & (shard_count_ - 1);
}

void SlabAllocator::PushPartial(Bin& bin, Slab* s) {
  s->prev = nullptr;
  s->next = bin.partial;
  if (bin.partial != nullptr) bin.partial->prev = s;
  bin.partial = s;
}

void SlabAllocator::RemovePartial(Bin& bin, Slab* s) {
  if (s->prev != nullptr) {
    s->prev->next = s->next;
  } else {
    bin.partial = s->next;
  }
  if (s->next != nullptr) s->next->prev = s->prev;
  s->prev = s->next = nullptr;
}

uint64_t SlabAllocator::AllocFromBinLocked(Shard& shard, int bi,
                                           bool just_created, size_t* out_cap) {
  Bin& bin = shard.bins[bi];
  Slab* s = bin.partial;
  const bool was_empty = s->free_cnt == s->total;
  const uint64_t roff =
      s->block_off + static_cast<uint64_t>(s->free_head) * s->region_bytes;
  s->free_head = RegionNext(roff);
  --s->free_cnt;
  ++shard.used_regions;
  shard.used_bytes += s->region_bytes;
  if (!just_created && was_empty) {
    --bin.empty_count;
    --shard.retained_empty_blocks;
  }
  if (s->free_cnt == 0) RemovePartial(bin, s);
  *out_cap = s->region_bytes;
  return roff;
}

uint64_t SlabAllocator::Allocate(size_t len, size_t* out_cap) {
  const int bi = BinIndex(len);
  if (bi < 0) return kInvalid;

  const size_t home = HomeShard();
  {
    Shard& shard = shards_[home];
    std::lock_guard<std::mutex> lk(shard.mu);
    Bin& bin = shard.bins[bi];
    if (bin.partial != nullptr) {
      return AllocFromBinLocked(shard, bi, false, out_cap);
    }

    const uint64_t block_off = buddy_->Allocate(kSlabBlockOrder);
    if (block_off != BuddyAllocator::kInvalid) {
      Slab* s = new (std::nothrow)
          Slab(block_off, bin.region_bytes, static_cast<uint8_t>(home));
      if (s == nullptr) {
        buddy_->Free(block_off, kSlabBlockOrder);
        return kInvalid;
      }
      for (uint32_t i = 0; i < s->total; ++i) {
        const uint64_t roff =
            block_off + static_cast<uint64_t>(i) * bin.region_bytes;
        RegionNext(roff) = (i + 1 < s->total) ? i + 1 : kRegNil;
      }
      slab_owner_[block_off >> kSlabBlockShift].store(
          s, std::memory_order_release);
      ++shard.occupied_blocks;
      PushPartial(bin, s);
      return AllocFromBinLocked(shard, bi, true, out_cap);
    }
  }

  // Buddy is exhausted. Borrow a region while holding only its owner's lock.
  for (size_t k = 1; k < shard_count_; ++k) {
    Shard& other = shards_[(home + k) & (shard_count_ - 1)];
    std::lock_guard<std::mutex> lk(other.mu);
    if (other.bins[bi].partial != nullptr) {
      return AllocFromBinLocked(other, bi, false, out_cap);
    }
  }
  return kInvalid;
}

void SlabAllocator::ReleaseEmptyBlockLocked(Shard& shard, Bin& bin, Slab* s) {
  const uint64_t block_off = s->block_off;
  RemovePartial(bin, s);
  slab_owner_[block_off >> kSlabBlockShift].store(nullptr,
                                                  std::memory_order_release);
  --shard.occupied_blocks;
  delete s;
  buddy_->Free(block_off, kSlabBlockOrder);
}

size_t SlabAllocator::Free(uint64_t off) {
  const uint64_t block_off = off & ~(kSlabBlockBytes - 1);
  const uint64_t idx = block_off >> kSlabBlockShift;
  Slab* s = idx < num_blocks_ ? slab_owner_[idx].load(std::memory_order_acquire)
                              : nullptr;
  DCHECK(s != nullptr) << "Free off not in any slab: " << off;
  if (s == nullptr) return 0;

  // The caller's live region pins the slab until we return it under this lock.
  Shard& shard = shards_[s->shard_id];
  std::lock_guard<std::mutex> lk(shard.mu);
  const size_t region_bytes = s->region_bytes;
  const bool was_full = s->free_cnt == 0;
  RegionNext(off) = s->free_head;
  s->free_head = static_cast<uint32_t>((off - block_off) / region_bytes);
  ++s->free_cnt;
  --shard.used_regions;
  shard.used_bytes -= region_bytes;

  Bin& bin = shard.bins[BinIndex(region_bytes)];
  if (was_full) PushPartial(bin, s);
  if (s->free_cnt == s->total) {
    ++bin.empty_count;
    if (bin.empty_count > 1) {
      ReleaseEmptyBlockLocked(shard, bin, s);
      --bin.empty_count;
    } else {
      ++shard.retained_empty_blocks;
    }
  }
  return region_bytes;
}

void SlabAllocator::DrainEmpty() {
  for (size_t i = 0; i < shard_count_; ++i) {
    Shard& shard = shards_[i];
    std::lock_guard<std::mutex> lk(shard.mu);
    for (Bin& bin : shard.bins) {
      Slab* s = bin.partial;
      while (s != nullptr) {
        Slab* next = s->next;
        if (s->free_cnt == s->total) ReleaseEmptyBlockLocked(shard, bin, s);
        s = next;
      }
      bin.empty_count = 0;
    }
    shard.retained_empty_blocks = 0;
  }
}

bool SlabAllocator::OwnsBlock(uint64_t off) const {
  const uint64_t idx = off >> kSlabBlockShift;
  return idx < num_blocks_ &&
         slab_owner_[idx].load(std::memory_order_acquire) != nullptr;
}

size_t SlabAllocator::SumShards(size_t Shard::*field) const {
  size_t sum = 0;
  for (size_t i = 0; i < shard_count_; ++i) {
    const Shard& shard = shards_[i];
    std::lock_guard<std::mutex> lk(shard.mu);
    sum += shard.*field;
  }
  return sum;
}

size_t SlabAllocator::UsedRegions() const {
  return SumShards(&Shard::used_regions);
}

size_t SlabAllocator::OccupiedBytes() const {
  return SumShards(&Shard::occupied_blocks) * kSlabBlockBytes;
}

size_t SlabAllocator::UsedBytes() const { return SumShards(&Shard::used_bytes); }

size_t SlabAllocator::RetainedEmptyBytes() const {
  return SumShards(&Shard::retained_empty_blocks) * kSlabBlockBytes;
}

}  // namespace dingofs
