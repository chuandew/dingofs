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

#include "common/blockaccess/daos/daos_accesser.h"

#include <absl/cleanup/cleanup.h>
#include <daos.h>
#include <daos_cont.h>
#include <daos_obj_class.h>
#include <daos_pool.h>
#include <daos_prop.h>
#include <glog/logging.h>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dingofs {
namespace blockaccess {
namespace {

constexpr daos_size_t kCellSize = 1;
// 64 inline iovecs handles 4 MiB blocks composed of 64 KiB VFS write-buffer
// pages with zero heap allocations and zero memcpy (RDMA scatter-gather).
constexpr size_t kInlineIovs = 64;
constexpr size_t kInlineKeyCap = 128;
constexpr size_t kOpPoolCap = 2048;  // power of 2
constexpr size_t kDkeySlice = 1048576;
constexpr char kDataAkey[] = "d";

std::string FormatUuidLower(const uuid_t u) {
  const auto* b = reinterpret_cast<const unsigned char*>(u);
  char buf[37];
  std::snprintf(
      buf, sizeof(buf),
      "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11],
      b[12], b[13], b[14], b[15]);
  return std::string(buf, 36);
}

std::string PieceKey(std::string_view key, size_t piece) {
  if (piece == 0) return std::string(key);
  std::string out;
  out.reserve(key.size() + 4);
  out.append(key);
  out.push_back('#');
  out.append(std::to_string(piece));
  return out;
}

std::string_view PieceKeyView(std::string_view key, size_t piece,
                              std::string* storage) {
  if (piece == 0) return key;
  *storage = PieceKey(key, piece);
  return *storage;
}

inline size_t EffectiveSliceBytes(size_t slice_cfg) {
  return slice_cfg == 0 ? std::numeric_limits<size_t>::max() : slice_cfg;
}

bool SpansDkeySlices(size_t offset, size_t len, size_t slice_cfg) {
  if (slice_cfg == 0 || len <= 1) return false;
  return len > slice_cfg - offset % slice_cfg;
}

bool RangeFits(uint64_t offset, uint64_t length, uint64_t limit) {
  return offset <= limit && length <= limit - offset;
}

// Verify DAOS_IOD_ARRAY fetch completeness using returned SGL byte count rather
// than daos_iom_t::iom_recx_lo, because DAOS 2.6.5 multi-shard EC fetch can
// clobber iom_recx_lo with a non-zero shard cell offset while accurately
// populating sgl.sg_nr_out / sg_iovs[i].iov_len (shortened on trailing EOF).
int CheckArrayFetch(daos_size_t iod_size, const d_sg_list_t& sgl,
                    uint64_t expected_len) {
  if (expected_len == 0) return 0;
  if (iod_size == 0 || sgl.sg_nr_out == 0) return -DER_NONEXIST;
  uint64_t got = 0;
  const uint32_t nr = std::min(sgl.sg_nr_out, sgl.sg_nr);
  for (uint32_t i = 0; i < nr; ++i) {
    got += sgl.sg_iovs[i].iov_len;
  }
  if (got == 0) return -DER_NONEXIST;
  return got >= expected_len ? 0 : -DER_IO;
}

uint32_t NextDaosThreadId() {
  static std::atomic<uint32_t> next{0};
  return next.fetch_add(1, std::memory_order_relaxed);
}

thread_local const uint32_t tls_tid = NextDaosThreadId();

inline uint64_t SteadyNowNs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

inline void CpuRelax() {
#if defined(__x86_64__) || defined(__i386__)
  __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
  __asm__ volatile("yield" ::: "memory");
#endif
}

void PinCurrentThreadToCpu(int cpu) {
#ifdef __linux__
  if (cpu < 0) return;
  cpu_set_t mask;
  CPU_ZERO(&mask);
  CPU_SET(cpu, &mask);
  pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask);
#else
  (void)cpu;
#endif
}

inline bool IsStaleHandleError(int rc) {
  return rc == -DER_EXCLUDED || rc == -DER_NO_HDL;
}

Status StatusFromDaos(int rc, bool missing_ok) {
  if (rc == 0) {
    return Status::OK();
  }
  const char* desc = d_errdesc(rc);
  if (rc == -DER_NONEXIST) {
    return missing_ok ? Status::OK() : Status::NotFound(ENOENT, desc);
  }
  if (rc == -DER_EXIST) {
    return Status::Exist(EEXIST, desc);
  }
  if (rc == -DER_NOSPACE) {
    return Status::NoSpace(ENOSPC, desc);
  }
  if (rc == -DER_NOMEM) {
    return Status::OutOfMemory(ENOMEM, desc);
  }
  if (rc == -DER_NO_PERM || rc == -DER_EP_RO) {
    return Status::NoPermission(EACCES, desc);
  }
  if (rc == -DER_NOTSUPPORTED || rc == -DER_NOSYS) {
    return Status::NotSupport(EOPNOTSUPP, desc);
  }
  if (rc == -DER_CANCELED || rc == -DER_SHUTDOWN) {
    return Status::Abort(desc);
  }
  if (rc == -DER_INVAL) {
    return Status::InvalidParam(EINVAL, desc);
  }
  if (rc == -DER_TIMEDOUT) {
    return Status::Timeout(ETIMEDOUT, desc);
  }
  if (IsStaleHandleError(rc)) {
    return Status::Stale(ESTALE, desc);
  }
  if (rc == -DER_UNREACH || rc == -DER_HG || rc == -DER_HG_FATAL) {
    return Status::NetError(EIO, desc);
  }
  return Status::IoError(EIO, desc);
}

inline void MurmurHash3_128(const void* data, size_t len, uint64_t seed,
                            uint64_t* out_lo, uint64_t* out_hi) {
  DaosMurmurHash3_128(data, len, seed, out_lo, out_hi);
}

template <typename T>
inline bool ParseUint(std::string_view sv, T* out) {
  if (sv.empty()) return false;
  const char* begin = sv.data();
  const char* end = begin + sv.size();
  auto [ptr, ec] = std::from_chars(begin, end, *out);
  return ec == std::errc() && ptr == end;
}

daos_oclass_id_t ParseDaosOclassId(std::string name) {
  if (name.rfind("OC_", 0) == 0) name.erase(0, 3);
  if (name.empty()) return OC_UNKNOWN;
  const int cid = daos_oclass_name2id(name.c_str());
  if (cid != OC_UNKNOWN) return static_cast<daos_oclass_id_t>(cid);

  const std::string_view view(name);
  uint32_t groups = 0;
  if (name[0] == 'S' && ParseUint(view.substr(1), &groups) && groups >= 1 &&
      groups < MAX_NUM_GROUPS) {
    return static_cast<daos_oclass_id_t>(OBJ_CLASS_DEF(OR_RP_1, groups));
  }
  const auto gpos = view.rfind('G');
  if (gpos != view.npos && gpos > 0 &&
      ParseUint(view.substr(gpos + 1), &groups) && groups >= 1 &&
      groups < MAX_NUM_GROUPS) {
    const std::string base = name.substr(0, gpos + 1) + "1";
    const int base_cid = daos_oclass_name2id(base.c_str());
    const auto redun = static_cast<uint32_t>(base_cid) >> OC_REDUN_SHIFT;
    if (base_cid != OC_UNKNOWN && redun >= OR_RP_1) {
      return static_cast<daos_oclass_id_t>(OBJ_CLASS_DEF(redun, groups));
    }
  }
  return OC_UNKNOWN;
}

int PinConcreteDaosOclass(daos_handle_t coh, enum daos_otype_t otype,
                          const std::string& requested_name,
                          std::string* out_concrete_name) {
  const auto cid = ParseDaosOclassId(requested_name);
  if (cid == OC_UNKNOWN) return -DER_INVAL;
  daos_obj_id_t probe{};
  probe.lo = 1;
  int rc = daos_obj_generate_oid(coh, &probe, otype, cid, 0, 0);
  if (rc != 0) return rc;
  const auto concrete = daos_obj_id2class(probe);
  char buf[64]{};
  if (daos_oclass_id2name(concrete, buf) != 0 ||
      std::strcmp(buf, "UNKNOWN") == 0 || ParseDaosOclassId(buf) != concrete) {
    return -DER_INVAL;
  }
  *out_concrete_name = buf;
  return 0;
}

enum daos_otype_t FsObjectType(const DaosOptions& opts) {
  return opts.otype == "DAOS_OT_MULTI_HASHED" ? DAOS_OT_MULTI_HASHED
                                              : DAOS_OT_MULTI_UINT64;
}

void DeterministicOid96(std::string_view key, uint64_t* lo, uint32_t* hi32) {
  const size_t slash = key.rfind('/');
  std::string_view base =
      (slash == std::string_view::npos) ? key : key.substr(slash + 1);

  if (base.size() > 6 && base.substr(0, 6) == "block_") {
    std::string_view rest = base.substr(6);
    const size_t sep = rest.find('_');
    if (sep != std::string_view::npos) {
      uint32_t t = 0;
      uint64_t idx = 0;
      if (ParseUint(rest.substr(0, sep), &t) &&
          ParseUint(rest.substr(sep + 1), &idx)) {
        *lo = idx + 1;
        *hi32 = t;
        return;
      }
    }
  }

  const size_t u1 = base.find('_');
  if (u1 != std::string_view::npos) {
    const size_t u2 = base.find('_', u1 + 1);
    if (u2 != std::string_view::npos &&
        base.find('_', u2 + 1) == std::string_view::npos) {
      uint64_t slice_id = 0;
      uint32_t block_index = 0;
      uint32_t block_size = 0;
      if (ParseUint(base.substr(0, u1), &slice_id) &&
          ParseUint(base.substr(u1 + 1, u2 - u1 - 1), &block_index) &&
          ParseUint(base.substr(u2 + 1), &block_size)) {
        *lo = (slice_id == 0 && block_index == 0) ? 1ULL : slice_id;
        *hi32 = block_index;
        return;
      }
    }
  }

  uint64_t h1 = 0, h2 = 0;
  MurmurHash3_128(key.data(), key.size(), 0x44414f53ULL, &h1, &h2);
  *lo = (h1 == 0 && static_cast<uint32_t>(h2) == 0) ? 1ULL : h1;
  *hi32 = static_cast<uint32_t>(h2);
}

inline uint64_t SplitMix64(uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

inline uint64_t PackBenchKeyU64(std::string_view piece_key) {
  std::string_view base = piece_key;
  uint64_t piece = 0;
  const size_t hash_pos = base.rfind('#');
  if (hash_pos != std::string_view::npos) {
    uint64_t p = 0;
    if (ParseUint(base.substr(hash_pos + 1), &p)) {
      piece = p;
      base = base.substr(0, hash_pos);
    }
  }
  const size_t u_last = base.rfind('_');
  if (u_last != std::string_view::npos && u_last > 0) {
    uint64_t seq = 0;
    if (ParseUint(base.substr(u_last + 1), &seq)) {
      std::string_view head = base.substr(0, u_last);
      const size_t u_prev = head.rfind('_');
      if (u_prev != std::string_view::npos) {
        uint32_t tid = 0;
        if (ParseUint(head.substr(u_prev + 1), &tid)) {
          std::string_view prefix = head.substr(0, u_prev);
          size_t d_end = prefix.size();
          size_t d_beg = d_end;
          while (d_beg > 0 && prefix[d_beg - 1] >= '0' &&
                 prefix[d_beg - 1] <= '9') {
            --d_beg;
          }
          uint32_t cid = 0;
          if (d_beg < d_end &&
              ParseUint(prefix.substr(d_beg, d_end - d_beg), &cid)) {
            cid = (cid & 0x7FFU) + 1U;
          } else {
            uint64_t h1 = 0, h2 = 0;
            MurmurHash3_128(prefix.data(), prefix.size(), 0x434c4e54ULL, &h1,
                            &h2);
            cid = 2049U + static_cast<uint32_t>(h1 % 2047ULL);
          }
          const uint64_t client_tid =
              ((static_cast<uint64_t>(cid) & 0xFFFULL) << 12) |
              (static_cast<uint64_t>(tid) & 0xFFFULL);
          const uint64_t low40 = (piece == 0)
                                     ? (seq & 0xFFFFFFFFFFULL)
                                     : (((piece & 0xFULL) << 36) |
                                        (seq & 0xFFFFFFFFFULL));
          return (client_tid << 40) | low40;
        }
      }
    }
  }
  uint64_t h1 = 0, h2 = 0;
  MurmurHash3_128(piece_key.data(), piece_key.size(), 0x5536344bULL, &h1, &h2);
  return h1 == 0 ? 1ULL : h1;
}

inline uint64_t FastShardHash(std::string_view key) {
  uint64_t h1 = 0, h2 = 0;
  MurmurHash3_128(key.data(), key.size(), 0x53485244ULL, &h1, &h2);
  return h1;
}

struct InlineSgl {
  d_iov_t inline_iovs[kInlineIovs]{};
  std::vector<d_iov_t> extra_iovs;
  d_sg_list_t sgl{};

  void SetPayload(const PutPayload& payload) {
    const auto& segs = payload.Segments();
    const size_t n = segs.size();
    if (n <= kInlineIovs) {
      for (size_t i = 0; i < n; ++i) {
        d_iov_set(&inline_iovs[i], const_cast<char*>(segs[i].data),
                  segs[i].size);
      }
      sgl.sg_nr = static_cast<uint32_t>(n);
      sgl.sg_nr_out = 0;
      sgl.sg_iovs = (n == 0) ? nullptr : inline_iovs;
    } else {
      extra_iovs.resize(n);
      for (size_t i = 0; i < n; ++i) {
        d_iov_set(&extra_iovs[i], const_cast<char*>(segs[i].data),
                  segs[i].size);
      }
      sgl.sg_nr = static_cast<uint32_t>(n);
      sgl.sg_nr_out = 0;
      sgl.sg_iovs = extra_iovs.data();
    }
  }

  void SetSingleBuffer(char* buf, size_t len) {
    d_iov_set(&inline_iovs[0], buf, len);
    sgl.sg_nr = 1;
    sgl.sg_nr_out = 0;
    sgl.sg_iovs = inline_iovs;
  }

  void SetPayloadRange(const PutPayload& payload, size_t offset, size_t len) {
    d_iov_t iovs[kInlineIovs];
    size_t n = 0;
    size_t skip = offset;
    size_t need = len;
    for (const auto& seg : payload.Segments()) {
      if (need == 0) break;
      if (skip >= seg.size) {
        skip -= seg.size;
        continue;
      }
      const size_t take = std::min(need, seg.size - skip);
      if (n < kInlineIovs) {
        d_iov_set(&iovs[n], const_cast<char*>(seg.data + skip), take);
      }
      ++n;
      need -= take;
      skip = 0;
    }
    CHECK_EQ(need, 0u);
    if (n <= kInlineIovs) {
      for (size_t i = 0; i < n; ++i) inline_iovs[i] = iovs[i];
      sgl.sg_nr = static_cast<uint32_t>(n);
      sgl.sg_nr_out = 0;
      sgl.sg_iovs = (n == 0) ? nullptr : inline_iovs;
      return;
    }
    extra_iovs.clear();
    extra_iovs.reserve(n);
    skip = offset;
    need = len;
    for (const auto& seg : payload.Segments()) {
      if (need == 0) break;
      if (skip >= seg.size) {
        skip -= seg.size;
        continue;
      }
      const size_t take = std::min(need, seg.size - skip);
      d_iov_t iov{};
      d_iov_set(&iov, const_cast<char*>(seg.data + skip), take);
      extra_iovs.push_back(iov);
      need -= take;
      skip = 0;
    }
    sgl.sg_nr = static_cast<uint32_t>(extra_iovs.size());
    sgl.sg_nr_out = 0;
    sgl.sg_iovs = extra_iovs.data();
  }
};

// Vyukov bounded lock-free MPMC ring buffer for ABA-free Op recycling.
template <typename T, size_t Cap>
class BoundedFreeRing {
  static_assert((Cap & (Cap - 1)) == 0, "Cap must be power of 2");

 public:
  BoundedFreeRing() {
    for (size_t i = 0; i < Cap; ++i) {
      cells_[i].seq.store(i, std::memory_order_relaxed);
      cells_[i].val = nullptr;
    }
  }

  bool Push(T* val) {
    size_t pos = enq_pos_.load(std::memory_order_relaxed);
    for (;;) {
      Cell& cell = cells_[pos & (Cap - 1)];
      size_t seq = cell.seq.load(std::memory_order_acquire);
      intptr_t diff = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos);
      if (diff == 0) {
        if (enq_pos_.compare_exchange_weak(pos, pos + 1,
                                           std::memory_order_relaxed)) {
          cell.val = val;
          cell.seq.store(pos + 1, std::memory_order_release);
          return true;
        }
      } else if (diff < 0) {
        return false;  // full
      } else {
        pos = enq_pos_.load(std::memory_order_relaxed);
      }
    }
  }

  T* Pop() {
    size_t pos = deq_pos_.load(std::memory_order_relaxed);
    for (;;) {
      Cell& cell = cells_[pos & (Cap - 1)];
      size_t seq = cell.seq.load(std::memory_order_acquire);
      intptr_t diff =
          static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos + 1);
      if (diff == 0) {
        if (deq_pos_.compare_exchange_weak(pos, pos + 1,
                                           std::memory_order_relaxed)) {
          T* val = cell.val;
          cell.seq.store(pos + Cap, std::memory_order_release);
          return val;
        }
      } else if (diff < 0) {
        return nullptr;  // empty
      } else {
        pos = deq_pos_.load(std::memory_order_relaxed);
      }
    }
  }

 private:
  struct alignas(64) Cell {
    std::atomic<size_t> seq{0};
    T* val{nullptr};
  };
  Cell cells_[Cap];
  alignas(64) std::atomic<size_t> enq_pos_{0};
  alignas(64) std::atomic<size_t> deq_pos_{0};
};

enum class DaosMode : uint8_t {
  kArray = 0,
  kShardedObj = 1,
};

enum class DaosDkeyMode : uint8_t {
  kIndependent = 0,
  kBucket = 1,
};

enum class DaosIodType : uint8_t {
  kArray = 0,
  kSingle = 1,
};

enum class DaosAkeyEncoding : uint8_t {
  kString = 0,
  kU64Seq = 1,
  kU64SplitMix64 = 2,
};

int ReadContUserAttr(daos_handle_t coh, const char* attr_name,
                     std::string* out_val) {
  const char* names[1] = {attr_name};
  void* bufs[1] = {nullptr};
  size_t sizes[1] = {0};
  int rc = daos_cont_get_attr(coh, 1, names, bufs, sizes, nullptr);
  if (rc != 0) return rc;
  std::string val(sizes[0], '\0');
  if (sizes[0] > 0) {
    bufs[0] = val.data();
    rc = daos_cont_get_attr(coh, 1, names, bufs, sizes, nullptr);
    if (rc != 0) return rc;
  }
  *out_val = std::move(val);
  return 0;
}

int WriteContUserAttr(daos_handle_t coh, const char* name,
                      std::string_view val) {
  const char* names[1] = {name};
  const void* vals[1] = {val.data()};
  const size_t sizes[1] = {val.size()};
  return daos_cont_set_attr(coh, 1, names, vals, sizes, nullptr);
}

int DeleteContUserAttr(daos_handle_t coh, const char* name) {
  const char* names[1] = {name};
  int rc = daos_cont_del_attr(coh, 1, names, nullptr);
  return rc == -DER_NONEXIST ? 0 : rc;
}

uint64_t CsumStrToDaosProp(const std::string& csum) {
  if (csum == "crc16") return DAOS_PROP_CO_CSUM_CRC16;
  if (csum == "crc32") return DAOS_PROP_CO_CSUM_CRC32;
  if (csum == "crc64") return DAOS_PROP_CO_CSUM_CRC64;
  if (csum == "adler32") return DAOS_PROP_CO_CSUM_ADLER32;
  return DAOS_PROP_CO_CSUM_OFF;
}

int CreateContWithProps(daos_handle_t poh, const std::string& label,
                        uint32_t rd_fac, uint32_t rd_lvl, uint32_t ec_cell_sz,
                        const std::string& csum, uint32_t csum_chunk_size,
                        bool csum_server_verify, std::string* out_uuid) {
  daos_prop_t* prop = daos_prop_alloc(6);
  if (prop == nullptr) return -DER_NOMEM;
  auto set = [&](size_t i, uint32_t type, uint64_t value) {
    prop->dpp_entries[i].dpe_type = type;
    prop->dpp_entries[i].dpe_val = value;
  };
  set(0, DAOS_PROP_CO_REDUN_FAC, rd_fac);
  set(1, DAOS_PROP_CO_REDUN_LVL, rd_lvl);
  set(2, DAOS_PROP_CO_EC_CELL_SZ, ec_cell_sz);
  set(3, DAOS_PROP_CO_CSUM, CsumStrToDaosProp(csum));
  set(4, DAOS_PROP_CO_CSUM_CHUNK_SIZE, csum_chunk_size);
  set(5, DAOS_PROP_CO_CSUM_SERVER_VERIFY,
      csum != "off" && csum_server_verify ? DAOS_PROP_CO_CSUM_SV_ON
                                          : DAOS_PROP_CO_CSUM_SV_OFF);
  uuid_t uuid{};
  int rc =
      daos_cont_create_with_label(poh, label.c_str(), prop, &uuid, nullptr);
  daos_prop_free(prop);
  if (rc == 0) *out_uuid = FormatUuidLower(uuid);
  return rc;
}

