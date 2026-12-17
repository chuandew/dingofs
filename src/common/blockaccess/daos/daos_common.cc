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

#include "common/blockaccess/daos/daos_common.h"

#include <gflags/gflags.h>
#ifdef __linux__
#include <sched.h>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <string_view>
#include <unordered_set>

namespace dingofs {
namespace blockaccess {

DEFINE_string(daos_mode, "array",
              "DAOS standalone bench storage mode: 'array', 'sharded_obj', "
              "'indep_array', 'indep_single', 'bucket_array', 'bucket_single'");
DEFINE_int32(daos_event_queues, 0,
             "number of DAOS event queues (one reactor/poller thread and one "
             "CaRT context each, 0 = auto: clamp(cpus / 4, 4, 16))");
DEFINE_int32(daos_max_inflight_per_eq, 512,
             "maximum concurrent inflight DAOS events per event queue before "
             "reactor pauses MPSC dequeue");
DEFINE_uint64(daos_array_chunk_size, 1048576,
              "DAOS array chunk size in bytes; cell size is 1");
DEFINE_bool(daos_put_truncate, false,
            "after a DAOS array write, set_size so a shorter put truncates "
            "the previous object (not needed for immutable DingoFS blocks)");
DEFINE_uint32(daos_obj_shards, 256,
              "number of pre-opened sharded DAOS objects in standalone bench");
DEFINE_bool(daos_poll_busy, true,
            "use DAOS_EQ_NOWAIT polling while ops are inflight (sleeps on "
            "condvar when idle)");
DEFINE_uint32(daos_idle_spin_us, 100,
              "microseconds to busy-spin when idle before sleeping on condvar "
              "when daos_poll_busy is true (0 disables)");
DEFINE_bool(daos_pin_pollers, false,
            "pin DAOS EQ poller threads to CPUs inside the process affinity "
            "mask");
DEFINE_string(daos_dkey_mode, "independent",
              "standalone bench sharded_obj dkey layout: 'independent' or "
              "'bucket'");
DEFINE_uint32(daos_dkey_buckets, 256,
              "number of dkey buckets per shard object in standalone bench");
DEFINE_string(daos_iod_type, "array",
              "standalone bench sharded_obj IOD type: 'array' or 'single'");
DEFINE_uint64(daos_dkey_slice_bytes, 0,
              "max bytes per piece in standalone sharded_obj bench (0 disables "
              "slicing so 1 block = 1 unsplit key)");
DEFINE_bool(daos_profile, false,
            "collect per-layer nanosecond latency breakdown and print on Stop");
DEFINE_string(daos_otype, "multi_hashed",
              "standalone bench sharded_obj DAOS object type");
DEFINE_string(daos_akey_encoding, "string",
              "standalone bench bucket-mode akey encoding");
DEFINE_bool(daos_inline_submit, true,
            "submit DAOS async block requests directly to lock-free DaosAccesser "
            "queues without bouncing through ObjectStorage global threadpool");

namespace {

std::string ToUpperAscii(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return s;
}

std::string ToLowerAscii(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

bool IsPowerOfTwoU32(uint32_t v) { return v > 0 && (v & (v - 1)) == 0; }

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                    [](unsigned char x, unsigned char y) {
                      return std::toupper(x) == std::toupper(y);
                    });
}

bool LayoutError(std::string* err, const std::string& message) {
  if (err != nullptr) *err = message;
  return false;
}

nlohmann::json LayoutFields(const DaosOptions& opts) {
  return {{"fs_id", opts.fs_id},
          {"layout_version", opts.layout_version},
          {"otype", opts.otype},
          {"obj_shards", opts.obj_shards},
          {"dkey_buckets", opts.dkey_buckets},
          {"small_bucket_bytes", kDaosSmallBucketThresholdBytes},
          {"bucket_wave_depth", kDaosSmallBucketWaveDepth},
          {"rp_oclass", opts.rp_oclass},
          {"ec_oclass", opts.ec_oclass},
          {"ec_cell_sz", opts.ec_cell_sz},
          {"full_stripe_bytes", opts.full_stripe_bytes}};
}

}  // namespace

std::string DaosFsLayoutAttrName(uint32_t fs_id) {
  return "dingofs.fs." + std::to_string(fs_id) + ".layout";
}

namespace {

inline uint64_t Rotl64(uint64_t x, int8_t r) {
  return (x << r) | (x >> (64 - r));
}

inline uint64_t Fmix64(uint64_t k) {
  k ^= k >> 33;
  k *= 0xff51afd7ed558ccdULL;
  k ^= k >> 33;
  k *= 0xc4ceb9fe1a85ec53ULL;
  k ^= k >> 33;
  return k;
}

template <typename T>
inline bool ParseUintSv(std::string_view sv, T* out) {
  if (sv.empty()) return false;
  const char* begin = sv.data();
  const char* end = begin + sv.size();
  auto [ptr, ec] = std::from_chars(begin, end, *out);
  return ec == std::errc() && ptr == end;
}

bool IsDaosGroupCount(std::string_view groups) {
  uint32_t count = 0;
  return groups == "X" || (ParseUintSv(groups, &count) && count > 0);
}

uint64_t MulDivU64(uint64_t val, uint64_t num, uint64_t den) {
  if (den == 0 || num == 0) return 0;
  const uint64_t q = val / den;
  const uint64_t r = val % den;
  return q * num + (r * num) / den;
}

}  // namespace

bool IsDaosRxmBufferSizeAdequate(const char* env_value, uint64_t min_bytes) {
  uint64_t bytes = 0;
  return env_value != nullptr && ParseUintSv(env_value, &bytes) &&
         bytes >= min_bytes;
}

bool IsDaosMrcEnabled(const char* env_value) {
  return env_value != nullptr && std::string_view(env_value) == "1";
}

bool IsDaosMrCacheMonitorOptimal(const char* env_value) {
  return env_value != nullptr && (EqualsIgnoreCase(env_value, "userfaultfd") ||
                                  EqualsIgnoreCase(env_value, "uffd"));
}

int ResolveDaosEventQueueCount(int requested, size_t available_cpus) {
  if (requested != 0) return std::max(0, requested);
  return static_cast<int>(std::clamp<size_t>(
      available_cpus / 4, kDaosAutoMinEventQueues, kDaosAutoMaxEventQueues));
}

int ResolveDaosContextCount(int requested, size_t available_cpus) {
  const int64_t queues = ResolveDaosEventQueueCount(requested, available_cpus);
  return static_cast<int>(std::clamp<int64_t>(queues * 2 + 16, 64, 128));
}

std::vector<int> GetAllowedCpus() {
  std::vector<int> cpus;
#ifdef __linux__
  cpu_set_t mask;
  CPU_ZERO(&mask);
  if (sched_getaffinity(0, sizeof(mask), &mask) == 0) {
    for (int i = 0; i < CPU_SETSIZE; ++i) {
      if (CPU_ISSET(i, &mask)) {
        cpus.push_back(i);
      }
    }
  }
#endif
  return cpus;
}

std::vector<int> GetPhysicalAllowedCpus(bool include_siblings) {
  const auto allowed = GetAllowedCpus();
  std::vector<int> cores;
  std::vector<int> siblings;
  std::unordered_set<std::string> seen;
  // Sysfs reports the same canonical list for every thread of a core.
  // Visit allowed IDs in ascending order, even for a partial cpuset.
  for (int cpu : allowed) {
    std::ifstream in("/sys/devices/system/cpu/cpu" + std::to_string(cpu) +
                     "/topology/thread_siblings_list");
    std::string group;
    if (!(in >> group)) return allowed;
    if (seen.insert(group).second) {
      cores.push_back(cpu);
    } else if (include_siblings) {
      siblings.push_back(cpu);
    }
  }
  cores.insert(cores.end(), siblings.begin(), siblings.end());
  return cores;
}

bool IsDaosEcOclassAuto(std::string_view ec_oclass) {
  return ec_oclass.empty() || EqualsIgnoreCase(ec_oclass, kDaosEcOclassAuto);
}

bool IsDaosEcOclassNone(std::string_view ec_oclass) {
  return EqualsIgnoreCase(ec_oclass, kDaosEcOclassNone) ||
         EqualsIgnoreCase(ec_oclass, "OFF");
}

bool HasConcreteDaosEcOclass(std::string_view ec_oclass) {
  return !IsDaosEcOclassAuto(ec_oclass) && !IsDaosEcOclassNone(ec_oclass);
}

std::string DaosRpContainerLabel(std::string_view base) {
  return std::string(base) + "_rp";
}

std::string DaosEcContainerLabel(std::string_view base) {
  return std::string(base) + "_ec";
}

bool ValidateDaosContainerBaseLabel(std::string_view base, std::string* err) {
  if (base.size() > kDaosMaxLabelLen - 3) {
    return LayoutError(err, "DAOS base label too long for container suffix");
  }
  if (base.size() >= 3) {
    const auto suffix = base.substr(base.size() - 3);
    if (EqualsIgnoreCase(suffix, "_rp") || EqualsIgnoreCase(suffix, "_ec")) {
      return LayoutError(err, "DAOS base label already ends in _rp or _ec");
    }
  }
  return true;
}

bool ResolveDaosContainerRdFac(const DaosOptions& opts, DaosContainerRdFac* out,
                               std::string* err) {
  if (out == nullptr) return LayoutError(err, "DAOS rd_fac output is null");
  const uint32_t replicas = ParseDaosRpReplicas(opts.rp_oclass);
  if (replicas == 0) {
    return LayoutError(err, "invalid DAOS rp_oclass: " + opts.rp_oclass);
  }
  const uint32_t rp_max_rf = replicas - 1;
  uint32_t ec_rf = 0;
  if (HasConcreteDaosEcOclass(opts.ec_oclass)) {
    const uint32_t parity = ParseDaosEcParityCells(opts.ec_oclass);
    if (parity == 0) {
      return LayoutError(err, "invalid DAOS ec_oclass: " + opts.ec_oclass);
    }
    if (opts.rd_fac_set && opts.rd_fac > parity) {
      return LayoutError(err, "DAOS rd_fac exceeds ec_oclass parity");
    }
    ec_rf = opts.rd_fac_set ? opts.rd_fac : parity;
  } else if (IsDaosEcOclassNone(opts.ec_oclass) && opts.rd_fac_set &&
             opts.rd_fac > rp_max_rf) {
    return LayoutError(err, "DAOS rd_fac exceeds rp_oclass tolerance");
  }
  out->rp_rd_fac =
      opts.rd_fac_set ? std::min(opts.rd_fac, rp_max_rf) : rp_max_rf;
  out->ec_rd_fac = ec_rf;
  return true;
}

void DaosMurmurHash3_128(const void* data, size_t len, uint64_t seed,
                         uint64_t* out_lo, uint64_t* out_hi) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  const size_t nblocks = len / 16;

