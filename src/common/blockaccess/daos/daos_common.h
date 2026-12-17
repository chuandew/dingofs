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

#ifndef DINGOFS_COMMON_BLOCK_ACCESS_DAOS_COMMON_H_
#define DINGOFS_COMMON_BLOCK_ACCESS_DAOS_COMMON_H_

#include <gflags/gflags_declare.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dingofs {
namespace blockaccess {

inline constexpr uint32_t kDaosLayoutVersion = 2;
inline constexpr size_t kDaosSmallBucketThresholdBytes = 64 * 1024;
inline constexpr size_t kDaosEcThresholdBytes = 256 * 1024;
inline constexpr uint32_t kDaosSmallBucketWaveDepth = 1024;
inline constexpr uint32_t kDefaultDaosObjShards = 512;
inline constexpr uint32_t kDefaultDaosDkeyBuckets = 32;
inline constexpr char kDefaultDaosOtype[] = "DAOS_OT_MULTI_UINT64";
inline constexpr char kDefaultDaosRpOclass[] = "RP_2GX";
inline constexpr char kDaosEcOclassAuto[] = "AUTO";
inline constexpr char kDaosEcOclassNone[] = "NONE";
inline constexpr uint32_t kDefaultDaosEcCellSz = 65536;
inline constexpr uint32_t kDefaultDaosRdFac = 1;
inline constexpr uint32_t kDefaultDaosRdLvl = 2;  // DAOS_PROP_CO_REDUN_NODE
inline constexpr char kDefaultDaosCsum[] = "off";
inline constexpr uint32_t kDefaultDaosCsumChunkSize = 32768;
inline constexpr bool kDefaultDaosCsumServerVerify = false;
inline constexpr size_t kDaosMaxLabelLen = 127;
inline constexpr uint64_t kDaosBucketDkeyFlag = 1ULL << 63;
inline constexpr uint32_t kDaosInlineBlockIndexBits = 14;
inline constexpr uint32_t kDaosInlineSliceIdBits =
    63 - kDaosInlineBlockIndexBits;
inline constexpr uint32_t kDaosMaxInlineBlockIndex =
    (1U << kDaosInlineBlockIndexBits) - 1;
inline constexpr uint64_t kDaosMaxInlineSliceId =
    (1ULL << kDaosInlineSliceIdBits) - 1;
static_assert(kDaosInlineBlockIndexBits + kDaosInlineSliceIdBits == 63);
inline constexpr uint64_t kDaosIndepDataAkeyU64 = 1ULL;
inline constexpr uint64_t kDaosIndepHashedDataAkeyU64 = 2ULL;
inline constexpr uint64_t kDaosMinRxmBufferSize = 32768;
inline constexpr int kDaosAutoMinEventQueues = 4;
inline constexpr int kDaosAutoMaxEventQueues = 16;
inline constexpr char kDaosContRoleRp[] = "rp";
inline constexpr char kDaosContRoleEc[] = "ec";
static_assert(kDaosSmallBucketThresholdBytes > 0 &&
              kDaosSmallBucketThresholdBytes < kDaosEcThresholdBytes);

inline constexpr uint64_t kDaosReclaimGenExempt =
    std::numeric_limits<uint64_t>::max();

struct alignas(64) DaosQueueReclaimWatermark {
  std::atomic<uint64_t> safe_gen{0};
};

template <typename OpNode>
inline uint64_t ComputeQueueDaosReclaimSafeGen(uint64_t local_shard_gen,
                                               int inflight,
                                               bool* has_older_gen_active,
                                               const OpNode* active_head) {
  if (inflight <= 0 || !active_head) {
    if (has_older_gen_active) *has_older_gen_active = false;
    return local_shard_gen;
  }
  if (!has_older_gen_active || !*has_older_gen_active) return local_shard_gen;

  // Rearm can move an older operation behind a newer one during drain.
  uint64_t min_active = local_shard_gen;
  for (const OpNode* p = active_head; p; p = p->active_next) {
    if (p->seen_gen > 0) min_active = std::min(min_active, p->seen_gen);
  }
  if (min_active == local_shard_gen) *has_older_gen_active = false;
  return min_active;
}

template <typename QueuePtrRange>
inline uint64_t ComputeDaosMinSafeReclaimGen(const QueuePtrRange& queues) {
  uint64_t min_gen = kDaosReclaimGenExempt;
  for (const auto& q : queues) {
    min_gen = std::min(
        min_gen, q->reclaim_watermark.safe_gen.load(std::memory_order_acquire));
  }
  return min_gen;
}

template <typename SnapshotPtr>
inline std::vector<SnapshotPtr> PopReclaimableDaosSnapshots(
    std::vector<SnapshotPtr>* retired, uint64_t min_safe_gen) {
  std::vector<SnapshotPtr> ready;
  if (!retired || retired->empty() || min_safe_gen == 0) return ready;

  auto keep = retired->begin();
  for (auto it = retired->begin(); it != retired->end(); ++it) {
    if (!*it || (*it)->gen < min_safe_gen) {
      ready.push_back(std::move(*it));
    } else {
      if (keep != it) *keep = std::move(*it);
      ++keep;
    }
  }
  retired->erase(keep, retired->end());
  return ready;
}

// Pool and container accept either UUID strings or labels. When pool_uuid /
// container_uuid are populated by MDS CreateFs, EffectivePool() /
// EffectiveContainer() prefer UUIDs so administrative label renames or ABA
// container re-creations never break or silently corrupt mounted clients.
struct DaosOptions {
  std::string pool;
  std::string pool_uuid;
  std::string container;
  std::string container_uuid;
  std::string rp_container_uuid;  // Resolved from the peer layout attribute.
  std::string sys;
  std::string oclass;  // standalone benchmark single-oclass override