int QueryContStatusAndProps(daos_handle_t coh, bool* out_unclean,
                            uint32_t* out_rd_fac, uint32_t* out_ec_cell_sz) {
  daos_prop_t* prop = daos_prop_alloc(3);
  if (prop == nullptr) return -DER_NOMEM;
  prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_STATUS;
  prop->dpp_entries[1].dpe_type = DAOS_PROP_CO_REDUN_FAC;
  prop->dpp_entries[2].dpe_type = DAOS_PROP_CO_EC_CELL_SZ;
  int rc = daos_cont_query(coh, nullptr, prop, nullptr);
  if (rc == 0) {
    struct daos_co_status status {};
    daos_prop_val_2_co_status(prop->dpp_entries[0].dpe_val, &status);
    *out_unclean = status.dcs_status == DAOS_PROP_CO_UNCLEAN;
    if (out_rd_fac) *out_rd_fac = prop->dpp_entries[1].dpe_val;
    if (out_ec_cell_sz) *out_ec_cell_sz = prop->dpp_entries[2].dpe_val;
  }
  daos_prop_free(prop);
  return rc;
}

Status CheckContClean(daos_handle_t coh, const std::string& label,
                      uint32_t* rd_fac = nullptr,
                      uint32_t* ec_cell_sz = nullptr) {
  bool unclean = false;
  int rc = QueryContStatusAndProps(coh, &unclean, rd_fac, ec_cell_sz);
  if (rc != 0) return Status::IoError("query " + label + ": " + d_errdesc(rc));
  if (unclean) return Status::IoError("DAOS container is UNCLEAN: " + label);
  return Status::OK();
}

Status ReadLayout(daos_handle_t coh, const DaosOptions& opts, const char* role,
                  const std::string& expected_peer, std::string* peer) {
  std::string json, err;
  int rc =
      ReadContUserAttr(coh, DaosFsLayoutAttrName(opts.fs_id).c_str(), &json);
  if (rc != 0) return StatusFromDaos(rc, false);
  if (!VerifyDaosLayoutAttrJson(json, opts, &err, role, expected_peer, peer)) {
    return Status::InvalidParam(err);
  }
  return Status::OK();
}

int PunchFsOidsInContainer(daos_handle_t coh, const DaosOptions& opts,
                           const std::string& oc_name, uint64_t hi_lo_tag) {
  const auto cid = ParseDaosOclassId(oc_name);
  if (cid == OC_UNKNOWN) return -DER_INVAL;
  daos_handle_t eq = DAOS_HDL_INVAL;
  int rc = daos_eq_create(&eq);
  if (rc != 0) return rc;

  constexpr uint32_t kPunchBatch = 64;
  std::vector<daos_event_t> events(kPunchBatch);
  daos_handle_t handles[kPunchBatch]{};
  for (uint32_t base = 0; base < opts.obj_shards && rc == 0;
       base += kPunchBatch) {
    uint32_t launched = 0;
    const auto count = std::min(kPunchBatch, opts.obj_shards - base);
    for (; launched < count; ++launched) {
      daos_obj_id_t oid{};
      oid.hi = opts.fs_id;
      oid.lo = hi_lo_tag | (base + launched + 1);
      rc = daos_obj_generate_oid(coh, &oid, FsObjectType(opts), cid, 0, 0);
      if (rc != 0) break;
      auto& oh = handles[launched];
      auto& ev = events[launched];
      rc = daos_obj_open(coh, oid, DAOS_OO_RW, &oh, nullptr);
      if (rc != 0) break;
      rc = daos_event_init(&ev, eq, nullptr);
      if (rc == 0) {
        rc = daos_obj_punch(oh, DAOS_TX_NONE, 0, &ev);
        if (rc != 0) daos_event_fini(&ev);
      }
      if (rc != 0) {
        daos_obj_close(oh, nullptr);
        break;
      }
    }
    // Drain even a partially submitted batch before releasing its handles.
    uint32_t completed = 0;
    while (completed < launched) {
      daos_event_t* ready[kPunchBatch];
      int n = daos_eq_poll(eq, 1, DAOS_EQ_WAIT, kPunchBatch, ready);
      if (n < 0) {
        // Force teardown while all outstanding events still have storage.
        daos_eq_destroy(eq, DAOS_EQ_DESTROY_FORCE);
        for (uint32_t i = 0; i < launched; ++i)
          daos_obj_close(handles[i], nullptr);
        return rc != 0 ? rc : n;
      }
      for (int i = 0; i < n; ++i) {
        int err = ready[i]->ev_error;
        if (rc == 0 && err != -DER_NONEXIST) rc = err;
        daos_event_fini(ready[i]);
      }
      completed += n;
    }
    for (uint32_t i = 0; i < launched; ++i) daos_obj_close(handles[i], nullptr);
  }
  int eq_rc = daos_eq_destroy(eq, 0);
  if (rc == 0) rc = eq_rc;
  return rc;
}

// Process-wide singleton managing reference-counted daos_init/daos_fini and
// shared Pool / Container handles across multi-FS processes (dingo-mds GC,
// dingo-cache, multi-mount SDK clients).
class DaosRuntime {
 public:
  struct PoolHandleGuard {
    explicit PoolHandleGuard(daos_handle_t handle) : poh(handle) {}
    PoolHandleGuard(const PoolHandleGuard&) = delete;
    PoolHandleGuard& operator=(const PoolHandleGuard&) = delete;
    ~PoolHandleGuard() {
      int rc = daos_pool_disconnect(poh, nullptr);
      if (rc != 0) {
        LOG(WARNING) << "daos_pool_disconnect failed: " << d_errdesc(rc);
      }
    }

    daos_handle_t poh{DAOS_HDL_INVAL};
  };

  struct ContHandleGuard {
    ContHandleGuard(std::shared_ptr<const PoolHandleGuard> pool,
                    daos_handle_t handle)
        : pool_guard(std::move(pool)), coh(handle) {}
    ContHandleGuard(const ContHandleGuard&) = delete;
    ContHandleGuard& operator=(const ContHandleGuard&) = delete;
    ~ContHandleGuard() {
      int rc = daos_cont_close(coh, nullptr);
      if (rc != 0) {
        LOG(WARNING) << "daos_cont_close failed: " << d_errdesc(rc);
      }
    }

    std::shared_ptr<const PoolHandleGuard> pool_guard;
    daos_handle_t coh{DAOS_HDL_INVAL};
  };

  struct PoolConn {
    std::string sys;
    std::string pool_arg;
    std::string pool_uuid;
    std::shared_mutex mu;
    std::shared_ptr<const PoolHandleGuard> poh_guard;
    int refs{0};

    std::shared_ptr<const PoolHandleGuard> SnapshotHandle() {
      std::shared_lock lock(mu);
      return poh_guard;
    }
  };

  struct ContConn {
    std::shared_ptr<PoolConn> pool;
    std::string cont_arg;
    std::string cont_uuid;
    std::shared_mutex mu;
    std::shared_ptr<const ContHandleGuard> coh_guard;
    int refs{0};

    std::shared_ptr<const ContHandleGuard> SnapshotHandle() {
      std::shared_lock lock(mu);
      return coh_guard;
    }
  };

  static DaosRuntime& Instance() {
    static DaosRuntime* inst = new DaosRuntime();
    return *inst;
  }

  int AcquireDaos() {
    std::lock_guard<std::mutex> lock(mu_);
    return AcquireDaosLocked();
  }

  void ReleaseDaos() {
    std::lock_guard<std::mutex> lock(mu_);
    ReleaseDaosLocked();
  }

  int AcquirePool(const std::string& sys, const std::string& pool,
                  std::shared_ptr<PoolConn>* out) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string key = sys + '\0' + pool;
    auto it = pools_by_key_.find(key);
    if (it != pools_by_key_.end()) {
      ++it->second->refs;
      *out = it->second;
      return 0;
    }

    int rc = AcquireDaosLocked();
    if (rc != 0) return rc;

    daos_handle_t poh = DAOS_HDL_INVAL;
    daos_pool_info_t pinfo{};
    pinfo.pi_bits = 0;
    const char* sys_c = sys.empty() ? nullptr : sys.c_str();
    rc = daos_pool_connect(pool.c_str(), sys_c, DAOS_PC_RW, &poh, &pinfo,
                           nullptr);
    if (rc != 0) {
      ReleaseDaosLocked();
      return rc;
    }

    const std::string uuid_str = FormatUuidLower(pinfo.pi_uuid);
    const std::string uuid_key = sys + '\0' + uuid_str;
    auto uit = pools_by_key_.find(uuid_key);
    if (uit != pools_by_key_.end()) {
      // Already connected under UUID/label alias: reuse single poh!
      daos_pool_disconnect(poh, nullptr);
      ReleaseDaosLocked();
      auto conn = uit->second;
      ++conn->refs;
      pools_by_key_[key] = conn;
      *out = conn;
      return 0;
    }

    auto conn = std::make_shared<PoolConn>();
    conn->sys = sys;
    conn->pool_arg = pool;
    conn->pool_uuid = uuid_str;
    conn->poh_guard = std::make_shared<PoolHandleGuard>(poh);
    conn->refs = 1;
    pools_by_key_[key] = conn;
    pools_by_key_[uuid_key] = conn;
    *out = std::move(conn);
    return 0;
  }

  void ReleasePool(std::shared_ptr<PoolConn> conn) {
    if (!conn) return;
    std::unique_lock lock(mu_);
    if (--conn->refs > 0) return;

    for (auto it = pools_by_key_.begin(); it != pools_by_key_.end();) {
      if (it->second == conn) {
        it = pools_by_key_.erase(it);
      } else {
        ++it;
      }
    }
    std::unique_lock plock(conn->mu);
    auto old_poh = std::move(conn->poh_guard);
    plock.unlock();
    lock.unlock();
    old_poh.reset();
    lock.lock();
    ReleaseDaosLocked();
  }

  int AcquireContainer(const std::shared_ptr<PoolConn>& pool,
                       const std::string& container,
                       std::shared_ptr<ContConn>* out) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string prefix = pool->sys + '\0' + pool->pool_uuid + '\0';
    const std::string key = prefix + container;
    auto it = conts_by_key_.find(key);
    if (it != conts_by_key_.end()) {
      ++it->second->refs;
      ++pool->refs;
      *out = it->second;
      return 0;
    }

    auto pool_guard = pool->SnapshotHandle();
    if (!pool_guard || daos_handle_is_inval(pool_guard->poh)) {
      return -DER_NO_HDL;
    }
    daos_handle_t coh = DAOS_HDL_INVAL;
    daos_cont_info_t cinfo{};
    int rc = daos_cont_open(pool_guard->poh, container.c_str(), DAOS_COO_RW,
                            &coh, &cinfo, nullptr);
    if (rc != 0) {
      return rc;
    }

    const std::string cuuid = FormatUuidLower(cinfo.ci_uuid);
    const std::string uuid_key = prefix + cuuid;
    auto uit = conts_by_key_.find(uuid_key);
    if (uit != conts_by_key_.end()) {
      daos_cont_close(coh, nullptr);
      auto conn = uit->second;
      ++conn->refs;
      ++pool->refs;
      conts_by_key_[key] = conn;
      *out = conn;
      return 0;
    }

    ++pool->refs;
    auto conn = std::make_shared<ContConn>();
    conn->pool = pool;
    conn->cont_arg = container;
    conn->cont_uuid = cuuid;
    conn->coh_guard = std::make_shared<ContHandleGuard>(pool_guard, coh);
    conn->refs = 1;
    conts_by_key_[key] = conn;
    conts_by_key_[uuid_key] = conn;
    *out = std::move(conn);
    return 0;
  }

  void ReleaseContainer(std::shared_ptr<ContConn> conn) {
    if (!conn) return;
    std::shared_ptr<PoolConn> pool_to_rel;
    std::shared_ptr<const ContHandleGuard> old_coh;
    {
      std::lock_guard<std::mutex> lock(mu_);
      pool_to_rel = conn->pool;
      if (--conn->refs == 0) {
        for (auto it = conts_by_key_.begin(); it != conts_by_key_.end();) {
          if (it->second == conn) {
            it = conts_by_key_.erase(it);
          } else {
            ++it;
          }
        }
        std::unique_lock clock(conn->mu);
        old_coh = std::move(conn->coh_guard);
      }
    }
    old_coh.reset();
    ReleasePool(std::move(pool_to_rel));
  }

  int ReconnectHandles(
      const std::shared_ptr<PoolConn>& pool,
      const std::shared_ptr<ContConn>& cont,
      const std::shared_ptr<ContConn>& secondary_cont = nullptr) {
    std::shared_ptr<const PoolHandleGuard> old_poh;
    std::shared_ptr<const ContHandleGuard> old_coh, old_sec_coh;
    std::lock_guard<std::mutex> lock(mu_);
    if (!pool) return -DER_INVAL;
    daos_handle_t new_poh = DAOS_HDL_INVAL;
    const char* sys_c = pool->sys.empty() ? nullptr : pool->sys.c_str();
    const auto& target =
        !pool->pool_uuid.empty() ? pool->pool_uuid : pool->pool_arg;
    int rc = daos_pool_connect(target.c_str(), sys_c, DAOS_PC_RW, &new_poh,
                               nullptr, nullptr);
    if (rc != 0) return rc;
    auto new_pool_guard = std::make_shared<PoolHandleGuard>(new_poh);
    {
      std::unique_lock plock(pool->mu);
      old_poh = std::move(pool->poh_guard);
      pool->poh_guard = new_pool_guard;
    }
    auto reopen_cont = [&](const std::shared_ptr<ContConn>& c,
                           std::shared_ptr<const ContHandleGuard>& old) {
      daos_handle_t new_coh = DAOS_HDL_INVAL;
      const auto& name = !c->cont_uuid.empty() ? c->cont_uuid : c->cont_arg;
      int err = daos_cont_open(new_pool_guard->poh, name.c_str(), DAOS_COO_RW,
                               &new_coh, nullptr, nullptr);
      if (err != 0) return err;
      std::unique_lock clock(c->mu);
      old = std::move(c->coh_guard);
      c->coh_guard = std::make_shared<ContHandleGuard>(new_pool_guard, new_coh);
      return 0;
    };
    if (cont) rc = reopen_cont(cont, old_coh);
    if (rc == 0 && secondary_cont && secondary_cont != cont) {
      rc = reopen_cont(secondary_cont, old_sec_coh);
    }
    return rc;
  }

 private:
  int AcquireDaosLocked() {
    if (daos_refs_ == 0) {
      if (std::getenv("CRT_CTX_NUM") == nullptr) {
        const int ctx_num = ResolveDaosContextCount(
            FLAGS_daos_event_queues, std::thread::hardware_concurrency());
        if (setenv("CRT_CTX_NUM", std::to_string(ctx_num).c_str(), 0) != 0) {
          PLOG(WARNING) << "Failed to set CRT_CTX_NUM";
        }
      }
      int rc = daos_init();
      if (rc != 0) {
        LOG(ERROR) << "daos_init failed: " << d_errdesc(rc);
        return rc;
      }
    }
    ++daos_refs_;
    return 0;
  }

  void ReleaseDaosLocked() {
    if (daos_refs_ <= 0) return;
    if (--daos_refs_ == 0) {
      int rc = daos_fini();
      if (rc != 0) {
        LOG(WARNING) << "daos_fini failed: " << d_errdesc(rc);
      }
    }
  }

  std::mutex mu_;
  int daos_refs_{0};
  std::unordered_map<std::string, std::shared_ptr<PoolConn>> pools_by_key_;
  std::unordered_map<std::string, std::shared_ptr<ContConn>> conts_by_key_;
};

}  // namespace

// ============================================================================
// Control-Plane DAOS Lifecycle & Space Query Implementations
// ============================================================================

Status ProvisionDaosContainerForCreateFs(DaosOptions* opts,
                                         DaosProvisionState* state) {
  if (state != nullptr) *state = {};
  if (opts == nullptr) return Status::InvalidParam("DaosOptions is null");
  if (opts->fs_id == 0) {
    return Status::InvalidParam("DAOS fs_id must be > 0");
  }

  const bool user_set_ec_cell_sz = (opts->ec_cell_sz != 0);
  std::string err;
  if (!NormalizeAndValidateDaosLayout(opts, &err)) {
    return Status::InvalidParam(err);
  }
  if (opts->exclusive_container && opts->container.empty() &&
      opts->container_uuid.empty()) {
    opts->container = "dingofs_" + std::to_string(opts->fs_id);
  }
  if (opts->container.empty()) {
    return Status::InvalidParam("DAOS container base label must be specified");
  }
  if (!ValidateDaosContainerBaseLabel(opts->container, &err)) {
    return Status::InvalidParam(err);
  }

  auto& runtime = DaosRuntime::Instance();
  std::shared_ptr<DaosRuntime::PoolConn> pool;
  int rc = runtime.AcquirePool(opts->sys, opts->EffectivePool(), &pool);
  if (rc != 0) return StatusFromDaos(rc, false);
  absl::Cleanup release_pool = [&] { runtime.ReleasePool(std::move(pool)); };
  auto poh_guard = pool->SnapshotHandle();
  if (!poh_guard || daos_handle_is_inval(poh_guard->poh)) {
    return StatusFromDaos(-DER_NO_HDL, false);
  }
  const auto poh = poh_guard->poh;
  opts->pool_uuid = pool->pool_uuid;

  const uint32_t replicas = ParseDaosRpReplicas(opts->rp_oclass);
  if (replicas == 0) return Status::InvalidParam("invalid DAOS rp_oclass");
  const uint32_t max_rp_rf = replicas - 1;
  if (IsDaosEcOclassNone(opts->ec_oclass) && opts->rd_fac_set &&
      opts->rd_fac > max_rp_rf) {
    return Status::InvalidParam("DAOS rd_fac exceeds rp_oclass tolerance");
  }

  struct Container {
    daos_handle_t coh{DAOS_HDL_INVAL};
    std::string uuid;
    std::string old_mode;
    bool had_mode{false};
    bool created{false};
    bool wrote_mode{false};
    bool wrote_layout{false};
    uint32_t rd_fac{0};
    uint32_t cell_sz{0};
  };
  Container rp, ec;
  const auto layout_key = DaosFsLayoutAttrName(opts->fs_id);
  bool success = false;
  absl::Cleanup cleanup = [&] {
    for (auto* c : {&rp, &ec}) {
      if (!daos_handle_is_inval(c->coh)) {
        if (!success && !c->created) {
          if (c->wrote_layout) DeleteContUserAttr(c->coh, layout_key.c_str());
          if (c->wrote_mode) {
            if (c->had_mode) {
              WriteContUserAttr(c->coh, kDaosContModeAttrName, c->old_mode);
            } else if (opts->exclusive_container) {
              DeleteContUserAttr(c->coh, kDaosContModeAttrName);
            }
          }
        }
        daos_cont_close(c->coh, nullptr);
      }
      if (!success && c->created) {
        daos_cont_destroy(poh, c->uuid.c_str(), 1, nullptr);
      }
    }
  };

  auto open_cont = [&](const std::string& label, uint32_t target_rf,
                       Container* c) -> Status {
    daos_cont_info_t info{};
    int err_rc = daos_cont_open(poh, label.c_str(), DAOS_COO_RW, &c->coh, &info,
                                nullptr);
    if (opts->exclusive_container && err_rc == -DER_NONEXIST) {
      err_rc = CreateContWithProps(
          poh, label, target_rf, opts->rd_lvl, opts->ec_cell_sz, opts->csum,
          opts->csum_chunk_size, opts->csum_server_verify, &c->uuid);
      if (err_rc != 0) return StatusFromDaos(err_rc, false);
      c->created = true;
      c->rd_fac = target_rf;
      err_rc = daos_cont_open(poh, c->uuid.c_str(), DAOS_COO_RW, &c->coh,
                              nullptr, nullptr);
      return StatusFromDaos(err_rc, false);
    }
    if (err_rc != 0) return StatusFromDaos(err_rc, false);
    c->uuid = FormatUuidLower(info.ci_uuid);
    err_rc = ReadContUserAttr(c->coh, kDaosContModeAttrName, &c->old_mode);
    if (err_rc != 0 && err_rc != -DER_NONEXIST) {
      return StatusFromDaos(err_rc, false);
    }
    c->had_mode = err_rc == 0;
    if (opts->exclusive_container && c->had_mode) {
      return Status::Exist("DAOS container already claimed: " + label);
    }
    if (!opts->exclusive_container) {
      if (c->old_mode == kDaosContModeExclusive) {
        return Status::InvalidParam("DAOS container marked exclusive: " +
                                    label);
      }
      std::string layout;
      err_rc = ReadContUserAttr(c->coh, layout_key.c_str(), &layout);
      if (err_rc == 0)
        return Status::Exist("DAOS layout already exists: " + label);
      if (err_rc != -DER_NONEXIST) return StatusFromDaos(err_rc, false);
    }
    return CheckContClean(c->coh, label, &c->rd_fac, &c->cell_sz);
  };

  const uint32_t target_rp_rf =
      opts->rd_fac_set ? std::min(opts->rd_fac, max_rp_rf) : max_rp_rf;
  Status st =
      open_cont(DaosRpContainerLabel(opts->container), target_rp_rf, &rp);
  if (!st.ok()) return st;
  if (rp.rd_fac > max_rp_rf) {
    return Status::InvalidParam(
        "existing RP container rd_fac exceeds rp_oclass tolerance");
  }

  const auto otype = FsObjectType(*opts);
  if (IsDaosEcOclassAuto(opts->ec_oclass)) {
    auto can_place = [&](daos_oclass_id_t cid) {
      daos_obj_id_t probe{};
      probe.lo = 1;
      return daos_obj_generate_oid(rp.coh, &probe, otype, cid, 0, 0) == 0;
    };
    if (can_place(OC_EC_4P2GX)) {
      opts->ec_oclass = "EC_4P2GX";
    } else if (can_place(OC_EC_2P1GX)) {
      opts->ec_oclass = "EC_2P1GX";
    } else {
      opts->ec_oclass = kDaosEcOclassNone;
      opts->full_stripe_bytes = 0;
    }
    LOG(INFO) << "DAOS AUTO resolved ec_oclass=" << opts->ec_oclass;
  }
  DaosContainerRdFac rf;
  if (!NormalizeAndValidateDaosLayout(opts, &err) ||
      !ResolveDaosContainerRdFac(*opts, &rf, &err)) {
    return Status::InvalidParam(err);
  }
  const bool has_ec = HasConcreteDaosEcOclass(opts->ec_oclass);
  if (has_ec) {
    st = open_cont(DaosEcContainerLabel(opts->container), rf.ec_rd_fac, &ec);
    if (!st.ok()) return st;
    if (ec.rd_fac > ParseDaosEcParityCells(opts->ec_oclass)) {
      return Status::InvalidParam(
          "existing EC container rd_fac exceeds EC parity");
    }
    if (ec.cell_sz > 0) {
      if (user_set_ec_cell_sz && opts->ec_cell_sz != ec.cell_sz) {
        return Status::InvalidParam(
            "ec_cell_sz conflicts with existing EC container");
      }
      opts->ec_cell_sz = ec.cell_sz;
      if (static_cast<uint64_t>(ParseDaosEcDataCells(opts->ec_oclass)) *
              ec.cell_sz >
          opts->full_stripe_bytes) {
        return Status::InvalidParam(
            "existing EC stripe exceeds full_stripe_bytes");
      }
    }
    rc =
        PinConcreteDaosOclass(ec.coh, otype, opts->ec_oclass, &opts->ec_oclass);
    if (rc != 0) return StatusFromDaos(rc, false);
  }
  rc = PinConcreteDaosOclass(rp.coh, otype, opts->rp_oclass, &opts->rp_oclass);
  if (rc != 0) return StatusFromDaos(rc, false);

  const char* mode =
      opts->exclusive_container ? kDaosContModeExclusive : kDaosContModeShared;
  auto write_layout = [&](Container* c, const char* role,
                          const std::string& peer) {
    int wrc = WriteContUserAttr(c->coh, kDaosContModeAttrName, mode);
    if (wrc != 0) return wrc;
    c->wrote_mode = !c->had_mode || c->old_mode != mode;
    wrc = WriteContUserAttr(c->coh, layout_key.c_str(),
                            SerializeDaosLayoutAttr(*opts, role, peer));
    c->wrote_layout = wrc == 0;
    return wrc;
  };
  rc = write_layout(&rp, kDaosContRoleRp, ec.uuid);
  if (rc == 0 && has_ec) rc = write_layout(&ec, kDaosContRoleEc, rp.uuid);
  if (rc != 0) return StatusFromDaos(rc, false);

  opts->rp_container_uuid = rp.uuid;
  opts->container_uuid = has_ec ? ec.uuid : rp.uuid;
  opts->rd_fac = has_ec ? ec.rd_fac : rp.rd_fac;
  opts->rd_fac_set = true;
  if (state != nullptr) {
    state->created_rp = rp.created;
    state->created_ec = ec.created;
  }
  success = true;
  return Status::OK();
}