  uint64_t h1 = seed;
  uint64_t h2 = seed ^ 0x9e3779b97f4a7c15ULL;

  constexpr uint64_t c1 = 0x87c37b91114253d5ULL;
  constexpr uint64_t c2 = 0x4cf5ad432745937fULL;

  for (size_t i = 0; i < nblocks; ++i) {
    uint64_t k1, k2;
    std::memcpy(&k1, bytes + i * 16, sizeof(k1));
    std::memcpy(&k2, bytes + i * 16 + 8, sizeof(k2));

    k1 *= c1;
    k1 = Rotl64(k1, 31);
    k1 *= c2;
    h1 ^= k1;
    h1 = Rotl64(h1, 27);
    h1 += h2;
    h1 = h1 * 5 + 0x52dce729ULL;

    k2 *= c2;
    k2 = Rotl64(k2, 33);
    k2 *= c1;
    h2 ^= k2;
    h2 = Rotl64(h2, 31);
    h2 += h1;
    h2 = h2 * 5 + 0x38495ab5ULL;
  }

  const uint8_t* tail = bytes + nblocks * 16;
  uint64_t k1 = 0;
  uint64_t k2 = 0;
  switch (len & 15) {
    case 15:
      k2 ^= static_cast<uint64_t>(tail[14]) << 48;
      [[fallthrough]];
    case 14:
      k2 ^= static_cast<uint64_t>(tail[13]) << 40;
      [[fallthrough]];
    case 13:
      k2 ^= static_cast<uint64_t>(tail[12]) << 32;
      [[fallthrough]];
    case 12:
      k2 ^= static_cast<uint64_t>(tail[11]) << 24;
      [[fallthrough]];
    case 11:
      k2 ^= static_cast<uint64_t>(tail[10]) << 16;
      [[fallthrough]];
    case 10:
      k2 ^= static_cast<uint64_t>(tail[9]) << 8;
      [[fallthrough]];
    case 9:
      k2 ^= static_cast<uint64_t>(tail[8]);
      k2 *= c2;
      k2 = Rotl64(k2, 33);
      k2 *= c1;
      h2 ^= k2;
      [[fallthrough]];
    case 8:
      k1 ^= static_cast<uint64_t>(tail[7]) << 56;
      [[fallthrough]];
    case 7:
      k1 ^= static_cast<uint64_t>(tail[6]) << 48;
      [[fallthrough]];
    case 6:
      k1 ^= static_cast<uint64_t>(tail[5]) << 40;
      [[fallthrough]];
    case 5:
      k1 ^= static_cast<uint64_t>(tail[4]) << 32;
      [[fallthrough]];
    case 4:
      k1 ^= static_cast<uint64_t>(tail[3]) << 24;
      [[fallthrough]];
    case 3:
      k1 ^= static_cast<uint64_t>(tail[2]) << 16;
      [[fallthrough]];
    case 2:
      k1 ^= static_cast<uint64_t>(tail[1]) << 8;
      [[fallthrough]];
    case 1:
      k1 ^= static_cast<uint64_t>(tail[0]);
      k1 *= c1;
      k1 = Rotl64(k1, 31);
      k1 *= c2;
      h1 ^= k1;
  }