  // Production DingoFS filesystem layout mode (enabled by default so every
  // caller fails closed unless raw benchmark mode explicitly opts out via
  // use_fs_layout = false in block_access_bench). When true, DaosAccesser
  // requires fs_id > 0, ignores all layout gflags, and strictly uses the
  // per-FS addressing fields below.
  bool use_fs_layout{true};
  bool verify_container_layout{true};
  bool low_power_poll{false};  // true for background GC workers

  uint32_t fs_id{0};
  std::string fs_name;
  bool exclusive_container{true};
  uint32_t layout_version{kDaosLayoutVersion};
  std::string otype{kDefaultDaosOtype};
  uint32_t obj_shards{kDefaultDaosObjShards};
  uint32_t dkey_buckets{kDefaultDaosDkeyBuckets};
  std::string rp_oclass{kDefaultDaosRpOclass};
  std::string ec_oclass{kDaosEcOclassAuto};
  uint32_t ec_cell_sz{kDefaultDaosEcCellSz};
  uint32_t full_stripe_bytes{static_cast<uint32_t>(kDaosEcThresholdBytes)};

  // Container properties for exclusive container creation & audit
  uint32_t rd_fac{kDefaultDaosRdFac};
  bool rd_fac_set{false};
  uint32_t rd_lvl{kDefaultDaosRdLvl};
  std::string csum{kDefaultDaosCsum};
  uint32_t csum_chunk_size{kDefaultDaosCsumChunkSize};
  bool csum_server_verify{kDefaultDaosCsumServerVerify};

  std::string EffectivePool() const {
    return !pool_uuid.empty() ? pool_uuid : pool;
  }