Status RollbackDaosContainerForCreateFs(const DaosOptions& opts,
                                        const DaosProvisionState& state) {
  auto& runtime = DaosRuntime::Instance();
  std::shared_ptr<DaosRuntime::PoolConn> pool;
  int rc = runtime.AcquirePool(opts.sys, opts.EffectivePool(), &pool);
  if (rc != 0) return StatusFromDaos(rc, false);
  absl::Cleanup release_pool = [&] { runtime.ReleasePool(std::move(pool)); };
  auto poh_guard = pool->SnapshotHandle();
  if (!poh_guard || daos_handle_is_inval(poh_guard->poh)) {
    return StatusFromDaos(-DER_NO_HDL, false);
  }
  const auto poh = poh_guard->poh;
  auto cleanup_cont = [&](const std::string& target, bool created) -> Status {
    if (target.empty()) return Status::OK();
    if (opts.exclusive_container && created) {
      return StatusFromDaos(daos_cont_destroy(poh, target.c_str(), 1, nullptr),
                            true);
    }
    daos_handle_t coh = DAOS_HDL_INVAL;
    int crc = daos_cont_open(poh, target.c_str(), DAOS_COO_RW, &coh, nullptr,
                             nullptr);
    if (crc != 0) return StatusFromDaos(crc, true);
    crc = DeleteContUserAttr(coh, DaosFsLayoutAttrName(opts.fs_id).c_str());
    if (opts.exclusive_container) {
      int mrc = DeleteContUserAttr(coh, kDaosContModeAttrName);
      if (crc == 0) crc = mrc;
    }
    daos_cont_close(coh, nullptr);
    return StatusFromDaos(crc, true);
  };

  std::string rp = opts.rp_container_uuid;
  if (!HasConcreteDaosEcOclass(opts.ec_oclass)) {
    if (!opts.container_uuid.empty()) rp = opts.container_uuid;
    if (rp.empty() && !opts.container.empty())
      rp = DaosRpContainerLabel(opts.container);
    return cleanup_cont(rp, state.created_rp);
  }
  std::string ec = opts.container_uuid;
  if (ec.empty() && !opts.container.empty())
    ec = DaosEcContainerLabel(opts.container);
  if (rp.empty() && !ec.empty()) {
    daos_handle_t coh = DAOS_HDL_INVAL;
    if (daos_cont_open(poh, ec.c_str(), DAOS_COO_RO, &coh, nullptr, nullptr) ==
        0) {
      ReadLayout(coh, opts, kDaosContRoleEc, "", &rp);
      daos_cont_close(coh, nullptr);
    }
  }
  if (rp.empty() && !opts.container.empty())
    rp = DaosRpContainerLabel(opts.container);
  Status st_rp = cleanup_cont(rp, state.created_rp);
  Status st_ec = cleanup_cont(ec, state.created_ec);
  return !st_rp.ok() ? st_rp : st_ec;
}

Status RecycleDaosFsData(const DaosOptions& raw_opts) {
  if (raw_opts.fs_id == 0)
    return Status::InvalidParam("DAOS fs_id must be > 0");
  DaosOptions opts = raw_opts;
  std::string err;
  if (!NormalizeAndValidateDaosLayout(&opts, &err))
    return Status::InvalidParam(err);
  if (IsDaosEcOclassAuto(opts.ec_oclass)) {
    return Status::InvalidParam(
        "DAOS ec_oclass must be concrete or NONE for RecycleDaosFsData");
  }
  if (opts.EffectiveContainer().empty())
    return Status::InvalidParam("missing DAOS container");
  auto& runtime = DaosRuntime::Instance();
  std::shared_ptr<DaosRuntime::PoolConn> pool;
  int rc = runtime.AcquirePool(opts.sys, opts.EffectivePool(), &pool);
  if (rc != 0) return StatusFromDaos(rc, false);
  absl::Cleanup release_pool = [&] { runtime.ReleasePool(std::move(pool)); };
  auto poh_guard = pool->SnapshotHandle();
  if (!poh_guard || daos_handle_is_inval(poh_guard->poh)) {
    return StatusFromDaos(-DER_NO_HDL, false);
  }
  const auto poh = poh_guard->poh;
  const auto flags = opts.exclusive_container ? DAOS_COO_RO : DAOS_COO_RW;
  auto check_destroy = [](daos_handle_t coh) -> Status {
    std::string mode;
    int mrc = ReadContUserAttr(coh, kDaosContModeAttrName, &mode);
    if (mrc == 0 && mode == kDaosContModeExclusive) return Status::OK();
    if (mrc != 0 && mrc != -DER_NONEXIST) return StatusFromDaos(mrc, false);
    return Status::InvalidParam(
        "refusing to destroy DAOS container without explicit exclusive mode");
  };
  auto punch = [&](daos_handle_t coh, const std::string& oc, uint64_t tag) {
    int prc = PunchFsOidsInContainer(coh, opts, oc, tag);
    if (prc == 0)
      prc = DeleteContUserAttr(coh, DaosFsLayoutAttrName(opts.fs_id).c_str());
    return StatusFromDaos(prc, false);
  };
  std::string ec_uuid;
  auto recycle_rp = [&](const std::string& rp) -> Status {
    daos_handle_t coh = DAOS_HDL_INVAL;
    int rrc = daos_cont_open(poh, rp.c_str(), flags, &coh, nullptr, nullptr);
    if (rrc != 0) return StatusFromDaos(rrc, true);
    Status st = opts.exclusive_container ? check_destroy(coh)
                                         : punch(coh, opts.rp_oclass, 0);
    if (st.ok() && opts.exclusive_container) {
      st = ReadLayout(coh, opts, kDaosContRoleRp, ec_uuid, nullptr);
    }
    daos_cont_close(coh, nullptr);
    if (!st.ok() || !opts.exclusive_container) return st;
    return StatusFromDaos(daos_cont_destroy(poh, rp.c_str(), 1, nullptr), true);
  };
  const bool has_ec = HasConcreteDaosEcOclass(opts.ec_oclass);
  if (!has_ec) {
    return recycle_rp(opts.container_uuid.empty()
                          ? DaosRpContainerLabel(opts.container)
                          : opts.container_uuid);
  }

  const std::string ec = opts.container_uuid.empty()
                             ? DaosEcContainerLabel(opts.container)
                             : opts.container_uuid;
  daos_handle_t coh = DAOS_HDL_INVAL;
  daos_cont_info_t ec_info{};
  rc = daos_cont_open(poh, ec.c_str(), flags, &coh, &ec_info, nullptr);
  if (rc != 0) return StatusFromDaos(rc, true);
  ec_uuid = FormatUuidLower(ec_info.ci_uuid);
  std::string rp = opts.rp_container_uuid;
  {
    absl::Cleanup close_ec = [&] { daos_cont_close(coh, nullptr); };
    if (rp.empty()) {
      Status st = ReadLayout(coh, opts, kDaosContRoleEc, "", &rp);
      if (!opts.exclusive_container && st.IsNotFound()) return Status::OK();
      if (!st.ok()) return st;
      if (rp.empty()) return Status::InvalidParam("missing RP peer UUID");
    }
    if (opts.exclusive_container) {
      Status st = check_destroy(coh);
      if (!st.ok()) return st;
    } else {
      Status st = recycle_rp(rp);
      if (!st.ok()) return st;
      return punch(coh, opts.ec_oclass, 1ULL << 32);
    }
  }
  Status st = recycle_rp(rp);
  if (!st.ok()) return st;
  return StatusFromDaos(daos_cont_destroy(poh, ec.c_str(), 1, nullptr), true);
}

Status QueryDaosPoolSpace(const std::string& sys, const std::string& pool,
                          DaosPoolSpaceInfo* info) {
  if (info == nullptr || pool.empty()) {
    return Status::InvalidParam("DAOS pool or info is empty");
  }
  std::shared_ptr<DaosRuntime::PoolConn> pool_conn;
  int rc = DaosRuntime::Instance().AcquirePool(sys, pool, &pool_conn);
  if (rc != 0) return StatusFromDaos(rc, false);

  absl::Cleanup release_pool = [&] {
    DaosRuntime::Instance().ReleasePool(std::move(pool_conn));
  };
  daos_pool_info_t pinfo{};
  for (int attempt = 0;; ++attempt) {
    auto poh_guard = pool_conn->SnapshotHandle();
    if (!poh_guard || daos_handle_is_inval(poh_guard->poh)) {
      return StatusFromDaos(-DER_NO_HDL, false);
    }
    pinfo = daos_pool_info_t{};
    pinfo.pi_bits = DPI_SPACE | DPI_REBUILD_STATUS;
    rc = daos_pool_query(poh_guard->poh, nullptr, &pinfo, nullptr, nullptr);
    if (attempt != 0 || !IsStaleHandleError(rc) ||
        DaosRuntime::Instance().ReconnectHandles(pool_conn, nullptr) != 0) {
      break;
    }
  }
  if (rc != 0) return StatusFromDaos(rc, false);

  info->scm_total_bytes = pinfo.pi_space.ps_space.s_total[DAOS_MEDIA_SCM];
  info->scm_free_bytes = pinfo.pi_space.ps_space.s_free[DAOS_MEDIA_SCM];
  info->nvme_total_bytes = pinfo.pi_space.ps_space.s_total[DAOS_MEDIA_NVME];
  info->nvme_free_bytes = pinfo.pi_space.ps_space.s_free[DAOS_MEDIA_NVME];
  info->total_targets = pinfo.pi_ntargets;
  info->disabled_targets = pinfo.pi_ndisabled;
  info->rebuild_busy = (pinfo.pi_rebuild_st.rs_version > 0 &&
                        pinfo.pi_rebuild_st.rs_state == DRS_IN_PROGRESS);
  info->rebuild_status = pinfo.pi_rebuild_st.rs_errno;
  return Status::OK();
}

// ============================================================================
// Data-Plane DaosAccesser Implementation
// ============================================================================

struct DaosAccesser::Impl {
  struct ShardTableSnapshot {
    uint64_t gen{0};
    std::shared_ptr<const DaosRuntime::ContHandleGuard> rp_cont_guard;
    std::shared_ptr<const DaosRuntime::ContHandleGuard> ec_cont_guard;
    std::vector<daos_handle_t> rp_ohs;
    std::vector<daos_handle_t> ec_ohs;

    ShardTableSnapshot() = default;
    ShardTableSnapshot(const ShardTableSnapshot&) = delete;
    ShardTableSnapshot& operator=(const ShardTableSnapshot&) = delete;
    ~ShardTableSnapshot() {
      // Also clean up partially opened replacements on reconnect failure.
      for (auto oh : ec_ohs) {
        if (!daos_handle_is_inval(oh)) daos_obj_close(oh, nullptr);
      }
      for (auto oh : rp_ohs) {
        if (!daos_handle_is_inval(oh)) daos_obj_close(oh, nullptr);
      }
    }
  };

  struct OpHeader {
    daos_event_t ev{};
  };

  enum class OpKind : uint8_t { kPut, kGet, kDelete, kBatchDeleteShard };
  enum class Phase : uint8_t { kWrite, kTruncate, kRead, kStat, kDestroy };

  struct BatchDeleteState {
    std::shared_ptr<BatchDeleteObjectAsyncContext> ctx;
    std::atomic<size_t> remaining{1};
    std::atomic<int> first_err{0};