  h1 ^= static_cast<uint64_t>(len);
  h2 ^= static_cast<uint64_t>(len);
  h1 += h2;
  h2 += h1;
  h1 = Fmix64(h1);
  h2 = Fmix64(h2);
  h1 += h2;
  h2 += h1;

  *out_lo = h1;
  *out_hi = h2;
}

uint32_t ParseDaosEcDataCells(const std::string& ec_oclass) {
  std::string up = ToUpperAscii(ec_oclass);
  if (up.rfind("OC_", 0) == 0) {
    up.erase(0, 3);
  }
  if (up.rfind("EC_", 0) != 0) {
    return 0;
  }
  size_t p_pos = up.find('P', 3);
  if (p_pos == std::string::npos || p_pos == 3) {
    return 0;
  }
  uint32_t k = 0;
  auto res = std::from_chars(up.data() + 3, up.data() + p_pos, k);
  if (res.ec != std::errc() || res.ptr != up.data() + p_pos) {
    return 0;
  }
  return k;
}

uint32_t ParseDaosEcParityCells(const std::string& ec_oclass) {
  std::string up = ToUpperAscii(ec_oclass);
  if (up.rfind("OC_", 0) == 0) {
    up.erase(0, 3);
  }
  if (up.rfind("EC_", 0) != 0) {
    return 0;
  }
  size_t p_pos = up.find('P', 3);
  if (p_pos == std::string::npos || p_pos + 1 >= up.size()) {
    return 0;
  }
  const std::string_view tail = std::string_view(up).substr(p_pos + 1);
  const size_t g = tail.find('G');
  if (g != std::string_view::npos && !IsDaosGroupCount(tail.substr(g + 1))) {
    return 0;
  }
  uint32_t parity = 0;
  return ParseUintSv(tail.substr(0, g), &parity) ? parity : 0;
}

