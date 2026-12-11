// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#ifndef DINGOFS_CLIENT_VFS_COMMON_INODE_WRITE_BARRIER_H_
#define DINGOFS_CLIENT_VFS_COMMON_INODE_WRITE_BARRIER_H_

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

namespace dingofs::client::vfs {

class InodeWriteBarrier {
  // The high bit closes admission while the exclusive holder drains writers.
  static constexpr uint64_t kShardCount = 64;
  static constexpr uint64_t kExclusiveFlag = uint64_t{1} << 63;
  struct alignas(64) Shard {
    std::atomic<uint64_t> state{0};
    std::mutex mu;
    std::condition_variable cv;
  };

  struct ReleaseWrite {
    void operator()(Shard* s) const {
      if (s->state.fetch_sub(1, std::memory_order_acq_rel) ==
          kExclusiveFlag + 1) {
        std::lock_guard<std::mutex> lock(s->mu);
        s->cv.notify_all();
      }
    }
  };
  struct ReleaseExclusive {
    void operator()(Shard* s) const {
      std::lock_guard<std::mutex> lock(s->mu);
      s->state.fetch_and(~kExclusiveFlag, std::memory_order_release);
      s->cv.notify_all();
    }
  };

 public:
  using WriteTicket = std::unique_ptr<Shard, ReleaseWrite>;
  using ExclusiveTicket = std::unique_ptr<Shard, ReleaseExclusive>;

  WriteTicket AcquireWrite(uint64_t ino) {
    auto& s = shards_[ino & (kShardCount - 1)];
    while (s.state.fetch_add(1, std::memory_order_acq_rel) & kExclusiveFlag) {
      ReleaseWrite{}(&s);
      std::unique_lock<std::mutex> lock(s.mu);
      s.cv.wait(lock, [&] { return !(s.state.load() & kExclusiveFlag); });
    }
    return WriteTicket(&s);
  }

  ExclusiveTicket AcquireExclusive(uint64_t ino) {
    auto& s = shards_[ino & (kShardCount - 1)];
    std::unique_lock<std::mutex> lock(s.mu);
    s.cv.wait(lock, [&] { return !(s.state.load() & kExclusiveFlag); });
    s.state.fetch_or(kExclusiveFlag, std::memory_order_acq_rel);
    s.cv.wait(lock, [&] { return s.state.load() == kExclusiveFlag; });
    return ExclusiveTicket(&s);
  }

  auto AcquireExclusivePair(uint64_t a, uint64_t b) {
    auto [lo, hi] = std::minmax({a & (kShardCount - 1), b & (kShardCount - 1)});
    auto first = AcquireExclusive(lo);
    return std::make_pair(std::move(first),
                          lo == hi ? ExclusiveTicket{} : AcquireExclusive(hi));
  }

 private:
  friend class VFSAsyncFlushTest;
  Shard shards_[kShardCount];
};

}  // namespace dingofs::client::vfs
#endif  // DINGOFS_CLIENT_VFS_COMMON_INODE_WRITE_BARRIER_H_