    void Done(int rc) {
      if (rc < 0 && rc != -DER_NONEXIST) {
        int expected = 0;
        first_err.compare_exchange_strong(expected, rc);
      }
      if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        const int err = first_err.load(std::memory_order_acquire);
        ctx->status = err == 0 ? Status::OK() : StatusFromDaos(err, true);
        auto cb = ctx->cb;
        cb(ctx);
      }
    }
  };

  struct BatchPunchGroup {
    bool use_ec{false};
    size_t shard_index{0};
    uint64_t bucket_dkey_u64{0};
    uint64_t wave{0};
    std::string bucket_dkey_str;
    std::vector<uint64_t> akey_u64s;
    std::vector<std::string> akey_strs;
    std::vector<daos_key_t> akey_iovs;
    daos_key_t dkey_iov{};

    void BindKeys(bool integer_keys) {
      if (integer_keys) {
        d_iov_set(&dkey_iov, &bucket_dkey_u64, sizeof(uint64_t));
        akey_iovs.resize(akey_u64s.size());
        for (size_t i = 0; i < akey_iovs.size(); ++i) {
          d_iov_set(&akey_iovs[i], &akey_u64s[i], sizeof(uint64_t));
        }
      } else {
        d_iov_set(&dkey_iov, bucket_dkey_str.data(), bucket_dkey_str.size());
        akey_iovs.resize(akey_strs.size());
        for (size_t i = 0; i < akey_iovs.size(); ++i) {
          d_iov_set(&akey_iovs[i], akey_strs[i].data(), akey_strs[i].size());
        }
      }
    }
  };

  struct Op : OpHeader {
    std::atomic<Op*> next{nullptr};  // Intrusive MPSC link
    // Only the owning reactor touches the active event list.
    Op* active_prev{nullptr};
    Op* active_next{nullptr};
    bool in_active_list{false};
    bool ev_live{false};
    OpKind kind{OpKind::kPut};
    Phase phase{Phase::kWrite};
    int queue_index{0};
    uint64_t known_block_size{0};
    uint64_t seen_gen{0};
    uint32_t retry_attempt{0};
    uint32_t max_retries{0};
    uint64_t retry_at_ns{0};

    uint64_t t_ctx_start_ns{0};
    uint64_t t_daos_enter_ns{0};
    uint64_t t_enqueued_ns{0};
    uint64_t t_reactor_pop_ns{0};
    uint64_t t_launched_ns{0};
    uint64_t t_polled_ns{0};

    char key_inline[kInlineKeyCap]{};
    std::string key_overflow;
    char* key_ptr{key_inline};
    size_t key_len{0};

    daos_handle_t oh{DAOS_HDL_INVAL};
    InlineSgl sgl_buf;

    // Scheme 1 (Array)
    std::shared_ptr<const DaosRuntime::ContHandleGuard> array_cont_guard;
    daos_range_t arr_range{};
    daos_array_iod_t arr_iod{};
    daos_size_t obj_size{0};

    // Scheme 2 (Sharded Obj)
    daos_key_t dkey{};
    daos_key_t akey{};
    uint64_t dkey_u64{0};
    uint64_t akey_u64{0};
    bool punch_dkey{false};
    bool prerouted{false};
    bool prerouted_use_ec{false};
    size_t prerouted_shard{0};
    char dkey_inline[48]{};
    std::unique_ptr<BatchPunchGroup> batch_punch;
    daos_recx_t recx{};
    daos_iod_t obj_iod{};

    struct SliceFanout {
      std::atomic<size_t> remaining{0};
      std::atomic<int> error{0};
      OpKind kind{OpKind::kPut};
      std::shared_ptr<PutObjectAsyncContext> put;
      std::shared_ptr<GetObjectAsyncContext> get;

      void Note(int rc) {
        if (rc < 0) {
          int expected = 0;
          error.compare_exchange_strong(expected, rc,
                                        std::memory_order_relaxed);
        }
      }
    };

    std::shared_ptr<PutObjectAsyncContext> put;
    std::shared_ptr<GetObjectAsyncContext> get;
    std::shared_ptr<DeleteObjectAsyncContext> del;
    std::shared_ptr<BatchDeleteState> batch;
    std::shared_ptr<SliceFanout> fanout;
    daos_off_t slice_off{0};
    daos_size_t slice_len{0};
    char* user_dst{nullptr};
    std::string bounce_buf;

    void SetKey(std::string_view k) {
      key_len = k.size();
      if (key_len <= kInlineKeyCap) {
        std::memcpy(key_inline, k.data(), key_len);
        key_ptr = key_inline;
      } else {
        key_overflow.assign(k.data(), key_len);
        key_ptr = key_overflow.data();
      }
    }

    std::string_view KeyView() const { return {key_ptr, key_len}; }

    void ResetForReuse() {
      next.store(nullptr, std::memory_order_relaxed);
      ev_live = false;
      array_cont_guard.reset();
      oh = DAOS_HDL_INVAL;
      known_block_size = 0;
      seen_gen = 0;
      retry_attempt = 0;
      max_retries = 0;
      retry_at_ns = 0;
      key_len = 0;
      key_ptr = key_inline;
      dkey_u64 = 0;
      akey_u64 = 0;
      punch_dkey = false;
      prerouted = false;
      prerouted_use_ec = false;
      prerouted_shard = 0;
      dkey_inline[0] = '\0';
      batch_punch.reset();
      if (!key_overflow.empty()) key_overflow.clear();
      if (!sgl_buf.extra_iovs.empty()) sgl_buf.extra_iovs.clear();
      put.reset();
      get.reset();
      del.reset();
      batch.reset();
      fanout.reset();
      slice_off = 0;
      slice_len = 0;
      user_dst = nullptr;
      if (!bounce_buf.empty()) {
        bounce_buf.clear();
        bounce_buf.shrink_to_fit();
      }
      t_ctx_start_ns = 0;
      t_daos_enter_ns = 0;
      t_enqueued_ns = 0;
      t_reactor_pop_ns = 0;
      t_launched_ns = 0;
      t_polled_ns = 0;
    }

    void BindArrayIo(daos_off_t offset, daos_size_t len) {
      arr_range.rg_idx = offset;
      arr_range.rg_len = len;
      arr_iod.arr_nr = 1;
      arr_iod.arr_rgs = &arr_range;
      arr_iod.arr_nr_read = 0;
      arr_iod.arr_nr_short_read = 0;
    }

    void BindObjArrayIo(daos_off_t offset, daos_size_t len,
                        daos_size_t iod_size) {
      recx.rx_idx = static_cast<uint64_t>(offset);
      recx.rx_nr = len;
      obj_iod.iod_name = akey;
      obj_iod.iod_type = DAOS_IOD_ARRAY;
      obj_iod.iod_size = iod_size;
      obj_iod.iod_flags = 0;
      obj_iod.iod_nr = 1;
      obj_iod.iod_recxs = &recx;
    }

    void BindObjSingleIo(daos_size_t iod_size) {
      recx.rx_idx = 0;
      recx.rx_nr = 0;
      obj_iod.iod_name = akey;
      obj_iod.iod_type = DAOS_IOD_SINGLE;
      obj_iod.iod_size = iod_size;
      obj_iod.iod_flags = 0;
      obj_iod.iod_nr = 1;
      obj_iod.iod_recxs = nullptr;
    }
  };

  struct alignas(64) Queue {
    daos_handle_t eq{DAOS_HDL_INVAL};
    int index{0};
    int pin_cpu{-1};
    std::thread thread;

    Op stub;
    alignas(64) std::atomic<Op*> mpsc_head{&stub};
    alignas(64) Op* mpsc_tail{&stub};

    int inflight{0};
    Op* active_head{nullptr};
    Op* active_tail{nullptr};
    bool eq_failed{false};

    void AddActive(Op* op) {
      op->active_prev = active_tail;
      op->active_next = nullptr;
      if (active_tail) {
        active_tail->active_next = op;
      } else {
        active_head = op;
      }
      active_tail = op;
      op->in_active_list = true;
    }

    void RemoveActive(Op* op) {
      if (!op->in_active_list) return;
      if (op->active_prev) {
        op->active_prev->active_next = op->active_next;
      } else {
        active_head = op->active_next;
      }
      if (op->active_next) {
        op->active_next->active_prev = op->active_prev;
      } else {
        active_tail = op->active_prev;
      }
      op->active_prev = op->active_next = nullptr;
      op->in_active_list = false;
    }

    uint64_t last_published_safe_gen{0};
    bool has_older_gen_active{false};
    uint64_t local_shard_gen{0};
    std::shared_ptr<const ShardTableSnapshot> local_shard_snap;
    // Reactor-thread-local min-heap for non-blocking backoff retries.
    std::vector<Op*> retry_heap;

    static bool RetryHeapCmp(const Op* a, const Op* b) {
      return a->retry_at_ns > b->retry_at_ns;
    }
    void PushRetry(Op* op) {
      retry_heap.push_back(op);
      std::push_heap(retry_heap.begin(), retry_heap.end(), RetryHeapCmp);
    }
    Op* TopRetry() const { return retry_heap.front(); }
    Op* PopRetry() {
      std::pop_heap(retry_heap.begin(), retry_heap.end(), RetryHeapCmp);
      Op* top = retry_heap.back();
      retry_heap.pop_back();
      return top;
    }

    uint64_t prof_ops{0};
    uint64_t prof_wrapper_in_ns{0};
    uint64_t prof_daos_enq_ns{0};
    uint64_t prof_q_wait_ns{0};
    uint64_t prof_launch_ns{0};
    uint64_t prof_rtt_ns{0};
    uint64_t prof_batch_wait_ns{0};
    uint64_t prof_fini_ns{0};
    uint64_t prof_cb_ns{0};
    uint64_t prof_polls{0};
    uint64_t prof_poll_hits{0};

    DaosQueueReclaimWatermark reclaim_watermark;
    alignas(64) std::atomic<int64_t> active_submits{0};
    alignas(64) std::atomic<int64_t> pending_approx{0};
    alignas(64) std::atomic<bool> sleeping{false};
    std::atomic<bool> stop{false};
    std::mutex sleep_mu;
    std::condition_variable sleep_cv;
    alignas(64) BoundedFreeRing<Op, kOpPoolCap> free_pool;

    void PushMpsc(Op* op) {
      op->next.store(nullptr, std::memory_order_relaxed);
      Op* prev = mpsc_head.exchange(op, std::memory_order_acq_rel);
      prev->next.store(op, std::memory_order_release);
    }

    Op* PopMpsc() {
      Op* t = mpsc_tail;
      Op* n = t->next.load(std::memory_order_acquire);
      if (t == &stub) {
        if (n == nullptr) return nullptr;
        mpsc_tail = n;
        t = n;
        n = n->next.load(std::memory_order_acquire);
      }
      if (n != nullptr) {
        mpsc_tail = n;
        return t;
      }
      Op* h = mpsc_head.load(std::memory_order_acquire);
      if (t != h) {
        return nullptr;
      }
      PushMpsc(&stub);
      n = t->next.load(std::memory_order_acquire);
      if (n != nullptr) {
        mpsc_tail = n;
        return t;
      }
      return nullptr;
    }

    ~Queue() {
      for (Op* op : retry_heap) {
        delete op;
      }
      retry_heap.clear();
      while (Op* op = free_pool.Pop()) {
        delete op;
      }
    }
  };

  // Admit the entire request before touching the pool or any handles. A
  // fanout counts once, since shutdown waits for all queues before stopping
  // any.
  struct Submission {
    explicit Submission(Impl* impl) {
      if (!impl || impl->queues.empty()) return;
      auto* q = impl->queues[tls_tid % impl->queues.size()].get();
      q->active_submits.fetch_add(1, std::memory_order_seq_cst);
      if (impl->closed.load(std::memory_order_seq_cst)) {
        q->active_submits.fetch_sub(1, std::memory_order_release);
        return;
      }
      queue = q;
    }
    Submission(const Submission&) = delete;
    Submission& operator=(const Submission&) = delete;
    ~Submission() { Release(); }
    void Release() {
      if (queue) {
        queue->active_submits.fetch_sub(1, std::memory_order_release);
        queue = nullptr;
      }
    }
    Queue* queue{nullptr};
  };

  static uint64_t NextImplId() {
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
  }

  explicit Impl(const DaosOptions& options) : options(options) {}
  ~Impl() { Shutdown(); }

  bool Start();
  void Shutdown();
  bool OpenLocalShardTables();
  void WakeAllQueues();
  void NotifyReclaimer();
  void ReclaimLoop();
  bool BuildShardTables(ShardTableSnapshot* snap);
  void MaybeReconnectOnStale(int rc, uint64_t seen_gen = 0);
  void ScheduleAsyncReconnect(int rc, uint64_t seen_gen = 0);

  int OidForKey(std::string_view key, daos_obj_id_t* oid) const;
  int OpenArray(const daos_obj_id_t& oid, unsigned int open_mode,
                daos_handle_t* oh,
                std::shared_ptr<const DaosRuntime::ContHandleGuard>*
                    cont_guard_out) const;
  void CloseArray(daos_handle_t* oh) const;

  std::shared_ptr<const ShardTableSnapshot> ShardSnapshot() const {
    std::shared_lock lock(shard_mu);
    return shard_snapshot_;
  }

  void RefreshLocalShardSnapshotIfNeeded(Queue* queue) {
    if (mode != DaosMode::kShardedObj || queue->eq_failed) return;
    const uint64_t latest = reconnect_gen.load(std::memory_order_acquire);
    if (__builtin_expect(
            queue->local_shard_snap && queue->local_shard_gen == latest, 1)) {
      return;
    }

    std::shared_lock lock(shard_mu);
    queue->local_shard_snap = shard_snapshot_;
    const uint64_t new_gen =
        queue->local_shard_snap ? queue->local_shard_snap->gen : 0;
    if (new_gen != queue->local_shard_gen && queue->inflight > 0) {
      queue->has_older_gen_active = true;
    }
    queue->local_shard_gen = new_gen;
  }

  void PublishReclaimSafeGen(Queue* queue) {
    uint64_t cur = kDaosReclaimGenExempt;
    if (mode == DaosMode::kShardedObj && !queue->eq_failed) {
      cur = ComputeQueueDaosReclaimSafeGen(
          queue->local_shard_gen, queue->inflight, &queue->has_older_gen_active,
          queue->active_head);
    }
    if (__builtin_expect(cur != queue->last_published_safe_gen, 0)) {
      queue->reclaim_watermark.safe_gen.store(cur, std::memory_order_release);
      queue->last_published_safe_gen = cur;
    }
  }

  void PrepareKey(Op* op, std::string_view key) const {
    if (use_fs_layout && mode == DaosMode::kShardedObj &&
        otype == DAOS_OT_MULTI_UINT64 && dkey_slice == 0) {
      const auto route = RouteDaosBlockKey(key, op->known_block_size, options);
      const bool use_ec = has_ec_table && route.use_ec;
      op->prerouted = true;
      op->prerouted_use_ec = use_ec;
      op->prerouted_shard = route.shard_index;
      op->punch_dkey = ShouldPunchDaosDkey(
          use_fs_layout, /*is_integer_keys=*/true, has_ec_table, route);
      op->dkey_u64 = route.dkey_u64;
      op->akey_u64 = route.akey_u64;
    } else {
      op->SetKey(key);
    }
  }

  void BindShardedKeys(const ShardTableSnapshot& snap,
                       std::string_view piece_key, uint64_t fallback_size,
                       daos_handle_t* out_oh, daos_key_t* out_dkey,
                       daos_key_t* out_akey, uint64_t* out_dkey_u64,
                       uint64_t* out_akey_u64, bool* out_punch_dkey,
                       char* out_dkey_str_buf, size_t out_dkey_str_cap) const {
    const auto& shard_ohs = snap.rp_ohs;
    if (use_fs_layout) {
      const DaosKeyRoute route =
          RouteDaosBlockKey(piece_key, fallback_size, options);
      const bool use_ec = has_ec_table && route.use_ec;
      const auto& table = use_ec ? snap.ec_ohs : shard_ohs;
      *out_oh = route.shard_index < table.size() ? table[route.shard_index]
                                                 : DAOS_HDL_INVAL;
      if (out_punch_dkey != nullptr) {
        *out_punch_dkey = ShouldPunchDaosDkey(
            true, otype == DAOS_OT_MULTI_UINT64, has_ec_table, route);
      }
      if (otype == DAOS_OT_MULTI_UINT64) {
        *out_dkey_u64 = route.dkey_u64;
        *out_akey_u64 = route.akey_u64;
        d_iov_set(out_dkey, out_dkey_u64, sizeof(uint64_t));
        d_iov_set(out_akey, out_akey_u64, sizeof(uint64_t));
      } else if (route.is_bucketed) {
        int n =
            std::snprintf(out_dkey_str_buf, out_dkey_str_cap,
                          "w%" PRIu64 "_b%zu", route.wave, route.bucket_index);
        d_iov_set(out_dkey, out_dkey_str_buf,
                  static_cast<size_t>(std::max(0, n)));
        d_iov_set(out_akey, const_cast<char*>(piece_key.data()),
                  piece_key.size());
      } else {
        d_iov_set(out_dkey, const_cast<char*>(piece_key.data()),
                  piece_key.size());
        d_iov_set(out_akey, const_cast<char*>(kDataAkey), 1);
      }
      return;
    }

    const bool bucketed = dkey_mode == DaosDkeyMode::kBucket;
    if (out_punch_dkey != nullptr) *out_punch_dkey = !bucketed;
    if (!bucketed) {
      uint64_t h1 = 0, h2 = 0;
      MurmurHash3_128(piece_key.data(), piece_key.size(), 0x53485244ULL, &h1,
                      &h2);
      *out_oh = shard_ohs[static_cast<size_t>(h1 % shard_ohs.size())];
      d_iov_set(out_dkey, const_cast<char*>(piece_key.data()),
                piece_key.size());
      d_iov_set(out_akey, const_cast<char*>(kDataAkey), 1);
      return;
    }
    if (akey_encoding == DaosAkeyEncoding::kString) {
      uint64_t h1 = 0, h2 = 0;
      MurmurHash3_128(piece_key.data(), piece_key.size(), 0x53485244ULL, &h1,
                      &h2);
      *out_oh = shard_ohs[static_cast<size_t>(h1 % shard_ohs.size())];
      const size_t b = static_cast<size_t>(h2 % bucket_dkey_ids.size());
      *out_dkey_u64 = bucket_dkey_ids[b];
      d_iov_set(out_dkey, out_dkey_u64, sizeof(uint64_t));
      d_iov_set(out_akey, const_cast<char*>(piece_key.data()),
                piece_key.size());
      return;
    }
    const uint64_t packed = PackBenchKeyU64(piece_key);
    uint64_t h1 = 0, h2 = 0;
    MurmurHash3_128(&packed, sizeof(uint64_t), 0x53485244ULL, &h1, &h2);
    *out_oh = shard_ohs[static_cast<size_t>(h1 % shard_ohs.size())];
    const size_t b = static_cast<size_t>(h2 % bucket_dkey_ids.size());
    *out_dkey_u64 = bucket_dkey_ids[b];
    d_iov_set(out_dkey, out_dkey_u64, sizeof(uint64_t));
    *out_akey_u64 = (akey_encoding == DaosAkeyEncoding::kU64SplitMix64)
                        ? SplitMix64(packed)
                        : packed;
    d_iov_set(out_akey, out_akey_u64, sizeof(uint64_t));
  }

  Status Put(const std::string& key, const PutPayload& payload);
  Status Get(const std::string& key, std::string* data);
  Status Range(const std::string& key, off_t offset, size_t length,
               char* buffer);
  Status Delete(const std::string& key);
  bool BlockExist(const std::string& key);

  Queue* PickQueue();
  Op* AcquireOp(Queue* queue);
  void ReleaseOp(Queue* queue, Op* op);
  void Enqueue(Queue* queue, Op* op);
  int DrainPending(Queue* queue, int max_count);
  int DrainReadyRetries(Queue* queue, int max_count);
  void CancelAllRetries(Queue* queue, int rc);
  void FailEventQueue(Queue* queue, int rc);
  bool TryScheduleRetryOnReactor(Queue* queue, Op* op, int rc,
                                 bool count_inflight);
  void StartOpOnReactor(Queue* queue, Op* op);
  int Launch(Queue* queue, Op* op);
  int Rearm(Queue* queue, Op* op);
  void OnEvent(Queue* queue, Op* op);
  void Finish(Queue* queue, Op* op, int rc, bool count_inflight);
  void CompleteCallback(Op* op, int rc);
  void ReactorLoop(Queue* queue, std::promise<int> eq_ready);

  DaosOptions options;
  const uint64_t impl_id{NextImplId()};
  bool use_fs_layout{true};
  DaosMode mode{DaosMode::kArray};
  DaosDkeyMode dkey_mode{DaosDkeyMode::kIndependent};
  DaosIodType iod_type{DaosIodType::kArray};
  enum daos_otype_t otype{DAOS_OT_MULTI_HASHED};
  DaosAkeyEncoding akey_encoding{DaosAkeyEncoding::kString};
  size_t dkey_slice{kDkeySlice};

  std::shared_ptr<DaosRuntime::PoolConn> pool_conn;
  std::shared_ptr<DaosRuntime::ContConn> cont_conn;
  std::shared_ptr<DaosRuntime::ContConn> rp_cont_conn;
  std::mutex reconnect_mu;
  std::mutex reconnect_bg_mu;
  std::thread reconnect_bg_thread;
  bool reconnect_in_progress{false};
  mutable std::shared_mutex shard_mu;
  std::atomic<uint64_t> reconnect_gen{0};
  std::shared_ptr<const ShardTableSnapshot> shard_snapshot_;
  // Events can outlive their queue's cached generation (including rearm).
  std::vector<std::shared_ptr<const ShardTableSnapshot>> retired_snapshots_;
  std::mutex reclaim_mu;
  std::condition_variable reclaim_cv;
  std::thread reclaim_thread;
  bool reclaim_stop{false};
  bool reclaim_pending{false};

  daos_oclass_id_t oclass{OC_UNKNOWN};
  daos_oclass_id_t rp_oclass_id{OC_UNKNOWN};
  daos_oclass_id_t ec_oclass_id{OC_UNKNOWN};
  bool has_ec_table{false};
  uint32_t full_stripe_bytes{0};
  size_t shard_mask{0};
  size_t bucket_mask{0};

  daos_size_t chunk_size{0};
  bool truncate{false};
  bool poll_busy{true};
  uint64_t idle_spin_ns{0};
  bool profile{false};
  std::mutex shutdown_mu;
  std::atomic<bool> closed{false};

  std::vector<uint64_t> bucket_dkey_ids;
  std::atomic<uint32_t> async_active_threads{0};
  std::vector<std::unique_ptr<Queue>> queues;
};

bool DaosAccesser::Impl::OpenLocalShardTables() {
  auto next = std::make_shared<ShardTableSnapshot>();
  if (!BuildShardTables(next.get())) return false;

  bool pushed_retired = false;
  {
    std::unique_lock lock(shard_mu);
    next->gen = reconnect_gen.load(std::memory_order_relaxed) + 1;
    if (shard_snapshot_) {
      retired_snapshots_.push_back(std::move(shard_snapshot_));
      pushed_retired = true;
    }
    shard_snapshot_ = std::move(next);
    reconnect_gen.store(shard_snapshot_->gen, std::memory_order_seq_cst);
  }
  if (pushed_retired) {
    WakeAllQueues();
    NotifyReclaimer();
  }
  return true;
}

void DaosAccesser::Impl::WakeAllQueues() {
  for (const auto& queue : queues) {
    std::lock_guard lock(queue->sleep_mu);
    queue->sleep_cv.notify_one();
  }
}

void DaosAccesser::Impl::NotifyReclaimer() {
  {
    std::lock_guard lock(reclaim_mu);
    if (reclaim_stop || closed.load(std::memory_order_acquire)) return;
    reclaim_pending = true;
    if (!reclaim_thread.joinable()) {
      reclaim_thread = std::thread([this] { ReclaimLoop(); });
    }
  }
  reclaim_cv.notify_one();
}

void DaosAccesser::Impl::ReclaimLoop() {
  while (true) {
    std::vector<std::shared_ptr<const ShardTableSnapshot>> to_destroy;
    bool has_remaining = false;
    {
      std::unique_lock lock(shard_mu);
      if (!retired_snapshots_.empty()) {
        const uint64_t min_safe_gen = ComputeDaosMinSafeReclaimGen(queues);
        to_destroy =
            PopReclaimableDaosSnapshots(&retired_snapshots_, min_safe_gen);
        has_remaining = !retired_snapshots_.empty();
      }
    }
    to_destroy.clear();

    std::unique_lock lock(reclaim_mu);
    auto wake = [this] {
      return reclaim_stop || reclaim_pending ||
             closed.load(std::memory_order_acquire);
    };
    if (has_remaining) {
      reclaim_cv.wait_for(lock, std::chrono::milliseconds(50), wake);
    } else {
      reclaim_cv.wait(lock, wake);
    }
    if (reclaim_stop || closed.load(std::memory_order_acquire)) break;
    reclaim_pending = false;
  }
}

bool DaosAccesser::Impl::BuildShardTables(ShardTableSnapshot* snap) {
  auto& shard_ohs = snap->rp_ohs;
  auto& ec_shard_ohs = snap->ec_ohs;
  auto ec_guard = cont_conn->SnapshotHandle();
  auto rp_guard = rp_cont_conn ? rp_cont_conn->SnapshotHandle() : ec_guard;
  if (!ec_guard || daos_handle_is_inval(ec_guard->coh) || !rp_guard ||
      daos_handle_is_inval(rp_guard->coh)) {
    return false;
  }
  snap->rp_cont_guard = rp_guard;
  snap->ec_cont_guard = ec_guard;
  const auto coh = ec_guard->coh;
  if (use_fs_layout) {
    const auto rp_coh = rp_guard->coh;
    const uint32_t nshards = options.obj_shards;
    shard_ohs.assign(nshards, DAOS_HDL_INVAL);
    for (uint32_t s = 0; s < nshards; ++s) {
      daos_obj_id_t oid{};
      oid.hi = options.fs_id;
      oid.lo = static_cast<uint64_t>(s) + 1;
      int rc = daos_obj_generate_oid(rp_coh, &oid, otype, rp_oclass_id, 0, 0);
      if (rc != 0) {
        LOG(ERROR) << "daos_obj_generate_oid RP shard=" << s
                   << " failed: " << d_errdesc(rc);
        return false;
      }
      rc = daos_obj_open(rp_coh, oid, DAOS_OO_RW, &shard_ohs[s], nullptr);
      if (rc != 0) {
        LOG(ERROR) << "daos_obj_open RP shard=" << s
                   << " failed: " << d_errdesc(rc);
        return false;
      }
    }
    if (has_ec_table) {
      ec_shard_ohs.assign(nshards, DAOS_HDL_INVAL);
      for (uint32_t s = 0; s < nshards; ++s) {
        daos_obj_id_t oid{};
        oid.hi = options.fs_id;
        oid.lo = (1ULL << 32) | (static_cast<uint64_t>(s) + 1);
        int rc = daos_obj_generate_oid(coh, &oid, otype, ec_oclass_id, 0, 0);
        if (rc != 0) {
          LOG(ERROR) << "daos_obj_generate_oid EC shard=" << s
                     << " failed: " << d_errdesc(rc);
          return false;
        }
        rc = daos_obj_open(coh, oid, DAOS_OO_RW, &ec_shard_ohs[s], nullptr);
        if (rc != 0) {
          LOG(ERROR) << "daos_obj_open EC shard=" << s
                     << " failed: " << d_errdesc(rc);
          return false;
        }
      }
    }
    return true;
  }

  if (mode == DaosMode::kShardedObj) {
    const uint32_t nshards = FLAGS_daos_obj_shards;
    shard_ohs.assign(nshards, DAOS_HDL_INVAL);
    for (uint32_t s = 0; s < nshards; ++s) {
      daos_obj_id_t oid{};
      oid.lo = static_cast<uint64_t>(s) + 1;
      oid.hi = 0;
      int rc = daos_obj_generate_oid(coh, &oid, otype, oclass, 0, 0);
      if (rc != 0) {
        LOG(ERROR) << "daos_obj_generate_oid shard=" << s
                   << " failed: " << d_errdesc(rc);
        return false;
      }
      rc = daos_obj_open(coh, oid, DAOS_OO_RW, &shard_ohs[s], nullptr);
      if (rc != 0) {
        LOG(ERROR) << "daos_obj_open shard=" << s
                   << " failed: " << d_errdesc(rc);
        return false;
      }
    }
  }
  return true;
}