uint32_t ParseDaosRpReplicas(const std::string& rp_oclass) {
  std::string up = ToUpperAscii(rp_oclass);
  if (up.rfind("OC_", 0) == 0) {
    up.erase(0, 3);
  }
  const std::string_view name = up;
  if (name.rfind("S", 0) == 0) return IsDaosGroupCount(name.substr(1)) ? 1 : 0;
  if (name == "RP_XSF") return 2;
  if (name.rfind("RP_", 0) != 0) return 0;
  const size_t g = name.find('G', 3);
  if (g == std::string_view::npos || !IsDaosGroupCount(name.substr(g + 1))) {
    return 0;
  }
  uint32_t replicas = 0;
  return ParseUintSv(name.substr(3, g - 3), &replicas) ? replicas : 0;
}

uint64_t EstimateDaosLogicalFreeBytes(const DaosPoolSpaceInfo& space,
                                      const DaosOptions& opts,
                                      uint64_t fs_block_size) {
  const bool has_ec = HasConcreteDaosEcOclass(opts.ec_oclass);
  const uint32_t k = has_ec ? ParseDaosEcDataCells(opts.ec_oclass) : 0;
  const uint32_t p = has_ec ? ParseDaosEcParityCells(opts.ec_oclass) : 0;
  const uint32_t rp = ParseDaosRpReplicas(opts.rp_oclass);
  const uint64_t raw_free =
      space.nvme_total_bytes > 0 ? space.nvme_free_bytes : space.scm_free_bytes;

  uint64_t data_free = 0;
  if (k > 0 && p > 0) {
    data_free = MulDivU64(raw_free, k, static_cast<uint64_t>(k) + p);
  } else if (rp > 0) {
    data_free = raw_free / rp;
  } else {
    data_free = raw_free / (1ULL + std::max<uint32_t>(1U, opts.rd_fac));
  }

  // Reserve 5% SCM emergency cushion; each VOS block record uses ~600 B SCM.
  const uint64_t scm_reserve = space.scm_total_bytes / 20ULL;
  const uint64_t usable_scm = space.scm_free_bytes > scm_reserve
                                  ? (space.scm_free_bytes - scm_reserve)
                                  : 0ULL;
  const uint64_t est_blocks = usable_scm / 600ULL;
  const uint64_t eff_blk = fs_block_size > 0 ? fs_block_size : 4194304ULL;
  const uint64_t est_avg_blk = std::clamp<uint64_t>(
      eff_blk, kDaosSmallBucketThresholdBytes, kDaosEcThresholdBytes);
  const uint64_t scm_logical_cap =
      (est_blocks > std::numeric_limits<uint64_t>::max() / est_avg_blk)
          ? std::numeric_limits<uint64_t>::max()
          : (est_blocks * est_avg_blk);
  return std::min(data_free, scm_logical_cap);
}