  std::string EffectiveContainer() const {
    return !container_uuid.empty() ? container_uuid : container;
  }
};

bool IsDaosRxmBufferSizeAdequate(const char* env_value,
                                 uint64_t min_bytes = kDaosMinRxmBufferSize);
bool IsDaosMrcEnabled(const char* env_value);
bool IsDaosMrCacheMonitorOptimal(const char* env_value);
int ResolveDaosEventQueueCount(int requested, size_t available_cpus);
int ResolveDaosContextCount(int requested, size_t available_cpus);
std::vector<int> GetAllowedCpus();
// Optionally append the remaining SMT siblings after the physical cores.
std::vector<int> GetPhysicalAllowedCpus(bool include_siblings = false);

bool IsDaosEcOclassAuto(std::string_view ec_oclass);
bool IsDaosEcOclassNone(std::string_view ec_oclass);
bool HasConcreteDaosEcOclass(std::string_view ec_oclass);
std::string DaosRpContainerLabel(std::string_view base);
std::string DaosEcContainerLabel(std::string_view base);
bool ValidateDaosContainerBaseLabel(std::string_view base, std::string* err);

struct DaosContainerRdFac {
  uint32_t rp_rd_fac{0};
  uint32_t ec_rd_fac{0};
};
bool ResolveDaosContainerRdFac(const DaosOptions& opts, DaosContainerRdFac* out,
                               std::string* err);

struct DaosPoolSpaceInfo {
  uint64_t scm_total_bytes{0};
  uint64_t scm_free_bytes{0};
  uint64_t nvme_total_bytes{0};
  uint64_t nvme_free_bytes{0};
  uint32_t total_targets{0};
  uint32_t disabled_targets{0};
  bool rebuild_busy{false};
  int32_t rebuild_status{0};
};

// Container User Attribute keys written by CreateFs and checked by MountFs/GC.
inline constexpr char kDaosContModeAttrName[] = "dingofs.container.mode";
inline constexpr char kDaosContModeExclusive[] = "exclusive";
inline constexpr char kDaosContModeShared[] = "shared";

std::string DaosFsLayoutAttrName(uint32_t fs_id);

// Parse EC data cell count k and parity cell count p from "EC_<k>P<p>G..."
// (returns 0 if not EC).
uint32_t ParseDaosEcDataCells(const std::string& ec_oclass);
uint32_t ParseDaosEcParityCells(const std::string& ec_oclass);

// Parse replica count r from "RP_<r>G..." or "S*" (returns 1 for S*, r for
// RP_<r>G..., 0 if unrecognized).
uint32_t ParseDaosRpReplicas(const std::string& rp_oclass);

// Estimate logical available bytes from DAOS SCM + NVMe pool space, factoring
// EC/RP redundancy efficiency and a 5% SCM emergency watermark reserve.
uint64_t EstimateDaosLogicalFreeBytes(const DaosPoolSpaceInfo& space,
                                      const DaosOptions& opts,
                                      uint64_t fs_block_size);

// 128-bit MurmurHash3 used for deterministic shard & dkey-bucket routing.
void DaosMurmurHash3_128(const void* data, size_t len, uint64_t seed,
                         uint64_t* out_lo, uint64_t* out_hi);

// Parsed DingoFS StoreKey ("blocks/<d1>/<d2>/<id>_<idx>_<sz>" or
// "<id>_<idx>_<sz>"). Domain-separated 64-bit integer akey:
// - Bit 63 == 0: inline [0][49-bit slice_id][14-bit block_index], strictly
//   injective for slice_id < 2^49 and block_index < 2^14;
// - Bit 63 == 1: hashed key for overflow slice_id/index or non-BlockKey keys
//   (e.g. TensorKey), guaranteed disjoint from all inline BlockKeys.
struct ParsedDingoBlockKey {
  uint64_t slice_id{0};
  uint64_t akey_u64{0};
  uint32_t block_size{0};
  bool has_intrinsic_size{false};
  bool is_hashed{false};
};

ParsedDingoBlockKey ParseDingoBlockKey(std::string_view key,
                                       uint64_t fallback_size = 0);

struct DaosKeyRoute {
  bool is_bucketed{false};
  uint64_t wave{0};
  size_t shard_index{0};
  size_t bucket_index{0};
  uint64_t dkey_u64{0};
  uint64_t akey_u64{0};
  bool use_ec{false};
  bool can_punch_dkey{false};
  uint32_t block_size{0};
  bool has_intrinsic_size{false};
};

// Deterministic (OID shard, dkey bucket, 64-bit akey, RP/EC table) routing for
// DingoFS filesystem layout mode (opts must already be normalized).
DaosKeyRoute RouteDaosBlockKey(std::string_view key, uint64_t fallback_size,
                               const DaosOptions& opts);

inline bool ShouldPunchDaosDkey(bool use_fs_layout, bool is_integer_keys,
                                bool has_ec_table, const DaosKeyRoute& route) {
  if (route.is_bucketed) return false;
  if (!use_fs_layout || !is_integer_keys) return true;
  return has_ec_table && route.use_ec && route.can_punch_dkey;
}

// Fill defaults and validate power-of-two shards/buckets, otype, and stripe
// parameters. Returns true if valid, false with human-readable *err otherwise.
bool NormalizeAndValidateDaosLayout(DaosOptions* opts, std::string* err);

// Serialize / verify dingofs.fs.<fs_id>.layout User Attribute JSON.
std::string SerializeDaosLayoutAttr(const DaosOptions& opts,
                                    std::string_view role = "",
                                    std::string_view peer_uuid = "");
bool VerifyDaosLayoutAttrJson(const std::string& json,
                              const DaosOptions& expected, std::string* err,
                              std::string_view expected_role = "",
                              std::string_view expected_peer_uuid = "",
                              std::string* out_peer_uuid = nullptr);

// Runtime / standalone benchmark tuning flags.
DECLARE_string(daos_mode);
DECLARE_int32(daos_event_queues);
DECLARE_uint64(daos_array_chunk_size);
DECLARE_bool(daos_put_truncate);
DECLARE_uint32(daos_obj_shards);
DECLARE_bool(daos_poll_busy);
DECLARE_uint32(daos_idle_spin_us);
DECLARE_bool(daos_pin_pollers);
DECLARE_bool(daos_profile);
DECLARE_string(daos_dkey_mode);
DECLARE_uint32(daos_dkey_buckets);
DECLARE_string(daos_iod_type);
DECLARE_uint64(daos_dkey_slice_bytes);
DECLARE_string(daos_otype);
DECLARE_string(daos_akey_encoding);
DECLARE_bool(daos_inline_submit);
DECLARE_int32(daos_max_inflight_per_eq);

}  // namespace blockaccess
}  // namespace dingofs

#endif  // DINGOFS_COMMON_BLOCK_ACCESS_DAOS_COMMON_H_