void DaosAccesser::Impl::MaybeReconnectOnStale(int rc, uint64_t seen_gen) {
  if (!IsStaleHandleError(rc) || !pool_conn || !cont_conn) return;
  std::lock_guard<std::mutex> lock(reconnect_mu);
  if (seen_gen != 0 &&
      seen_gen != reconnect_gen.load(std::memory_order_acquire)) {
    return;
  }
  LOG(WARNING) << "DAOS handle stale (" << d_errdesc(rc)
               << "), attempting pool/container reconnect...";
  int rrc = DaosRuntime::Instance().ReconnectHandles(pool_conn, cont_conn,
                                                     rp_cont_conn);
  if (rrc != 0) {
    LOG(ERROR) << "DAOS reconnect failed: " << d_errdesc(rrc);
    return;
  }
  if (!OpenLocalShardTables()) {
    LOG(ERROR) << "DAOS shard handle reopen after reconnect failed";
  } else {
    LOG(INFO) << "DAOS handle reconnect succeeded for container="
              << options.EffectiveContainer();
  }
}

void DaosAccesser::Impl::ScheduleAsyncReconnect(int rc, uint64_t seen_gen) {
  if (!IsStaleHandleError(rc) || !pool_conn || !cont_conn ||
      closed.load(std::memory_order_acquire)) {
    return;
  }
  if (seen_gen != 0 &&
      seen_gen != reconnect_gen.load(std::memory_order_acquire)) {
    return;
  }
  std::unique_lock<std::mutex> lock(reconnect_bg_mu, std::try_to_lock);
  if (!lock.owns_lock() || reconnect_in_progress ||
      closed.load(std::memory_order_acquire)) {
    return;
  }
  if (reconnect_bg_thread.joinable()) {
    reconnect_bg_thread.join();
  }
  reconnect_in_progress = true;
  reconnect_bg_thread = std::thread([this, rc, seen_gen]() {
    MaybeReconnectOnStale(rc, seen_gen);
    std::lock_guard<std::mutex> done_lock(reconnect_bg_mu);
    reconnect_in_progress = false;
  });
}

bool DaosAccesser::Impl::Start() {
  if (options.EffectivePool().empty() || options.EffectiveContainer().empty()) {
    LOG(ERROR) << "DAOS pool and container must be set";
    return false;
  }

  if (!IsDaosRxmBufferSizeAdequate(std::getenv("FI_OFI_RXM_BUFFER_SIZE"))) {
    LOG(WARNING) << "DAOS recommends FI_OFI_RXM_BUFFER_SIZE >= 32768";
  }
  if (!IsDaosMrcEnabled(std::getenv("CRT_MRC_ENABLE"))) {
    LOG(WARNING) << "DAOS recommends CRT_MRC_ENABLE=1 for RDMA MR cache "
                    "(avoids DAOS-18782 registration storms)";
  }
  if (!IsDaosMrCacheMonitorOptimal(std::getenv("FI_MR_CACHE_MONITOR"))) {
    LOG(WARNING) << "DAOS recommends FI_MR_CACHE_MONITOR=userfaultfd "
                    "(avoids default memhooks lock contention)";
  }
  if (FLAGS_daos_event_queues < 0) {
    LOG(ERROR) << "daos_event_queues must be >= 0";
    return false;
  }

  use_fs_layout = options.use_fs_layout;
  if (use_fs_layout) {
    if (options.fs_id == 0) {
      LOG(ERROR) << "DAOS fs_layout mode requires fs_id > 0 "
                    "(set use_fs_layout=false only for raw benchmark tools)";
      return false;
    }
    std::string err;
    if (!NormalizeAndValidateDaosLayout(&options, &err)) {
      LOG(ERROR) << "Invalid DAOS filesystem layout options: " << err;
      return false;
    }
    if (IsDaosEcOclassAuto(options.ec_oclass)) {
      LOG(ERROR) << "DAOS AUTO ec_oclass must be resolved at CreateFs";
      return false;
    }
    mode = DaosMode::kShardedObj;
    dkey_mode = DaosDkeyMode::kBucket;
    iod_type = DaosIodType::kArray;
    dkey_slice = 0;  // 1 block = 1 unsplit DAOS_IOD_ARRAY value
    otype = FsObjectType(options);
    akey_encoding = (otype == DAOS_OT_MULTI_UINT64) ? DaosAkeyEncoding::kU64Seq
                                                    : DaosAkeyEncoding::kString;
    shard_mask = static_cast<size_t>(options.obj_shards - 1);
    bucket_mask = static_cast<size_t>(options.dkey_buckets - 1);
    full_stripe_bytes = options.full_stripe_bytes;
    poll_busy = options.low_power_poll ? false : FLAGS_daos_poll_busy;
    profile = FLAGS_daos_profile;
  } else {
    bool mode_alias_set_sub = false;
    if (FLAGS_daos_mode == "array") {
      mode = DaosMode::kArray;
    } else if (FLAGS_daos_mode == "sharded_obj") {
      mode = DaosMode::kShardedObj;
    } else if (FLAGS_daos_mode == "indep_array") {
      mode = DaosMode::kShardedObj;
      dkey_mode = DaosDkeyMode::kIndependent;
      iod_type = DaosIodType::kArray;
      mode_alias_set_sub = true;
    } else if (FLAGS_daos_mode == "indep_single") {
      mode = DaosMode::kShardedObj;
      dkey_mode = DaosDkeyMode::kIndependent;
      iod_type = DaosIodType::kSingle;
      mode_alias_set_sub = true;
    } else if (FLAGS_daos_mode == "bucket_array") {
      mode = DaosMode::kShardedObj;
      dkey_mode = DaosDkeyMode::kBucket;
      iod_type = DaosIodType::kArray;
      mode_alias_set_sub = true;
    } else if (FLAGS_daos_mode == "bucket_single") {
      mode = DaosMode::kShardedObj;
      dkey_mode = DaosDkeyMode::kBucket;
      iod_type = DaosIodType::kSingle;
      mode_alias_set_sub = true;
    } else {
      LOG(ERROR) << "Unknown --daos_mode=" << FLAGS_daos_mode;
      return false;
    }
    if (mode == DaosMode::kShardedObj && !mode_alias_set_sub) {
      if (FLAGS_daos_dkey_mode == "independent" ||
          FLAGS_daos_dkey_mode == "indep") {
        dkey_mode = DaosDkeyMode::kIndependent;
      } else if (FLAGS_daos_dkey_mode == "bucket" ||
                 FLAGS_daos_dkey_mode == "bucketed") {
        dkey_mode = DaosDkeyMode::kBucket;
      } else {
        LOG(ERROR) << "Unknown --daos_dkey_mode=" << FLAGS_daos_dkey_mode;
        return false;
      }
      if (FLAGS_daos_iod_type == "array") {
        iod_type = DaosIodType::kArray;
      } else if (FLAGS_daos_iod_type == "single") {
        iod_type = DaosIodType::kSingle;
      } else {
        LOG(ERROR) << "Unknown --daos_iod_type=" << FLAGS_daos_iod_type;
        return false;
      }
    }
    if (FLAGS_daos_array_chunk_size == 0) {
      LOG(ERROR) << "daos_array_chunk_size must be > 0";
      return false;
    }
    if (mode == DaosMode::kShardedObj) {
      if (FLAGS_daos_obj_shards == 0) {
        LOG(ERROR) << "daos_obj_shards must be > 0 in sharded_obj mode";
        return false;
      }
      if (dkey_mode == DaosDkeyMode::kBucket && FLAGS_daos_dkey_buckets == 0) {
        LOG(ERROR) << "daos_dkey_buckets must be > 0 in bucket dkey mode";
        return false;
      }
      if (FLAGS_daos_otype == "multi_hashed" || FLAGS_daos_otype.empty()) {
        otype = DAOS_OT_MULTI_HASHED;
      } else if (FLAGS_daos_otype == "multi_uint64") {
        otype = DAOS_OT_MULTI_UINT64;
      } else if (FLAGS_daos_otype == "dkey_uint64") {
        otype = DAOS_OT_DKEY_UINT64;
      } else if (FLAGS_daos_otype == "akey_uint64") {
        otype = DAOS_OT_AKEY_UINT64;
      } else {
        LOG(ERROR) << "Unknown --daos_otype=" << FLAGS_daos_otype;
        return false;
      }
      if (FLAGS_daos_akey_encoding == "string" ||
          FLAGS_daos_akey_encoding.empty()) {
        akey_encoding = DaosAkeyEncoding::kString;
      } else if (FLAGS_daos_akey_encoding == "u64_seq") {
        akey_encoding = DaosAkeyEncoding::kU64Seq;
      } else if (FLAGS_daos_akey_encoding == "u64_splitmix64") {
        akey_encoding = DaosAkeyEncoding::kU64SplitMix64;
      } else {
        LOG(ERROR) << "Unknown --daos_akey_encoding="
                   << FLAGS_daos_akey_encoding;
        return false;
      }
      if (daos_is_dkey_uint64_type(otype) &&
          dkey_mode != DaosDkeyMode::kBucket) {
        LOG(ERROR) << "--daos_otype=" << FLAGS_daos_otype
                   << " requires bucket dkey mode";
        return false;
      }
      if (daos_is_akey_uint64_type(otype) &&
          (dkey_mode != DaosDkeyMode::kBucket ||
           akey_encoding == DaosAkeyEncoding::kString)) {
        LOG(ERROR) << "--daos_otype=" << FLAGS_daos_otype
                   << " requires bucket dkey mode and u64 akey encoding";
        return false;
      }
    }
    dkey_slice = static_cast<size_t>(FLAGS_daos_dkey_slice_bytes);
    chunk_size = FLAGS_daos_array_chunk_size;
    truncate = FLAGS_daos_put_truncate;
    poll_busy = FLAGS_daos_poll_busy;
    profile = FLAGS_daos_profile;
  }

  int rc = DaosRuntime::Instance().AcquirePool(
      options.sys, options.EffectivePool(), &pool_conn);
  if (rc != 0) {
    LOG(ERROR) << "daos_pool_connect pool=" << options.EffectivePool()
               << " failed: " << d_errdesc(rc);
    return false;
  }

  const bool dual_cont = use_fs_layout &&
                         HasConcreteDaosEcOclass(options.ec_oclass) &&
                         options.full_stripe_bytes > 0;
  std::string anchor_target = options.EffectiveContainer();
  if (use_fs_layout && options.container_uuid.empty()) {
    anchor_target = dual_cont ? DaosEcContainerLabel(options.container)
                              : DaosRpContainerLabel(options.container);
  }
  rc = DaosRuntime::Instance().AcquireContainer(pool_conn, anchor_target,
                                                &cont_conn);
  if (rc != 0) {
    LOG(ERROR) << "daos_cont_open container=" << anchor_target
               << " failed: " << d_errdesc(rc);
    return false;
  }

  if (use_fs_layout) {
    auto verify = [&](DaosRuntime::ContConn& conn, const char* role,
                      const std::string& expected_peer, std::string* peer) {
      auto coh_guard = conn.SnapshotHandle();
      if (!coh_guard || daos_handle_is_inval(coh_guard->coh)) return false;
      Status st = CheckContClean(coh_guard->coh, conn.cont_uuid);
      if (st.ok())
        st = ReadLayout(coh_guard->coh, options, role, expected_peer, peer);
      if (!st.ok())
        LOG(ERROR) << "Refusing mount of " << conn.cont_uuid << ": "
                   << st.ToString();
      return st.ok();
    };
    std::string peer;
    if (options.verify_container_layout) {
      if (!verify(*cont_conn, dual_cont ? kDaosContRoleEc : kDaosContRoleRp, "",
                  &peer)) {
        return false;
      }
      if (dual_cont == peer.empty()) {
        LOG(ERROR) << "Unexpected DAOS peer UUID for " << anchor_target << ": "
                   << peer;
        return false;
      }
    } else if (dual_cont) {
      peer = options.rp_container_uuid;
      if (peer.empty()) {
        auto coh_guard = cont_conn->SnapshotHandle();
        if (!coh_guard || daos_handle_is_inval(coh_guard->coh)) return false;
        std::string json;
        const auto key = DaosFsLayoutAttrName(options.fs_id);
        if (ReadContUserAttr(coh_guard->coh, key.c_str(), &json) == 0) {
          auto layout = nlohmann::json::parse(json, nullptr, false);
          auto it = layout.find("peer_uuid");
          if (it != layout.end() && it->is_string()) it->get_to(peer);
        }
        if (peer.empty() && !options.container.empty()) {
          peer = DaosRpContainerLabel(options.container);
        }
      }
    }
    if (dual_cont) {
      if (peer.empty()) {
        LOG(ERROR) << "Missing DAOS RP peer for " << anchor_target;
        return false;
      }
      rc = DaosRuntime::Instance().AcquireContainer(pool_conn, peer,
                                                    &rp_cont_conn);
      if (rc != 0 || rp_cont_conn == cont_conn) {
        LOG(ERROR) << "Invalid DAOS RP peer " << peer << " for "
                   << anchor_target << " (rc=" << rc << ")";
        return false;
      }
      if (options.verify_container_layout) {
        if (!verify(*rp_cont_conn, kDaosContRoleRp, cont_conn->cont_uuid,
                    nullptr))
          return false;
      }
      options.rp_container_uuid = rp_cont_conn->cont_uuid;
      ec_oclass_id = ParseDaosOclassId(options.ec_oclass);
      if (ec_oclass_id == OC_UNKNOWN) {
        LOG(ERROR) << "Unknown DAOS ec_oclass: " << options.ec_oclass;
        return false;
      }
      has_ec_table = true;
    }
    rp_oclass_id = ParseDaosOclassId(options.rp_oclass);
    if (rp_oclass_id == OC_UNKNOWN) {
      LOG(ERROR) << "Unknown DAOS rp_oclass: " << options.rp_oclass;
      return false;
    }
  } else {
    if (!options.oclass.empty()) {
      oclass = ParseDaosOclassId(options.oclass);
      if (oclass == OC_UNKNOWN) {
        LOG(ERROR) << "Unknown DAOS object class: " << options.oclass;
        return false;
      }
    }
    if (mode == DaosMode::kShardedObj && dkey_mode == DaosDkeyMode::kBucket) {
      bucket_dkey_ids.resize(FLAGS_daos_dkey_buckets);
      for (uint32_t b = 0; b < FLAGS_daos_dkey_buckets; ++b) {
        bucket_dkey_ids[b] = static_cast<uint64_t>(b) + 1;
      }
    }
  }

  if (!OpenLocalShardTables()) {
    Shutdown();
    return false;
  }

  const auto allowed_cpus = GetAllowedCpus();
  const size_t avail_cpus = allowed_cpus.empty()
                                ? std::thread::hardware_concurrency()
                                : allowed_cpus.size();
  const int base_eqs =
      ResolveDaosEventQueueCount(FLAGS_daos_event_queues, avail_cpus);
  const int nqueues =
      (use_fs_layout && options.low_power_poll) ? std::min(base_eqs, 2)
                                                : base_eqs;
  const bool pin_pollers =
      FLAGS_daos_pin_pollers && !(use_fs_layout && options.low_power_poll);
  idle_spin_ns =
      poll_busy ? static_cast<uint64_t>(FLAGS_daos_idle_spin_us) * 1000ULL : 0;

  const auto pin_cpus =
      pin_pollers ? GetPhysicalAllowedCpus() : std::vector<int>{};
  queues.reserve(nqueues);
  for (int i = 0; i < nqueues; ++i) {
    auto queue = std::make_unique<Queue>();
    queue->index = i;
    for (int k = 0; k < 256; ++k) {
      queue->free_pool.Push(new Op());
    }
    if (!pin_cpus.empty()) {
      queue->pin_cpu = pin_cpus[pin_cpus.size() - 1 - i % pin_cpus.size()];
    }
    std::promise<int> eq_ready;
    auto eq_future = eq_ready.get_future();
    queue->thread =
        std::thread(&Impl::ReactorLoop, this, queue.get(), std::move(eq_ready));
    const int eq_rc = eq_future.get();
    queues.push_back(std::move(queue));
    if (eq_rc != 0) {
      LOG(ERROR) << "daos_eq_create failed: " << d_errdesc(eq_rc);
      Shutdown();
      return false;
    }
  }

  if (use_fs_layout) {
    LOG(INFO) << "DaosAccesser fs_layout initialized: fs_id=" << options.fs_id
              << " pool=" << options.EffectivePool()
              << " container=" << anchor_target << " rp_container="
              << (rp_cont_conn ? rp_cont_conn->cont_uuid : cont_conn->cont_uuid)
              << " idle_spin_us=" << idle_spin_ns / 1000
              << " exclusive=" << options.exclusive_container
              << " otype=" << options.otype << " shards=" << options.obj_shards
              << " dkey_buckets=" << options.dkey_buckets
              << " rp_oclass=" << options.rp_oclass
              << " ec_oclass=" << (has_ec_table ? options.ec_oclass : "NONE")
              << " full_stripe_bytes=" << full_stripe_bytes
              << " eqs=" << nqueues << " poll_busy=" << poll_busy;
  } else {
    LOG(INFO) << "DaosAccesser bench mode=" << FLAGS_daos_mode
              << " pool=" << options.EffectivePool()
              << " container=" << options.EffectiveContainer()
              << " eqs=" << nqueues << " idle_spin_us=" << idle_spin_ns / 1000
              << " obj_shards=" << shard_snapshot_->rp_ohs.size()
              << " poll_busy=" << poll_busy;
  }
  return true;
}

void DaosAccesser::Impl::Shutdown() {
  std::lock_guard shutdown_lock(shutdown_mu);
  if (closed.load(std::memory_order_relaxed)) return;
  closed.store(true, std::memory_order_seq_cst);
  for (const auto& queue : queues) {
    while (queue->active_submits.load(std::memory_order_seq_cst) != 0) {
      CpuRelax();
    }
  }
  for (auto& queue : queues) {
    {
      std::lock_guard<std::mutex> lock(queue->sleep_mu);
      queue->stop.store(true, std::memory_order_seq_cst);
    }
    queue->sleep_cv.notify_one();
  }
  for (auto& queue : queues) {
    if (queue->thread.joinable()) {
      queue->thread.join();
    }
  }
  {
    std::thread bg;
    {
      std::lock_guard<std::mutex> lock(reconnect_bg_mu);
      bg = std::move(reconnect_bg_thread);
    }
    if (bg.joinable()) {
      bg.join();
    }
  }
  {
    std::thread reclaim;
    {
      std::lock_guard lock(reclaim_mu);
      reclaim_stop = true;
      reclaim = std::move(reclaim_thread);
    }
    reclaim_cv.notify_all();
    if (reclaim.joinable()) reclaim.join();
  }
  if (profile && !queues.empty()) {
    uint64_t ops = 0, w_in = 0, enq = 0, qw = 0, lch = 0, rtt = 0, bw = 0,
             fini = 0, cb = 0, polls = 0, hits = 0;
    for (const auto& q : queues) {
      ops += q->prof_ops;
      w_in += q->prof_wrapper_in_ns;
      enq += q->prof_daos_enq_ns;
      qw += q->prof_q_wait_ns;
      lch += q->prof_launch_ns;
      rtt += q->prof_rtt_ns;
      bw += q->prof_batch_wait_ns;
      fini += q->prof_fini_ns;
      cb += q->prof_cb_ns;
      polls += q->prof_polls;
      hits += q->prof_poll_hits;
    }
    if (ops > 0) {
      double d = static_cast<double>(ops) * 1000.0;
      double tot = (w_in + enq + qw + lch + rtt + bw + fini + cb) / d;
      std::cout << std::fixed << std::setprecision(2)
                << "\n=== DAOS Layer Latency Breakdown (ops=" << ops
                << ") ===\n"
                << "  L1 BlockAccesserImpl submit : " << (w_in / d) << " us ("
                << (100.0 * w_in / (tot * d)) << "%)\n"
                << "  L2 DaosAccesser pool+enqueue: " << (enq / d) << " us ("
                << (100.0 * enq / (tot * d)) << "%)\n"
                << "  L3 Reactor queue wait       : " << (qw / d) << " us ("
                << (100.0 * qw / (tot * d)) << "%)\n"
                << "  L4 Reactor Launch (libdaos) : " << (lch / d) << " us ("
                << (100.0 * lch / (tot * d)) << "%)\n"
                << "  L5 DAOS Network+Server RTT  : " << (rtt / d) << " us ("
                << (100.0 * rtt / (tot * d)) << "%)\n"
                << "  L6a Poll batch serial wait  : " << (bw / d) << " us ("
                << (100.0 * bw / (tot * d)) << "%)\n"
                << "  L6b daos_event_fini         : " << (fini / d) << " us ("
                << (100.0 * fini / (tot * d)) << "%)\n"
                << "  L6c Upper CB (Impl+Bench)   : " << (cb / d) << " us ("
                << (100.0 * cb / (tot * d)) << "%)\n"
                << "  Total sum                   : " << tot << " us\n"
                << "  Polls total=" << polls << " non-empty=" << hits
                << " avg_batch="
                << (hits > 0 ? static_cast<double>(ops) / hits : 0.0) << "\n";
    }
  }
  for (auto& queue : queues) {
    if (!daos_handle_is_inval(queue->eq)) {
      int rc = daos_eq_destroy(queue->eq, 0);
      if (rc == -DER_BUSY) {
        rc = daos_eq_destroy(queue->eq, DAOS_EQ_DESTROY_FORCE);
      }
      if (rc != 0) {
        LOG(WARNING) << "daos_eq_destroy failed: " << d_errdesc(rc);
      }
      queue->eq = DAOS_HDL_INVAL;
    }
  }
  // A submitter racing Stop may still be selecting a queue. Keep the
  // admission counters stable until destruction, but free the pooled ops.
  for (auto& queue : queues) {
    while (Op* op = queue->free_pool.Pop()) delete op;
  }

  {
    std::unique_lock lock(shard_mu);
    auto current = std::move(shard_snapshot_);
    auto retired = std::move(retired_snapshots_);
    lock.unlock();
  }
  bucket_dkey_ids.clear();

  if (rp_cont_conn) {
    DaosRuntime::Instance().ReleaseContainer(std::move(rp_cont_conn));
  }
  if (cont_conn) {
    DaosRuntime::Instance().ReleaseContainer(std::move(cont_conn));
  }
  if (pool_conn) {
    DaosRuntime::Instance().ReleasePool(std::move(pool_conn));
  }
}