ParsedDingoBlockKey ParseDingoBlockKey(std::string_view key,
                                       uint64_t fallback_size) {
  const size_t slash = key.rfind('/');
  std::string_view base =
      (slash == std::string_view::npos) ? key : key.substr(slash + 1);
  const size_t u2 = base.rfind('_');
  if (u2 != std::string_view::npos && u2 > 0) {
    std::string_view head = base.substr(0, u2);
    const size_t u1 = head.rfind('_');
    if (u1 != std::string_view::npos && u1 > 0 && head.find('_') == u1) {
      uint64_t slice_id = 0;
      uint32_t block_index = 0;
      uint32_t block_size = 0;
      if (ParseUintSv(head.substr(0, u1), &slice_id) &&
          ParseUintSv(head.substr(u1 + 1), &block_index) &&
          ParseUintSv(base.substr(u2 + 1), &block_size)) {
        uint64_t packed = 0;
        if (slice_id <= kDaosMaxInlineSliceId &&
            block_index <= kDaosMaxInlineBlockIndex) {
          packed =
              (slice_id << kDaosInlineBlockIndexBits) |
              (static_cast<uint64_t>(block_index) & kDaosMaxInlineBlockIndex);
        } else {
          uint64_t h1 = 0, h2 = 0;
          DaosMurmurHash3_128(base.data(), base.size(), 0x5536344bULL, &h1,
                              &h2);
          packed = (1ULL << 63) | h1;
        }
        return ParsedDingoBlockKey{slice_id, packed, block_size, true,
                                   (packed >> 63) != 0};
      }
    }
  }

  uint64_t h1 = 0, h2 = 0;
  DaosMurmurHash3_128(key.data(), key.size(), 0x5536344bULL, &h1, &h2);
  const uint64_t packed = (1ULL << 63) | h1;
  const uint32_t sz = static_cast<uint32_t>(
      std::min<uint64_t>(fallback_size, std::numeric_limits<uint32_t>::max()));
  return ParsedDingoBlockKey{0, packed, sz, false, true};
}