int DaosAccesser::Impl::OidForKey(std::string_view key,
                                  daos_obj_id_t* oid) const {
  uint64_t lo = 0;
  uint32_t hi32 = 0;
  DeterministicOid96(key, &lo, &hi32);
  oid->lo = lo;
  oid->hi = hi32;
  auto coh_guard = cont_conn->SnapshotHandle();
  if (!coh_guard || daos_handle_is_inval(coh_guard->coh)) return -DER_NO_HDL;
  return daos_array_generate_oid(coh_guard->coh, oid, /*add_attr=*/false,
                                 oclass, 0, 0);
}

int DaosAccesser::Impl::OpenArray(
    const daos_obj_id_t& oid, unsigned int open_mode, daos_handle_t* oh,
    std::shared_ptr<const DaosRuntime::ContHandleGuard>* cont_guard_out) const {
  auto coh_guard = cont_conn->SnapshotHandle();
  if (!coh_guard || daos_handle_is_inval(coh_guard->coh)) return -DER_NO_HDL;
  int rc =
      daos_array_open_with_attr(coh_guard->coh, oid, DAOS_TX_NONE, open_mode,
                                kCellSize, chunk_size, oh, nullptr);
  if (rc == 0) *cont_guard_out = std::move(coh_guard);
  return rc;
}

void DaosAccesser::Impl::CloseArray(daos_handle_t* oh) const {
  if (oh == nullptr || daos_handle_is_inval(*oh)) {
    return;
  }
  int rc = daos_array_close(*oh, nullptr);
  if (rc != 0) {
    LOG(WARNING) << "daos_array_close failed: " << d_errdesc(rc);
  }
  *oh = DAOS_HDL_INVAL;
}

Status DaosAccesser::Impl::Put(const std::string& key,
                               const PutPayload& payload) {
  InlineSgl sgl_buf;
  sgl_buf.SetPayload(payload);

  if (mode == DaosMode::kShardedObj) {
    const size_t size = payload.Size();
    const size_t slice_limit = EffectiveSliceBytes(dkey_slice);
    int rc = 0;
    for (size_t pos = 0; pos < size;) {
      const size_t piece = (dkey_slice == 0) ? 0 : (pos / dkey_slice);
      const size_t n = std::min(slice_limit, size - pos);
      std::string storage;
      const auto piece_key = PieceKeyView(key, piece, &storage);
      daos_handle_t oh = DAOS_HDL_INVAL;
      daos_key_t dkey{}, akey{};
      uint64_t dkey_u64 = 0, akey_u64 = 0;
      char dkey_inline[48];
      const auto snap = ShardSnapshot();
      BindShardedKeys(*snap, piece_key, size, &oh, &dkey, &akey, &dkey_u64,
                      &akey_u64, nullptr, dkey_inline, sizeof(dkey_inline));
      daos_recx_t recx{0, n};
      daos_iod_t iod{};
      iod.iod_name = akey;
      iod.iod_nr = 1;
      if (iod_type == DaosIodType::kArray) {
        iod.iod_type = DAOS_IOD_ARRAY;
        iod.iod_size = 1;
        iod.iod_recxs = &recx;
      } else {
        iod.iod_type = DAOS_IOD_SINGLE;
        iod.iod_size = n;
        iod.iod_recxs = nullptr;
      }
      InlineSgl piece_sgl;
      piece_sgl.SetPayloadRange(payload, pos, n);
      rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &piece_sgl.sgl,
                           nullptr);
      if (rc != 0) {
        MaybeReconnectOnStale(rc, snap->gen);
        LOG(ERROR) << "DAOS sharded_obj put failed, key=" << piece_key << " "
                   << d_errdesc(rc);
        break;
      }
      pos += n;
    }
    return StatusFromDaos(rc, false);
  }

  daos_obj_id_t oid{};
  int rc = OidForKey(key, &oid);
  if (rc != 0) return StatusFromDaos(rc, false);
  daos_handle_t oh = DAOS_HDL_INVAL;
  std::shared_ptr<const DaosRuntime::ContHandleGuard> cont_guard;
  rc = OpenArray(oid, DAOS_OO_RW, &oh, &cont_guard);
  if (rc != 0) return StatusFromDaos(rc, false);
  daos_range_t range{0, payload.Size()};
  daos_array_iod_t iod{};
  iod.arr_nr = 1;
  iod.arr_rgs = &range;
  rc = daos_array_write(oh, DAOS_TX_NONE, &iod, &sgl_buf.sgl, nullptr);
  if (rc == 0 && truncate) {
    rc = daos_array_set_size(oh, DAOS_TX_NONE, payload.Size(), nullptr);
  }
  CloseArray(&oh);
  if (rc != 0) {
    MaybeReconnectOnStale(rc);
    LOG(ERROR) << "DAOS array put failed, key=" << key << " " << d_errdesc(rc);
  }
  return StatusFromDaos(rc, false);
}

Status DaosAccesser::Impl::Get(const std::string& key, std::string* data) {
  if (mode == DaosMode::kShardedObj) {
    const size_t slice_limit = EffectiveSliceBytes(dkey_slice);
    const size_t max_pieces = (dkey_slice == 0) ? 1 : 64;
    std::string buffer;
    for (size_t piece = 0; piece < max_pieces; ++piece) {
      std::string storage;
      const auto piece_key = PieceKeyView(key, piece, &storage);
      daos_handle_t oh = DAOS_HDL_INVAL;
      daos_key_t dkey{}, akey{};
      uint64_t dkey_u64 = 0, akey_u64 = 0;
      char dkey_inline[48];
      const auto snap = ShardSnapshot();
      uint64_t size = 0;
      int rc = 0;
      BindShardedKeys(*snap, piece_key, 0, &oh, &dkey, &akey, &dkey_u64,
                      &akey_u64, nullptr, dkey_inline, sizeof(dkey_inline));
      if (iod_type == DaosIodType::kArray) {
        daos_recx_t max_recx{};
        rc = daos_obj_query_key(oh, DAOS_TX_NONE, DAOS_GET_MAX | DAOS_GET_RECX,
                                &dkey, &akey, &max_recx, nullptr);
        if (rc == 0) {
          if (!RangeFits(max_recx.rx_idx, max_recx.rx_nr,
                         std::numeric_limits<uint64_t>::max())) {
            return Status::IoError("DAOS object is too large");
          }
          size = max_recx.rx_idx + max_recx.rx_nr;
        }
      } else {
        daos_iod_t qiod{};
        qiod.iod_name = akey;
        qiod.iod_type = DAOS_IOD_SINGLE;
        qiod.iod_size = DAOS_REC_ANY;
        qiod.iod_nr = 1;
        qiod.iod_recxs = nullptr;
        rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &qiod, nullptr,
                            nullptr, nullptr);
        if (rc == 0) {
          size = qiod.iod_size;
        }
      }
      if (rc == -DER_NONEXIST) {
        if (piece == 0) return Status::NotFound("DAOS object not found");
        break;
      }
      if (rc != 0) {
        MaybeReconnectOnStale(rc, snap->gen);
        return StatusFromDaos(rc, false);
      }
      if (size == 0) {
        if (piece == 0) return Status::NotFound("DAOS object is empty");
        break;
      }
      if (size > std::numeric_limits<size_t>::max() - buffer.size()) {
        return Status::IoError("DAOS object is too large");
      }
      const size_t begin = buffer.size();
      buffer.resize(begin + static_cast<size_t>(size));
      InlineSgl sgl_buf;
      sgl_buf.SetSingleBuffer(buffer.data() + begin, static_cast<size_t>(size));
      daos_recx_t recx{0, size};
      daos_iod_t iod{};
      iod.iod_name = akey;
      iod.iod_nr = 1;
      if (iod_type == DaosIodType::kArray) {
        iod.iod_type = DAOS_IOD_ARRAY;
        iod.iod_size = 1;
        iod.iod_recxs = &recx;
      } else {
        iod.iod_type = DAOS_IOD_SINGLE;
        iod.iod_size = size;
        iod.iod_recxs = nullptr;
      }
      rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl_buf.sgl,
                          nullptr, nullptr);
      if (rc == 0 && iod.iod_type == DAOS_IOD_ARRAY) {
        rc = CheckArrayFetch(iod.iod_size, sgl_buf.sgl, size);
      }
      if (rc != 0) {
        MaybeReconnectOnStale(rc, snap->gen);
        return StatusFromDaos(rc, false);
      }
      if (iod.iod_type != DAOS_IOD_ARRAY && iod.iod_size == 0) {
        return Status::NotFound("DAOS object not found");
      }
      if (size < slice_limit) break;
    }
    if (buffer.empty()) return Status::NotFound("DAOS object is empty");
    *data = std::move(buffer);
    return Status::OK();
  }

  daos_obj_id_t oid{};
  int rc = OidForKey(key, &oid);
  if (rc != 0) return StatusFromDaos(rc, false);
  daos_handle_t oh = DAOS_HDL_INVAL;
  std::shared_ptr<const DaosRuntime::ContHandleGuard> cont_guard;
  rc = OpenArray(oid, DAOS_OO_RO, &oh, &cont_guard);
  if (rc != 0) return StatusFromDaos(rc, false);
  daos_size_t size = 0;
  rc = daos_array_get_size(oh, DAOS_TX_NONE, &size, nullptr);
  if (rc != 0) {
    CloseArray(&oh);
    MaybeReconnectOnStale(rc);
    return StatusFromDaos(rc, false);
  }
  if (size == 0) {
    CloseArray(&oh);
    return Status::NotFound("DAOS array is empty");
  }
  if (size > static_cast<daos_size_t>(std::numeric_limits<size_t>::max())) {
    CloseArray(&oh);
    return Status::IoError("DAOS array is too large");
  }
  std::string buffer(static_cast<size_t>(size), '\0');
  InlineSgl sgl_buf;
  sgl_buf.SetSingleBuffer(buffer.data(), buffer.size());
  daos_range_t range{0, size};
  daos_array_iod_t iod{};
  iod.arr_nr = 1;
  iod.arr_rgs = &range;
  rc = daos_array_read(oh, DAOS_TX_NONE, &iod, &sgl_buf.sgl, nullptr);
  CloseArray(&oh);
  if (rc != 0) {
    MaybeReconnectOnStale(rc);
    return StatusFromDaos(rc, false);
  }
  if (iod.arr_nr_read > 0) {
    buffer.resize(static_cast<size_t>(iod.arr_nr_read));
  } else if (sgl_buf.sgl.sg_nr_out == 0) {
    buffer.clear();
  } else if (iod.arr_nr_short_read > 0 && iod.arr_nr_short_read <= size) {
    buffer.resize(static_cast<size_t>(size - iod.arr_nr_short_read));
  }
  *data = std::move(buffer);
  return Status::OK();
}

Status DaosAccesser::Impl::Range(const std::string& key, off_t offset,
                                 size_t length, char* buffer) {
  if (offset < 0 || buffer == nullptr ||
      !RangeFits(offset, length, std::numeric_limits<size_t>::max())) {
    return Status::InvalidParam("DAOS range offset or buffer");
  }
  InlineSgl sgl_buf;
  sgl_buf.SetSingleBuffer(buffer, length);

  if (mode == DaosMode::kShardedObj) {
    const size_t slice_limit = EffectiveSliceBytes(dkey_slice);
    size_t pos = static_cast<size_t>(offset);
    const size_t end = pos + length;
    char* dst = buffer;
    while (pos < end) {
      const size_t piece = (dkey_slice == 0) ? 0 : (pos / dkey_slice);
      const size_t base = (dkey_slice == 0) ? 0 : (piece * dkey_slice);
      const size_t local_off = pos - base;
      const size_t n = std::min(slice_limit - local_off, end - pos);
      std::string storage;
      const auto piece_key = PieceKeyView(key, piece, &storage);
      daos_handle_t oh = DAOS_HDL_INVAL;
      daos_key_t dkey{}, akey{};
      uint64_t dkey_u64 = 0, akey_u64 = 0;
      char dkey_inline[48];
      const auto snap = ShardSnapshot();
      BindShardedKeys(*snap, piece_key, 0, &oh, &dkey, &akey, &dkey_u64,
                      &akey_u64, nullptr, dkey_inline, sizeof(dkey_inline));
      if (iod_type == DaosIodType::kArray) {
        daos_recx_t recx{local_off, n};
        daos_iod_t iod{};
        iod.iod_name = akey;
        iod.iod_type = DAOS_IOD_ARRAY;
        iod.iod_size = 1;
        iod.iod_nr = 1;
        iod.iod_recxs = &recx;
        InlineSgl piece_sgl;
        piece_sgl.SetSingleBuffer(dst, n);
        int rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod,
                                &piece_sgl.sgl, nullptr, nullptr);
        if (rc != 0) {
          MaybeReconnectOnStale(rc, snap->gen);
          LOG(ERROR) << "DAOS sharded_obj range failed, key=" << piece_key
                     << " " << d_errdesc(rc);
          return StatusFromDaos(rc, false);
        }
        rc = CheckArrayFetch(iod.iod_size, piece_sgl.sgl, n);
        if (rc != 0) return StatusFromDaos(rc, false);
      } else {
        bool fetched_direct = false;
        if (local_off == 0) {
          daos_iod_t iod{};
          iod.iod_name = akey;
          iod.iod_type = DAOS_IOD_SINGLE;
          iod.iod_size = n;
          iod.iod_nr = 1;
          iod.iod_recxs = nullptr;
          InlineSgl piece_sgl;
          piece_sgl.SetSingleBuffer(dst, n);
          int rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod,
                                  &piece_sgl.sgl, nullptr, nullptr);
          if (rc == 0) {
            if (iod.iod_size == 0 && n > 0) {
              return Status::NotFound("DAOS object not found");
            }
            if (iod.iod_size < n) {
              return Status::IoError("DAOS single-value short read");
            }
            fetched_direct = true;
          } else if (rc != -DER_REC2BIG) {
            MaybeReconnectOnStale(rc, snap->gen);
            LOG(ERROR) << "DAOS sharded_obj single range failed, key="
                       << piece_key << " " << d_errdesc(rc);
            return StatusFromDaos(rc, false);
          }
        }
        if (!fetched_direct) {
          daos_iod_t qiod{};
          qiod.iod_name = akey;
          qiod.iod_type = DAOS_IOD_SINGLE;
          qiod.iod_size = DAOS_REC_ANY;
          qiod.iod_nr = 1;
          qiod.iod_recxs = nullptr;
          int rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &qiod, nullptr,
                                  nullptr, nullptr);
          if (rc == -DER_NONEXIST || (rc == 0 && qiod.iod_size == 0)) {
            return Status::NotFound("DAOS object not found");
          }
          if (rc != 0) {
            MaybeReconnectOnStale(rc, snap->gen);
            return StatusFromDaos(rc, false);
          }
          if (!RangeFits(local_off, n, qiod.iod_size)) {
            return Status::IoError("DAOS single-value range out of bounds");
          }
          std::string tmp(static_cast<size_t>(qiod.iod_size), '\0');
          InlineSgl tmp_sgl;
          tmp_sgl.SetSingleBuffer(tmp.data(), tmp.size());
          daos_iod_t riod{};
          riod.iod_name = akey;
          riod.iod_type = DAOS_IOD_SINGLE;
          riod.iod_size = qiod.iod_size;
          riod.iod_nr = 1;
          riod.iod_recxs = nullptr;
          rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &riod,
                              &tmp_sgl.sgl, nullptr, nullptr);
          if (rc != 0) {
            MaybeReconnectOnStale(rc, snap->gen);
            return StatusFromDaos(rc, false);
          }
          if (!RangeFits(local_off, n, riod.iod_size)) {
            return Status::IoError("DAOS single-value short read");
          }
          std::memcpy(dst, tmp.data() + local_off, n);
        }
      }
      dst += n;
      pos += n;
    }
    return Status::OK();
  }

  daos_obj_id_t oid{};
  int rc = OidForKey(key, &oid);
  if (rc != 0) return StatusFromDaos(rc, false);
  daos_handle_t oh = DAOS_HDL_INVAL;
  std::shared_ptr<const DaosRuntime::ContHandleGuard> cont_guard;
  rc = OpenArray(oid, DAOS_OO_RO, &oh, &cont_guard);
  if (rc != 0) return StatusFromDaos(rc, false);
  daos_range_t range{static_cast<daos_off_t>(offset), length};
  daos_array_iod_t iod{};
  iod.arr_nr = 1;
  iod.arr_rgs = &range;
  rc = daos_array_read(oh, DAOS_TX_NONE, &iod, &sgl_buf.sgl, nullptr);
  if (rc == 0 && sgl_buf.sgl.sg_nr_out == 0 && iod.arr_nr_read == 0 &&
      length > 0) {
    daos_size_t size = 0;
    rc = daos_array_get_size(oh, DAOS_TX_NONE, &size, nullptr);
    CloseArray(&oh);
    if (rc != 0) return StatusFromDaos(rc, false);
    if (size == 0) return Status::NotFound("DAOS array is empty");
    return Status::OK();
  }
  CloseArray(&oh);
  if (rc != 0) {
    MaybeReconnectOnStale(rc);
    LOG(ERROR) << "DAOS array range failed, key=" << key << " "
               << d_errdesc(rc);
  }
  return StatusFromDaos(rc, false);
}

Status DaosAccesser::Impl::Delete(const std::string& key) {
  if (mode == DaosMode::kShardedObj) {
    const size_t max_pieces = (dkey_slice == 0) ? 1 : 64;
    int rc = 0;
    for (size_t piece = 0; piece < max_pieces; ++piece) {
      std::string storage;
      const auto piece_key = PieceKeyView(key, piece, &storage);
      daos_handle_t oh = DAOS_HDL_INVAL;
      daos_key_t dkey{}, akey{};
      uint64_t dkey_u64 = 0, akey_u64 = 0;
      bool punch_dkey = false;
      char dkey_inline[48];
      const auto snap = ShardSnapshot();
      BindShardedKeys(*snap, piece_key, 0, &oh, &dkey, &akey, &dkey_u64,
                      &akey_u64, &punch_dkey, dkey_inline,
                      sizeof(dkey_inline));
      if (punch_dkey) {
        rc = daos_obj_punch_dkeys(oh, DAOS_TX_NONE, 0, 1, &dkey, nullptr);
      } else {
        rc =
            daos_obj_punch_akeys(oh, DAOS_TX_NONE, 0, &dkey, 1, &akey, nullptr);
      }
      if (rc == -DER_NONEXIST) {
        if (piece > 0) rc = 0;
        break;
      }
      if (rc != 0) {
        MaybeReconnectOnStale(rc, snap->gen);
        LOG(ERROR) << "DAOS sharded_obj delete failed, key=" << piece_key << " "
                   << d_errdesc(rc);
        break;
      }
    }
    return StatusFromDaos(rc, true);
  }

  daos_obj_id_t oid{};
  int rc = OidForKey(key, &oid);
  if (rc != 0) return StatusFromDaos(rc, false);
  daos_handle_t oh = DAOS_HDL_INVAL;
  std::shared_ptr<const DaosRuntime::ContHandleGuard> cont_guard;
  rc = OpenArray(oid, DAOS_OO_RW, &oh, &cont_guard);
  if (rc != 0) return StatusFromDaos(rc, false);
  rc = daos_array_destroy(oh, DAOS_TX_NONE, nullptr);
  CloseArray(&oh);
  if (rc != 0 && rc != -DER_NONEXIST) {
    MaybeReconnectOnStale(rc);
    LOG(ERROR) << "DAOS array delete failed, key=" << key << " "
               << d_errdesc(rc);
  }
  return StatusFromDaos(rc, true);
}