DaosKeyRoute RouteDaosBlockKey(std::string_view key, uint64_t fallback_size,
                               const DaosOptions& opts) {
  const ParsedDingoBlockKey parsed = ParseDingoBlockKey(key, fallback_size);
  const uint32_t nshards =
      opts.obj_shards > 0 ? opts.obj_shards : kDefaultDaosObjShards;
  DaosKeyRoute route;
  route.block_size = parsed.block_size;
  route.has_intrinsic_size = parsed.has_intrinsic_size;
  if (parsed.has_intrinsic_size &&
      parsed.block_size < kDaosSmallBucketThresholdBytes) {
    const uint32_t nbuckets =
        opts.dkey_buckets > 0 ? opts.dkey_buckets : kDefaultDaosDkeyBuckets;
    const uint64_t total_buckets = static_cast<uint64_t>(nshards) * nbuckets;
    route.is_bucketed = true;
    route.shard_index = parsed.slice_id % nshards;
    route.bucket_index = (parsed.slice_id / nshards) % nbuckets;
    route.wave = (parsed.slice_id / total_buckets) / kDaosSmallBucketWaveDepth;
    route.dkey_u64 = kDaosBucketDkeyFlag |
                     ((route.wave & 0x7FFFFFFFFFFFULL) << 16) |
                     (route.bucket_index & 0xFFFFULL);
    route.akey_u64 = parsed.akey_u64;
    return route;
  }

  uint64_t h1, h2;
  DaosMurmurHash3_128(&parsed.akey_u64, sizeof(parsed.akey_u64), 0x53485244ULL,
                      &h1, &h2);
  route.shard_index =
      IsPowerOfTwoU32(nshards) ? h1 & (nshards - 1) : h1 % nshards;
  route.use_ec = HasConcreteDaosEcOclass(opts.ec_oclass) &&
                 opts.full_stripe_bytes > 0 &&
                 (!parsed.has_intrinsic_size ||
                  parsed.block_size >= opts.full_stripe_bytes);
  if (route.use_ec) {
    // _ec has no buckets, so bit 63 separates inline and hashed dkeys.
    route.dkey_u64 = parsed.akey_u64;
    route.akey_u64 = kDaosIndepDataAkeyU64;
    route.can_punch_dkey = true;
  } else {
    // _rp reserves bit 63 for buckets. Independent keys can share a dkey
    // across domains, so deletes must target the individual akey.
    route.dkey_u64 = parsed.akey_u64 & ~kDaosBucketDkeyFlag;
    route.akey_u64 =
        parsed.is_hashed ? kDaosIndepHashedDataAkeyU64 : kDaosIndepDataAkeyU64;
    route.can_punch_dkey = false;
  }
  return route;
}

bool NormalizeAndValidateDaosLayout(DaosOptions* opts, std::string* err) {
  if (opts == nullptr) return LayoutError(err, "DaosOptions is null");
  if (opts->EffectivePool().empty()) {
    return LayoutError(err, "DAOS pool is empty");
  }

  if (!ValidateDaosContainerBaseLabel(opts->container, err)) return false;

  if (opts->layout_version == 0) {
    opts->layout_version = kDaosLayoutVersion;
  } else if (opts->layout_version != kDaosLayoutVersion) {
    return LayoutError(err, "unsupported DAOS layout_version: " +
                                std::to_string(opts->layout_version));
  }

  std::string up_otype = ToUpperAscii(opts->otype);
  if (up_otype.empty() || up_otype == "MULTI_UINT64" ||
      up_otype == kDefaultDaosOtype) {
    opts->otype = kDefaultDaosOtype;
  } else if (up_otype == "MULTI_HASHED" || up_otype == "DAOS_OT_MULTI_HASHED") {
    opts->otype = "DAOS_OT_MULTI_HASHED";
  } else {
    return LayoutError(err, "unsupported DAOS otype: " + opts->otype);
  }

  if (opts->obj_shards == 0) opts->obj_shards = kDefaultDaosObjShards;
  if (!IsPowerOfTwoU32(opts->obj_shards) || opts->obj_shards > 65536) {
    return LayoutError(
        err, "DAOS obj_shards must be a power of 2 in [1, 65536], got " +
                 std::to_string(opts->obj_shards));
  }

  if (opts->dkey_buckets == 0) opts->dkey_buckets = kDefaultDaosDkeyBuckets;
  if (!IsPowerOfTwoU32(opts->dkey_buckets) || opts->dkey_buckets > 65536) {
    return LayoutError(
        err, "DAOS dkey_buckets must be a power of 2 in [1, 65536], got " +
                 std::to_string(opts->dkey_buckets));
  }

  if (opts->rp_oclass.empty()) {
    opts->rp_oclass = kDefaultDaosRpOclass;
  }
  for (auto* name : {&opts->rp_oclass, &opts->ec_oclass}) {
    *name = ToUpperAscii(*name);
    if (name->rfind("OC_", 0) == 0) name->erase(0, 3);
  }

  if (ParseDaosRpReplicas(opts->rp_oclass) == 0) {
    return LayoutError(err, "invalid DAOS rp_oclass: " + opts->rp_oclass);
  }

  if (opts->ec_cell_sz == 0) {
    opts->ec_cell_sz = kDefaultDaosEcCellSz;
  }
  if (opts->ec_cell_sz < 4096 || (opts->ec_cell_sz % 4096) != 0) {
    return LayoutError(
        err, "DAOS ec_cell_sz must be a multiple of 4096 (>= 4096), got " +
                 std::to_string(opts->ec_cell_sz));
  }

  if (IsDaosEcOclassNone(opts->ec_oclass)) {
    opts->ec_oclass = kDaosEcOclassNone;
    opts->full_stripe_bytes = 0;
  } else {
    if (opts->full_stripe_bytes == 0) {
      opts->full_stripe_bytes = kDaosEcThresholdBytes;
    }
    if (opts->full_stripe_bytes < kDaosSmallBucketThresholdBytes) {
      return LayoutError(
          err, "DAOS full_stripe_bytes is below the small bucket threshold");
    }
    if (IsDaosEcOclassAuto(opts->ec_oclass)) {
      opts->ec_oclass = kDaosEcOclassAuto;
    } else {
      const uint32_t k = ParseDaosEcDataCells(opts->ec_oclass);
      if (k == 0 || ParseDaosEcParityCells(opts->ec_oclass) == 0) {
        return LayoutError(err, "invalid DAOS ec_oclass: " + opts->ec_oclass);
      }
      if (static_cast<uint64_t>(k) * opts->ec_cell_sz >
          opts->full_stripe_bytes) {
        return LayoutError(
            err, "DAOS full_stripe_bytes is smaller than one EC stripe");
      }
    }
  }

  if (opts->rd_lvl == 0) {
    opts->rd_lvl = kDefaultDaosRdLvl;
  }
  if (opts->rd_fac > 4) {
    return LayoutError(err, "DAOS rd_fac must be in [0, 4], got " +
                                std::to_string(opts->rd_fac));
  }

  if (opts->rd_fac_set && !IsDaosEcOclassAuto(opts->ec_oclass)) {
    DaosContainerRdFac rf;
    if (!ResolveDaosContainerRdFac(*opts, &rf, err)) return false;
  }

  opts->csum = opts->csum.empty() ? kDefaultDaosCsum : ToLowerAscii(opts->csum);
  if (opts->csum != "off" && opts->csum != "crc16" && opts->csum != "crc32" &&
      opts->csum != "crc64" && opts->csum != "adler32") {
    return LayoutError(
        err,
        "unsupported DAOS csum (expected crc32/crc64/crc16/adler32/off): " +
            opts->csum);
  }
  if (opts->csum == "off") {
    opts->csum_server_verify = false;
  }
  if (opts->csum_chunk_size == 0) {
    opts->csum_chunk_size = kDefaultDaosCsumChunkSize;
  }
  return true;
}