bool DaosAccesser::Impl::BlockExist(const std::string& key) {
  if (mode == DaosMode::kShardedObj) {
    const auto snap = ShardSnapshot();
    daos_handle_t oh = DAOS_HDL_INVAL;
    daos_key_t dkey{}, akey{};
    uint64_t dkey_u64 = 0, akey_u64 = 0;
    char dkey_inline[48];
    BindShardedKeys(*snap, key, 0, &oh, &dkey, &akey, &dkey_u64, &akey_u64,
                    nullptr, dkey_inline, sizeof(dkey_inline));
    if (iod_type == DaosIodType::kArray) {
      daos_recx_t recx{};
      int rc =
          daos_obj_query_key(oh, DAOS_TX_NONE, DAOS_GET_MAX | DAOS_GET_RECX,
                             &dkey, &akey, &recx, nullptr);
      return rc == 0 && recx.rx_nr > 0;
    }
    daos_iod_t qiod{};
    qiod.iod_name = akey;
    qiod.iod_type = DAOS_IOD_SINGLE;
    qiod.iod_size = DAOS_REC_ANY;
    qiod.iod_nr = 1;
    qiod.iod_recxs = nullptr;
    int rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &qiod, nullptr,
                            nullptr, nullptr);
    return rc == 0 && qiod.iod_size > 0;
  }

  daos_obj_id_t oid{};
  if (OidForKey(key, &oid) != 0) return false;
  daos_handle_t oh = DAOS_HDL_INVAL;
  std::shared_ptr<const DaosRuntime::ContHandleGuard> cont_guard;
  if (OpenArray(oid, DAOS_OO_RO, &oh, &cont_guard) != 0) return false;
  daos_size_t size = 0;
  int rc = daos_array_get_size(oh, DAOS_TX_NONE, &size, nullptr);
  CloseArray(&oh);
  return rc == 0 && size > 0;
}

DaosAccesser::Impl::Queue* DaosAccesser::Impl::PickQueue() {
  const size_t nq = queues.size();
  const size_t home_idx = tls_tid % nq;
  auto* home = queues[home_idx].get();
  if (nq == 1) return home;

  // Count each async submitter once across up to four interleaved mounts.
  struct ThreadCache {
    uint64_t ids[4]{};
    unsigned next{0};
  };
  thread_local ThreadCache cache;
  if (std::find(std::begin(cache.ids), std::end(cache.ids), impl_id) ==
      std::end(cache.ids)) {
    cache.ids[cache.next++ % 4] = impl_id;
    async_active_threads.fetch_add(1, std::memory_order_relaxed);
  }
  if (home->pending_approx.load(std::memory_order_relaxed) < 4 ||
      async_active_threads.load(std::memory_order_relaxed) >= nq) {
    return home;
  }
  auto* other = queues[(home_idx + 1) % nq].get();
  return other->pending_approx.load(std::memory_order_relaxed) == 0 ? other
                                                                    : home;
}

DaosAccesser::Impl::Op* DaosAccesser::Impl::AcquireOp(Queue* queue) {
  Op* op = queue->free_pool.Pop();
  if (op == nullptr) {
    op = new Op();
  }
  op->queue_index = queue->index;
  return op;
}

void DaosAccesser::Impl::ReleaseOp(Queue* queue, Op* op) {
  op->ResetForReuse();
  if (!queue->free_pool.Push(op)) {
    delete op;
  }
}

void DaosAccesser::Impl::CompleteCallback(Op* op, int rc) {
  if (op->fanout) {
    auto fan = std::move(op->fanout);
    fan->Note(rc);
    if (fan->remaining.fetch_sub(1, std::memory_order_acq_rel) != 1) {
      return;
    }
    const int err = fan->error.load(std::memory_order_acquire);
    if (fan->kind == OpKind::kPut) {
      auto ctx = std::move(fan->put);
      ctx->status = err == 0 ? Status::OK() : StatusFromDaos(err, false);
      ctx->cb(ctx);
    } else if (fan->kind == OpKind::kGet) {
      auto ctx = std::move(fan->get);
      if (err < 0) {
        ctx->status = StatusFromDaos(err, false);
      } else {
        ctx->status = Status::OK();
        ctx->actual_len = ctx->len;
      }
      ctx->cb(ctx);
    }
    return;
  }
  switch (op->kind) {
    case OpKind::kPut: {
      auto ctx = std::move(op->put);
      ctx->status = StatusFromDaos(rc, false);
      ctx->cb(ctx);
      break;
    }
    case OpKind::kGet: {
      auto ctx = std::move(op->get);
      if (rc < 0) {
        ctx->status = StatusFromDaos(rc, false);
      } else {
        ctx->status = Status::OK();
        ctx->actual_len = static_cast<size_t>(rc);
      }
      ctx->cb(ctx);
      break;
    }
    case OpKind::kDelete: {
      auto ctx = std::move(op->del);
      ctx->status = StatusFromDaos(rc, true);
      ctx->cb(ctx);
      break;
    }
    case OpKind::kBatchDeleteShard: {
      auto batch = std::move(op->batch);
      batch->Done(rc);
      break;
    }
  }
}

bool DaosAccesser::Impl::TryScheduleRetryOnReactor(Queue* queue, Op* op, int rc,
                                                   bool count_inflight) {
  if (rc >= 0 || op->max_retries == 0 || op->retry_attempt >= op->max_retries ||
      op->fanout || closed.load(std::memory_order_relaxed) ||
      queue->stop.load(std::memory_order_relaxed)) {
    return false;
  }
  if (op->kind != OpKind::kPut && op->kind != OpKind::kGet &&
      op->kind != OpKind::kDelete) {
    return false;
  }
  const Status st = StatusFromDaos(rc, op->kind == OpKind::kDelete);
  if (!IsRetriableStorageStatus(st)) {
    return false;
  }

  if (op->array_cont_guard) {
    CloseArray(&op->oh);
    op->array_cont_guard.reset();
  }
  if (op->ev_live) {
    daos_event_fini(&op->ev);
    op->ev_live = false;
  }
  if (count_inflight) {
    --queue->inflight;
  }

  ++op->retry_attempt;
  switch (op->kind) {
    case OpKind::kPut:
      op->phase = Phase::kWrite;
      op->sgl_buf.sgl.sg_nr_out = 0;
      if (mode == DaosMode::kArray) {
        op->BindArrayIo(0, op->put->payload.Size());
      }
      op->put->retry = op->retry_attempt;
      op->put->backend_retried = true;
      break;
    case OpKind::kGet:
      op->phase = Phase::kRead;
      if (!op->bounce_buf.empty()) {
        op->bounce_buf.clear();
      }
      op->sgl_buf.SetSingleBuffer(op->user_dst, op->slice_len);
      if (mode == DaosMode::kArray) {
        op->BindArrayIo(static_cast<daos_off_t>(op->get->offset), op->get->len);
      }
      op->get->retry = op->retry_attempt;
      op->get->backend_retried = true;
      break;
    case OpKind::kDelete:
      op->phase = Phase::kDestroy;
      op->del->retry = op->retry_attempt;
      op->del->backend_retried = true;
      break;
    case OpKind::kBatchDeleteShard:
      return false;
  }

  const uint64_t backoff_ns =
      ComputeDirectRetryBackoffNs(op->retry_attempt, op->kind == OpKind::kPut);
  op->retry_at_ns = SteadyNowNs() + backoff_ns;
  queue->PushRetry(op);
  return true;
}

void DaosAccesser::Impl::Finish(Queue* queue, Op* op, int rc,
                                bool count_inflight) {
  queue->RemoveActive(op);
  if (queue->eq_failed) {
    // A missing EQ is a transport failure, even for idempotent deletes.
    if (rc == -DER_NONEXIST) rc = -DER_SHUTDOWN;
  } else if (rc < 0) {
    if (IsStaleHandleError(rc)) {
      ScheduleAsyncReconnect(rc, op->seen_gen);
    }
    if (TryScheduleRetryOnReactor(queue, op, rc, count_inflight)) {
      return;
    }
  }
  const uint64_t t_before_fini = profile ? SteadyNowNs() : 0;
  if (op->array_cont_guard) {
    CloseArray(&op->oh);
    op->array_cont_guard.reset();
  }
  if (op->ev_live) {
    daos_event_fini(&op->ev);
    op->ev_live = false;
  }
  const uint64_t t_after_fini = profile ? SteadyNowNs() : 0;
  if (count_inflight) {
    --queue->inflight;
  }
  CompleteCallback(op, rc);
  if (profile && op->t_polled_ns > 0 && op->t_launched_ns > 0) {
    const uint64_t t_after_cb = SteadyNowNs();
    ++queue->prof_ops;
    if (op->t_ctx_start_ns > 0 && op->t_daos_enter_ns >= op->t_ctx_start_ns) {
      queue->prof_wrapper_in_ns += (op->t_daos_enter_ns - op->t_ctx_start_ns);
    }
    if (op->t_enqueued_ns >= op->t_daos_enter_ns) {
      queue->prof_daos_enq_ns += (op->t_enqueued_ns - op->t_daos_enter_ns);
    }
    if (op->t_reactor_pop_ns >= op->t_enqueued_ns) {
      queue->prof_q_wait_ns += (op->t_reactor_pop_ns - op->t_enqueued_ns);
    }
    if (op->t_launched_ns >= op->t_reactor_pop_ns) {
      queue->prof_launch_ns += (op->t_launched_ns - op->t_reactor_pop_ns);
    }
    if (op->t_polled_ns >= op->t_launched_ns) {
      queue->prof_rtt_ns += (op->t_polled_ns - op->t_launched_ns);
    }
    if (t_before_fini >= op->t_polled_ns) {
      queue->prof_batch_wait_ns += (t_before_fini - op->t_polled_ns);
    }
    if (t_after_fini >= t_before_fini) {
      queue->prof_fini_ns += (t_after_fini - t_before_fini);
    }
    if (t_after_cb >= t_after_fini) {
      queue->prof_cb_ns += (t_after_cb - t_after_fini);
    }
  }
  ReleaseOp(queue, op);
}

int DaosAccesser::Impl::Rearm(Queue* queue, Op* op) {
  if (op->ev_live) {
    int rc = daos_event_fini(&op->ev);
    op->ev_live = false;
    if (rc != 0) return rc;
  }
  std::memset(&op->ev, 0, sizeof(op->ev));
  int rc = daos_event_init(&op->ev, queue->eq, nullptr);
  if (rc == 0) op->ev_live = true;
  return rc;
}

int DaosAccesser::Impl::Launch(Queue* queue, Op* op) {
  queue->AddActive(op);
  if (mode == DaosMode::kShardedObj) {
    switch (op->phase) {
      case Phase::kWrite:
        return daos_obj_update(op->oh, DAOS_TX_NONE, 0, &op->dkey, 1,
                               &op->obj_iod, &op->sgl_buf.sgl, &op->ev);
      case Phase::kStat:
        return daos_obj_fetch(op->oh, DAOS_TX_NONE, 0, &op->dkey, 1,
                              &op->obj_iod, nullptr, nullptr, &op->ev);
      case Phase::kRead:
        return daos_obj_fetch(op->oh, DAOS_TX_NONE, 0, &op->dkey, 1,
                              &op->obj_iod, &op->sgl_buf.sgl, nullptr, &op->ev);
      case Phase::kDestroy:
        if (op->batch_punch) {
          auto& group = *op->batch_punch;
          return daos_obj_punch_akeys(
              op->oh, DAOS_TX_NONE, 0, &group.dkey_iov,
              static_cast<unsigned>(group.akey_iovs.size()),
              group.akey_iovs.data(), &op->ev);
        }
        if (op->punch_dkey) {
          return daos_obj_punch_dkeys(op->oh, DAOS_TX_NONE, 0, 1, &op->dkey,
                                      &op->ev);
        }
        return daos_obj_punch_akeys(op->oh, DAOS_TX_NONE, 0, &op->dkey, 1,
                                    &op->akey, &op->ev);
      case Phase::kTruncate:
        return -DER_INVAL;
    }
    return -DER_INVAL;
  }

  switch (op->phase) {
    case Phase::kWrite:
      return daos_array_write(op->oh, DAOS_TX_NONE, &op->arr_iod,
                              &op->sgl_buf.sgl, &op->ev);
    case Phase::kTruncate:
      return daos_array_set_size(op->oh, DAOS_TX_NONE, op->arr_range.rg_len,
                                 &op->ev);
    case Phase::kRead:
      return daos_array_read(op->oh, DAOS_TX_NONE, &op->arr_iod,
                             &op->sgl_buf.sgl, &op->ev);
    case Phase::kStat:
      return daos_array_get_size(op->oh, DAOS_TX_NONE, &op->obj_size, &op->ev);
    case Phase::kDestroy:
      return daos_array_destroy(op->oh, DAOS_TX_NONE, &op->ev);
  }
  return -DER_INVAL;
}

void DaosAccesser::Impl::StartOpOnReactor(Queue* queue, Op* op) {
  if (queue->eq_failed) {
    Finish(queue, op, -DER_SHUTDOWN, false);
    return;
  }
  if (profile) {
    op->t_reactor_pop_ns = SteadyNowNs();
  }
  int rc = 0;
  if (mode == DaosMode::kShardedObj) {
    RefreshLocalShardSnapshotIfNeeded(queue);
    op->seen_gen = queue->local_shard_gen;
    const auto* snap = queue->local_shard_snap.get();
    if (!snap) {
      Finish(queue, op, -DER_NO_HDL, false);
      return;
    }
    if (op->prerouted || op->batch_punch) {
      auto* group = op->batch_punch.get();
      const bool ec = group ? group->use_ec : op->prerouted_use_ec;
      const size_t shard = group ? group->shard_index : op->prerouted_shard;
      const auto& table = ec ? snap->ec_ohs : snap->rp_ohs;
      if (shard >= table.size() || daos_handle_is_inval(table[shard])) {
        Finish(queue, op, -DER_NO_HDL, false);
        return;
      }
      op->oh = table[shard];
      if (op->prerouted) {
        d_iov_set(&op->dkey, &op->dkey_u64, sizeof(op->dkey_u64));
        d_iov_set(&op->akey, &op->akey_u64, sizeof(op->akey_u64));
      } else {
        group->BindKeys(otype == DAOS_OT_MULTI_UINT64);
      }
    } else {
      BindShardedKeys(*snap, op->KeyView(), op->known_block_size, &op->oh,
                      &op->dkey, &op->akey, &op->dkey_u64, &op->akey_u64,
                      &op->punch_dkey, op->dkey_inline,
                      sizeof(op->dkey_inline));
    }
    if (op->kind == OpKind::kPut) {
      const daos_size_t len =
          op->fanout ? op->slice_len : op->put->payload.Size();
      const daos_off_t off = op->fanout ? op->slice_off : 0;
      if (iod_type == DaosIodType::kArray) {
        op->BindObjArrayIo(off, len, /*iod_size=*/1);
      } else {
        op->BindObjSingleIo(/*iod_size=*/len);
      }
    } else if (op->kind == OpKind::kGet) {
      const daos_size_t len = op->slice_len;
      const daos_off_t off = op->slice_off;
      if (iod_type == DaosIodType::kArray) {
        op->BindObjArrayIo(off, len, /*iod_size=*/1);
        op->phase = Phase::kRead;
      } else if (off == 0) {
        op->BindObjSingleIo(/*iod_size=*/len);
        op->phase = Phase::kRead;
      } else {
        op->BindObjSingleIo(/*iod_size=*/DAOS_REC_ANY);
        op->phase = Phase::kStat;
      }
    }
  } else {
    daos_obj_id_t oid{};
    rc = OidForKey(op->KeyView(), &oid);
    if (rc == 0) {
      const unsigned int open_mode =
          (op->kind == OpKind::kGet) ? DAOS_OO_RO : DAOS_OO_RW;
      rc = OpenArray(oid, open_mode, &op->oh, &op->array_cont_guard);
    }
    if (rc != 0) {
      Finish(queue, op, rc, /*count_inflight=*/false);
      return;
    }
  }

  std::memset(&op->ev, 0, sizeof(op->ev));
  rc = daos_event_init(&op->ev, queue->eq, nullptr);
  if (rc != 0) {
    Finish(queue, op, rc, /*count_inflight=*/false);
    return;
  }
  op->ev_live = true;
  ++queue->inflight;

  rc = Launch(queue, op);
  if (profile) {
    op->t_launched_ns = SteadyNowNs();
  }
  if (rc != 0) {
    Finish(queue, op, rc, /*count_inflight=*/true);
  }
}

void DaosAccesser::Impl::OnEvent(Queue* queue, Op* op) {
  queue->RemoveActive(op);
  const int rc = op->ev.ev_error;

  if (mode == DaosMode::kShardedObj) {
    switch (op->phase) {
      case Phase::kWrite:
        Finish(queue, op, rc, true);
        return;
      case Phase::kDestroy:
        Finish(queue, op, rc == -DER_NONEXIST ? 0 : rc, true);
        return;
      case Phase::kStat: {
        if (rc != 0) {
          Finish(queue, op, rc, true);
          return;
        }
        const daos_size_t actual_sz = op->obj_iod.iod_size;
        if (actual_sz == 0) {
          Finish(queue, op, -DER_NONEXIST, true);
          return;
        }
        if (!RangeFits(op->slice_off, op->slice_len, actual_sz)) {
          Finish(queue, op, -DER_IO, true);
          return;
        }
        op->bounce_buf.resize(static_cast<size_t>(actual_sz));
        op->sgl_buf.SetSingleBuffer(op->bounce_buf.data(),
                                    op->bounce_buf.size());
        op->BindObjSingleIo(actual_sz);
        op->phase = Phase::kRead;
        int next = Rearm(queue, op);
        if (next == 0) next = Launch(queue, op);
        if (next != 0) Finish(queue, op, next, true);
        return;
      }
      case Phase::kRead:
        if (rc == -DER_REC2BIG && iod_type == DaosIodType::kSingle &&
            op->bounce_buf.empty()) {
          op->BindObjSingleIo(DAOS_REC_ANY);
          op->phase = Phase::kStat;
          int next = Rearm(queue, op);
          if (next == 0) next = Launch(queue, op);
          if (next != 0) Finish(queue, op, next, true);
          return;
        }
        if (rc != 0) {
          Finish(queue, op, rc, true);
          return;
        }
        if (iod_type == DaosIodType::kArray) {
          const int result = CheckArrayFetch(
              op->obj_iod.iod_size, op->sgl_buf.sgl, op->slice_len);
          if (result != 0) {
            Finish(queue, op, result, true);
            return;
          }
        } else {
          if (op->obj_iod.iod_size == 0 && op->slice_len > 0) {
            Finish(queue, op, -DER_NONEXIST, true);
            return;
          }
          if (!op->bounce_buf.empty()) {
            if (!RangeFits(op->slice_off, op->slice_len,
                           op->obj_iod.iod_size)) {
              Finish(queue, op, -DER_IO, true);
              return;
            }
            std::memcpy(
                op->user_dst,
                op->bounce_buf.data() + static_cast<size_t>(op->slice_off),
                static_cast<size_t>(op->slice_len));
          } else if (op->obj_iod.iod_size < op->slice_len) {
            Finish(queue, op, -DER_IO, true);
            return;
          }
        }
        if (op->slice_len >
            static_cast<uint64_t>(std::numeric_limits<int>::max())) {
          Finish(queue, op, -DER_OVERFLOW, true);
          return;
        }
        Finish(queue, op, static_cast<int>(op->slice_len), true);
        return;
      default:
        Finish(queue, op, -DER_INVAL, true);
        return;
    }
  }

  switch (op->phase) {
    case Phase::kWrite:
      if (rc != 0 || !truncate) {
        Finish(queue, op, rc, true);
        return;
      }
      op->phase = Phase::kTruncate;
      break;
    case Phase::kTruncate:
      Finish(queue, op, rc, true);
      return;
    case Phase::kDestroy:
      Finish(queue, op, rc == -DER_NONEXIST ? 0 : rc, true);
      return;
    case Phase::kRead:
      if (rc != 0) {
        Finish(queue, op, rc, true);
        return;
      }
      if (op->arr_range.rg_len == 0) {
        Finish(queue, op, 0, true);
        return;
      }
      if (op->arr_iod.arr_nr_read > 0 || op->sgl_buf.sgl.sg_nr_out > 0) {
        daos_size_t actual = op->arr_iod.arr_nr_read;
        if (actual == 0) {
          actual = (op->arr_iod.arr_nr_short_read <= op->arr_range.rg_len)
                       ? (op->arr_range.rg_len - op->arr_iod.arr_nr_short_read)
                       : op->arr_range.rg_len;
        }
        if (actual >
            static_cast<daos_size_t>(std::numeric_limits<int>::max())) {
          Finish(queue, op, -DER_OVERFLOW, true);
          return;
        }
        Finish(queue, op, static_cast<int>(actual), true);
        return;
      }
      op->phase = Phase::kStat;
      break;
    case Phase::kStat:
      if (rc != 0) {
        Finish(queue, op, rc, true);
        return;
      }
      Finish(queue, op, op->obj_size == 0 ? -DER_NONEXIST : 0, true);
      return;
  }

  int next = Rearm(queue, op);
  if (next == 0) next = Launch(queue, op);
  if (next != 0) Finish(queue, op, next, true);
}

int DaosAccesser::Impl::DrainPending(Queue* queue, int max_count) {
  int drained = 0;
  while (drained < max_count) {
    Op* op = queue->PopMpsc();
    if (op == nullptr) break;
    queue->pending_approx.fetch_sub(1, std::memory_order_relaxed);
    StartOpOnReactor(queue, op);
    ++drained;
  }
  return drained;
}

int DaosAccesser::Impl::DrainReadyRetries(Queue* queue, int max_count) {
  if (queue->retry_heap.empty() || max_count <= 0) {
    return 0;
  }
  const uint64_t now = SteadyNowNs();
  int drained = 0;
  while (drained < max_count && !queue->retry_heap.empty()) {
    if (queue->TopRetry()->retry_at_ns > now) {
      break;
    }
    Op* op = queue->PopRetry();
    StartOpOnReactor(queue, op);
    ++drained;
  }
  return drained;
}

void DaosAccesser::Impl::CancelAllRetries(Queue* queue, int rc) {
  while (!queue->retry_heap.empty()) {
    Op* op = queue->PopRetry();
    op->max_retries = 0;
    Finish(queue, op, rc, /*count_inflight=*/false);
  }
}

void DaosAccesser::Impl::FailEventQueue(Queue* queue, int rc) {
  queue->eq_failed = true;
  if (!daos_handle_is_inval(queue->eq)) {
    const int drc = daos_eq_destroy(queue->eq, DAOS_EQ_DESTROY_FORCE);
    if (drc != 0) LOG(WARNING) << "daos_eq_destroy failed: " << d_errdesc(drc);
    queue->eq = DAOS_HDL_INVAL;
  }

  // No more completions can be polled. Do not finalize against a dead EQ.
  queue->inflight = 0;
  while (Op* op = queue->active_head) {
    op->ev_live = false;
    Finish(queue, op, rc, false);
  }
  while (Op* op = queue->PopMpsc()) {
    queue->pending_approx.fetch_sub(1, std::memory_order_relaxed);
    Finish(queue, op, rc, false);
  }
  CancelAllRetries(queue, rc);
  queue->local_shard_snap.reset();
  queue->has_older_gen_active = false;
  PublishReclaimSafeGen(queue);
}

void DaosAccesser::Impl::ReactorLoop(Queue* queue, std::promise<int> eq_ready) {
  if (queue->pin_cpu >= 0) {
    PinCurrentThreadToCpu(queue->pin_cpu);
  }

  const int eq_rc = daos_eq_create(&queue->eq);
  eq_ready.set_value(eq_rc);
  if (eq_rc != 0) {
    queue->reclaim_watermark.safe_gen.store(kDaosReclaimGenExempt,
                                            std::memory_order_release);
    return;
  }

  int consecutive_poll_errors = 0;
  uint64_t idle_start_ns = 0;
  constexpr unsigned kBatch = 64;
  daos_event_t* events[kBatch];

  while (true) {
    RefreshLocalShardSnapshotIfNeeded(queue);
    PublishReclaimSafeGen(queue);

    const int max_inflight = std::max(1, FLAGS_daos_max_inflight_per_eq);
    int budget = max_inflight - queue->inflight;
    int drained = 0;
    if (budget > 0) {
      const int rd = DrainReadyRetries(queue, std::min(budget, 16));
      drained += rd;
      budget -= rd;
      if (budget > 0) {
        drained += DrainPending(queue, std::min(budget, 64));
      }
    }

    if (drained > 0 || queue->inflight > 0) idle_start_ns = 0;
    if (queue->inflight > 0) {
      if (profile) ++queue->prof_polls;
      const int64_t timeout = poll_busy ? DAOS_EQ_NOWAIT : 1000;
      int n =
          daos_eq_poll(queue->eq, /*wait_running=*/1, timeout, kBatch, events);
      if (n < 0) {
        LOG_EVERY_N(ERROR, 1000) << "daos_eq_poll failed: " << d_errdesc(n);
        ++consecutive_poll_errors;
        if (n == -DER_SHUTDOWN || n == -DER_NONEXIST || n == -DER_NO_HDL ||
            consecutive_poll_errors >= 64) {
          FailEventQueue(queue, n);
        }
        continue;
      }
      consecutive_poll_errors = 0;
      if (n > 0) {
        const uint64_t t_polled = profile ? SteadyNowNs() : 0;
        if (profile) ++queue->prof_poll_hits;
        for (int i = 0; i < n; ++i) {
          Op* op = static_cast<Op*>(reinterpret_cast<OpHeader*>(events[i]));
          if (profile) op->t_polled_ns = t_polled;
          OnEvent(queue, op);
        }
        continue;
      }
      if (drained == 0 && poll_busy &&
          queue->pending_approx.load(std::memory_order_relaxed) == 0) {
        CpuRelax();
      }
      continue;
    }

    if (queue->pending_approx.load(std::memory_order_acquire) > 0) {
      continue;
    }
    if (queue->stop.load(std::memory_order_acquire)) {
      CancelAllRetries(queue, -DER_CANCELED);
      if (DrainPending(queue, 64) > 0) continue;
      break;
    }
    if (!queue->retry_heap.empty() &&
        queue->TopRetry()->retry_at_ns <= SteadyNowNs()) {
      continue;
    }

    if (idle_spin_ns > 0) {
      const uint64_t now = SteadyNowNs();
      if (idle_start_ns == 0) idle_start_ns = now;
      if (now - idle_start_ns < idle_spin_ns) {
        CpuRelax();
        continue;
      }
    }
    // A launch may have refreshed the snapshot and then failed synchronously.
    if (drained > 0) PublishReclaimSafeGen(queue);
    std::unique_lock<std::mutex> lock(queue->sleep_mu);
    auto needs_snap_refresh = [this, queue] {
      return mode == DaosMode::kShardedObj && !queue->eq_failed &&
             queue->local_shard_gen !=
                 reconnect_gen.load(std::memory_order_acquire);
    };
    auto wake = [queue, &needs_snap_refresh] {
      return queue->pending_approx.load(std::memory_order_acquire) > 0 ||
             queue->stop.load(std::memory_order_acquire) ||
             needs_snap_refresh();
    };
    queue->sleeping.store(true, std::memory_order_seq_cst);
    if (queue->pending_approx.load(std::memory_order_seq_cst) > 0 ||
        queue->stop.load(std::memory_order_seq_cst) || needs_snap_refresh()) {
      queue->sleeping.store(false, std::memory_order_relaxed);
      continue;
    }
    if (!queue->retry_heap.empty()) {
      const uint64_t now = SteadyNowNs();
      const uint64_t due = queue->TopRetry()->retry_at_ns;
      if (due <= now) {
        queue->sleeping.store(false, std::memory_order_relaxed);
        continue;
      }
      queue->sleep_cv.wait_for(lock, std::chrono::nanoseconds(due - now), wake);
    } else {
      queue->sleep_cv.wait(lock, wake);
    }
    queue->sleeping.store(false, std::memory_order_relaxed);
    idle_start_ns = 0;
  }
  queue->local_shard_snap.reset();
  queue->reclaim_watermark.safe_gen.store(kDaosReclaimGenExempt,
                                          std::memory_order_release);
}

void DaosAccesser::Impl::Enqueue(Queue* queue, Op* op) {
  if (profile) {
    op->t_enqueued_ns = SteadyNowNs();
  }
  queue->PushMpsc(op);
  queue->pending_approx.fetch_add(1, std::memory_order_seq_cst);
  if (queue->sleeping.load(std::memory_order_seq_cst)) {
    std::lock_guard<std::mutex> lock(queue->sleep_mu);
    queue->sleep_cv.notify_one();
  }
}

DaosAccesser::DaosAccesser(const DaosOptions& options) : options_(options) {}

DaosAccesser::~DaosAccesser() { Stop(); }

bool DaosAccesser::Init() {
  impl_ = std::make_unique<Impl>(options_);
  if (!impl_->Start()) {
    impl_.reset();
    return false;
  }
  return true;
}

bool DaosAccesser::Stop() {
  if (impl_) impl_->Shutdown();
  return true;
}

bool DaosAccesser::ContainerExist() {
  Impl::Submission submit(impl_.get());
  if (!submit.queue || !impl_->cont_conn) return false;
  auto coh_guard = impl_->cont_conn->SnapshotHandle();
  if (!coh_guard || daos_handle_is_inval(coh_guard->coh)) return false;
  if (!impl_->has_ec_table) return true;
  if (!impl_->rp_cont_conn) return false;
  auto rp_guard = impl_->rp_cont_conn->SnapshotHandle();
  return rp_guard && !daos_handle_is_inval(rp_guard->coh);
}

Status DaosAccesser::Put(const std::string& key, const PutPayload& payload) {
  Impl::Submission submit(impl_.get());
  if (!submit.queue) {
    return Status::Internal("DAOS accesser is not initialized");
  }
  return impl_->Put(key, payload);
}

Status DaosAccesser::Get(const std::string& key, std::string* data) {
  Impl::Submission submit(impl_.get());
  if (!submit.queue) {
    return Status::Internal("DAOS accesser is not initialized");
  }
  return impl_->Get(key, data);
}

Status DaosAccesser::Range(const std::string& key, off_t offset, size_t length,
                           char* buffer) {
  Impl::Submission submit(impl_.get());
  if (!submit.queue) {
    return Status::Internal("DAOS accesser is not initialized");
  }
  return impl_->Range(key, offset, length, buffer);
}

bool DaosAccesser::BlockExist(const std::string& key) {
  Impl::Submission submit(impl_.get());
  return submit.queue && impl_->BlockExist(key);
}

Status DaosAccesser::Delete(const std::string& key) {
  Impl::Submission submit(impl_.get());
  if (!submit.queue) {
    return Status::Internal("DAOS accesser is not initialized");
  }
  return impl_->Delete(key);
}

Status DaosAccesser::BatchDelete(const std::list<std::string>& keys) {
  if (keys.empty()) return Status::OK();
  Status status = Status::OK();
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  auto context = std::make_shared<BatchDeleteObjectAsyncContext>(keys);
  context->cb = [&](const std::shared_ptr<BatchDeleteObjectAsyncContext>& ctx) {
    std::lock_guard<std::mutex> lock(mu);
    status = ctx->status;
    done = true;
    cv.notify_one();
  };
  AsyncBatchDelete(keys, context);
  std::unique_lock<std::mutex> lock(mu);
  cv.wait(lock, [&]() { return done; });
  return status;
}

void DaosAccesser::AsyncPut(const std::string& key,
                            std::shared_ptr<PutObjectAsyncContext> context) {
  Impl::Submission submit(impl_.get());
  if (!submit.queue) {
    context->status = Status::Internal("DAOS accesser is not initialized");
    context->cb(context);
    return;
  }
  const size_t put_size = context->payload.Size();
  const size_t slice_cfg = impl_->dkey_slice;
  if (impl_->mode == DaosMode::kShardedObj &&
      SpansDkeySlices(0, put_size, slice_cfg)) {
    auto fan = std::make_shared<Impl::Op::SliceFanout>();
    fan->kind = Impl::OpKind::kPut;
    fan->put = std::move(context);
    const size_t pieces = (put_size - 1) / slice_cfg + 1;
    fan->remaining.store(pieces, std::memory_order_relaxed);
    for (size_t piece = 0; piece < pieces; ++piece) {
      const size_t off = piece * slice_cfg;
      const size_t len = std::min(slice_cfg, put_size - off);
      auto* queue = impl_->PickQueue();
      auto* op = impl_->AcquireOp(queue);
      op->kind = Impl::OpKind::kPut;
      op->phase = Impl::Phase::kWrite;
      op->known_block_size = put_size;
      op->SetKey(PieceKey(key, piece));
      op->fanout = fan;
      op->slice_off = 0;
      op->slice_len = len;
      op->sgl_buf.SetPayloadRange(fan->put->payload, off, len);
      impl_->Enqueue(queue, op);
    }
    return;
  }
  const uint64_t t_enter = impl_->profile ? SteadyNowNs() : 0;
  auto* queue = impl_->PickQueue();
  auto* op = impl_->AcquireOp(queue);
  if (impl_->profile) {
    op->t_ctx_start_ns = static_cast<uint64_t>(context->start_time) * 1000ULL;
    op->t_daos_enter_ns = t_enter;
  }
  op->kind = Impl::OpKind::kPut;
  op->phase = Impl::Phase::kWrite;
  op->known_block_size = put_size;
  impl_->PrepareKey(op, key);
  if (context->max_retries > 0) {
    op->max_retries = context->max_retries;
    context->backend_retried = true;
  }
  op->put = std::move(context);
  op->sgl_buf.SetPayload(op->put->payload);
  if (impl_->mode == DaosMode::kArray) {
    op->BindArrayIo(0, op->put->payload.Size());
  }
  impl_->Enqueue(queue, op);
}

void DaosAccesser::AsyncGet(const std::string& key,
                            std::shared_ptr<GetObjectAsyncContext> context) {
  Impl::Submission submit(impl_.get());
  if (!submit.queue) {
    context->status = Status::Internal("DAOS accesser is not initialized");
    context->cb(context);
    return;
  }
  if (context->offset < 0 || context->buf == nullptr ||
      !RangeFits(context->offset, context->len,
                 std::numeric_limits<size_t>::max())) {
    submit.Release();
    context->status = Status::InvalidParam("DAOS range offset or buffer");
    context->cb(context);
    return;
  }
  const size_t slice_cfg = impl_->dkey_slice;
  if (impl_->mode == DaosMode::kShardedObj &&
      SpansDkeySlices(static_cast<size_t>(context->offset), context->len,
                      slice_cfg)) {
    auto fan = std::make_shared<Impl::Op::SliceFanout>();
    fan->kind = Impl::OpKind::kGet;
    fan->get = std::move(context);
    const size_t begin = static_cast<size_t>(fan->get->offset);
    const size_t end = begin + fan->get->len;
    const size_t pieces = (end - 1) / slice_cfg - begin / slice_cfg + 1;
    fan->remaining.store(pieces, std::memory_order_relaxed);
    size_t pos = begin;
    while (pos < end) {
      const size_t piece = pos / slice_cfg;
      const size_t base = piece * slice_cfg;
      const size_t n = std::min(slice_cfg - (pos - base), end - pos);
      auto* queue = impl_->PickQueue();
      auto* op = impl_->AcquireOp(queue);
      op->kind = Impl::OpKind::kGet;
      op->phase = Impl::Phase::kRead;
      op->SetKey(PieceKey(key, piece));
      op->fanout = fan;
      op->slice_off = static_cast<daos_off_t>(pos - base);
      op->slice_len = n;
      op->user_dst = fan->get->buf + (pos - begin);
      op->sgl_buf.SetSingleBuffer(op->user_dst, n);
      impl_->Enqueue(queue, op);
      pos += n;
    }
    return;
  }
  const uint64_t t_enter = impl_->profile ? SteadyNowNs() : 0;
  auto* queue = impl_->PickQueue();
  auto* op = impl_->AcquireOp(queue);
  if (impl_->profile) {
    op->t_ctx_start_ns = static_cast<uint64_t>(context->start_time) * 1000ULL;
    op->t_daos_enter_ns = t_enter;
  }
  op->kind = Impl::OpKind::kGet;
  op->phase = Impl::Phase::kRead;
  if (impl_->mode == DaosMode::kShardedObj && slice_cfg > 0 &&
      static_cast<size_t>(context->offset) >= slice_cfg) {
    const size_t piece = static_cast<size_t>(context->offset) / slice_cfg;
    const size_t local_off =
        static_cast<size_t>(context->offset) - piece * slice_cfg;
    op->SetKey(PieceKey(key, piece));
    op->slice_off = static_cast<daos_off_t>(local_off);
  } else {
    impl_->PrepareKey(op, key);
    op->slice_off = static_cast<daos_off_t>(context->offset);
  }
  op->slice_len = context->len;
  op->user_dst = context->buf;
  if (context->max_retries > 0) {
    op->max_retries = context->max_retries;
    context->backend_retried = true;
  }
  op->get = std::move(context);
  op->sgl_buf.SetSingleBuffer(op->user_dst, op->slice_len);
  if (impl_->mode == DaosMode::kArray) {
    op->BindArrayIo(static_cast<daos_off_t>(op->get->offset), op->get->len);
  }
  impl_->Enqueue(queue, op);
}

void DaosAccesser::AsyncDelete(
    const std::string& key, std::shared_ptr<DeleteObjectAsyncContext> context) {
  Impl::Submission submit(impl_.get());
  if (!submit.queue) {
    context->status = Status::Internal("DAOS accesser is not initialized");
    context->cb(context);
    return;
  }
  auto* queue = impl_->PickQueue();
  auto* op = impl_->AcquireOp(queue);
  op->kind = Impl::OpKind::kDelete;
  op->phase = Impl::Phase::kDestroy;
  impl_->PrepareKey(op, key);
  if (context->max_retries > 0) {
    op->max_retries = context->max_retries;
    context->backend_retried = true;
  }
  op->del = std::move(context);
  impl_->Enqueue(queue, op);
}

void DaosAccesser::AsyncBatchDelete(
    const std::list<std::string>& keys,
    std::shared_ptr<BatchDeleteObjectAsyncContext> context) {
  if (keys.empty()) {
    context->status = Status::OK();
    context->cb(context);
    return;
  }
  Impl::Submission submit(impl_.get());
  if (!submit.queue) {
    context->status = Status::Internal("DAOS accesser is not initialized");
    context->cb(context);
    return;
  }

  auto batch = std::make_shared<Impl::BatchDeleteState>();
  batch->ctx = std::move(context);

  auto enqueue = [&](std::string_view key,
                     std::unique_ptr<Impl::BatchPunchGroup> group,
                     const DaosKeyRoute* preroute = nullptr) {
    batch->remaining.fetch_add(1, std::memory_order_relaxed);
    auto* queue = impl_->PickQueue();
    auto* op = impl_->AcquireOp(queue);
    op->kind = Impl::OpKind::kBatchDeleteShard;
    op->phase = Impl::Phase::kDestroy;
    if (group) {
      op->punch_dkey = false;
      op->batch_punch = std::move(group);
    } else if (preroute) {
      op->prerouted = true;
      op->prerouted_use_ec = impl_->has_ec_table && preroute->use_ec;
      op->prerouted_shard = preroute->shard_index;
      op->punch_dkey = ShouldPunchDaosDkey(impl_->use_fs_layout,
                                           /*is_integer_keys=*/true,
                                           impl_->has_ec_table, *preroute);
      op->dkey_u64 = preroute->dkey_u64;
      op->akey_u64 = preroute->akey_u64;
    } else {
      op->SetKey(key);
    }
    op->batch = batch;
    impl_->Enqueue(queue, op);
  };

  if (impl_->mode == DaosMode::kShardedObj && impl_->dkey_slice == 0 &&
      impl_->use_fs_layout) {
    constexpr size_t kMaxBatchPunchAkeys = 64;
    using GroupKey = std::tuple<bool, size_t, uint64_t>;
    std::map<GroupKey, std::unique_ptr<Impl::BatchPunchGroup>> groups;
    const bool integer_keys = impl_->otype == DAOS_OT_MULTI_UINT64;
    for (const auto& key : keys) {
      const auto route = RouteDaosBlockKey(key, 0, impl_->options);
      if (ShouldPunchDaosDkey(/*use_fs_layout=*/true, integer_keys,
                              impl_->has_ec_table, route)) {
        enqueue(key, nullptr, integer_keys ? &route : nullptr);
        continue;
      }
      const bool use_ec = impl_->has_ec_table && route.use_ec;
      auto& group = groups[{use_ec, route.shard_index, route.dkey_u64}];
      // Hashed dkeys retain the full wave even if its packed 47 bits wrap.
      if (group && !integer_keys && group->wave != route.wave) {
        enqueue({}, std::move(group));
      }
      if (!group) {
        group = std::make_unique<Impl::BatchPunchGroup>();
        group->use_ec = use_ec;
        group->shard_index = route.shard_index;
        group->bucket_dkey_u64 = route.dkey_u64;
        if (!integer_keys) {
          group->wave = route.wave;
          group->bucket_dkey_str = "w" + std::to_string(route.wave) + "_b" +
                                   std::to_string(route.bucket_index);
        }
      }
      if (integer_keys) {
        group->akey_u64s.push_back(route.akey_u64);
      } else {
        group->akey_strs.push_back(key);
      }
      if (group->akey_u64s.size() + group->akey_strs.size() ==
          kMaxBatchPunchAkeys) {
        enqueue({}, std::move(group));
      }
    }
    for (auto& entry : groups) {
      if (entry.second) enqueue({}, std::move(entry.second));
    }
  } else {
    for (const auto& key : keys) enqueue(key, nullptr);
  }
  submit.Release();
  batch->Done(0);
}

}  // namespace blockaccess
}  // namespace dingofs