std::string SerializeDaosLayoutAttr(const DaosOptions& opts,
                                    std::string_view role,
                                    std::string_view peer_uuid) {
  auto layout = LayoutFields(opts);
  layout["fs_name"] = opts.fs_name;
  layout["role"] = role;
  layout["peer_uuid"] = peer_uuid;
  return layout.dump();
}

bool VerifyDaosLayoutAttrJson(const std::string& json,
                              const DaosOptions& expected, std::string* err,
                              std::string_view expected_role,
                              std::string_view expected_peer_uuid,
                              std::string* out_peer_uuid) {
  const auto layout = nlohmann::json::parse(json, nullptr, false);
  if (!layout.is_object()) {
    return LayoutError(err, "invalid DAOS layout JSON object");
  }
  const auto fields = LayoutFields(expected);
  for (const auto& [key, value] : fields.items()) {
    const auto it = layout.find(key);
    if (it == layout.end() || it->type() != value.type() || *it != value) {
      return LayoutError(err, "DAOS layout mismatch for " + key);
    }
  }
  const auto role = layout.find("role");
  const auto peer = layout.find("peer_uuid");
  if (role == layout.end() || !role->is_string() ||
      (!expected_role.empty() &&
       role->get_ref<const std::string&>() != expected_role)) {
    return LayoutError(err, "DAOS layout mismatch for role");
  }
  if (peer == layout.end() || !peer->is_string() ||
      (!expected_peer_uuid.empty() &&
       peer->get_ref<const std::string&>() != expected_peer_uuid)) {
    return LayoutError(err, "DAOS layout mismatch for peer_uuid");
  }
  if (out_peer_uuid != nullptr) {
    *out_peer_uuid = peer->get_ref<const std::string&>();
  }
  return true;
}

}  // namespace blockaccess
}  // namespace dingofs
