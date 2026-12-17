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

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <list>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "common/block/block_key.h"
#include "common/block/tensor_key.h"
#include "common/blockaccess/bench/block_access_bench.h"
#include "common/blockaccess/block_accesser.h"
#include "common/blockaccess/daos/daos_accesser.h"
#include "common/blockaccess/daos/daos_common.h"

namespace dingofs {
namespace blockaccess {
namespace unit_test {

namespace {

struct ScopedDaosSubmitFlags {
  bool orig_fake = FLAGS_use_fake_block_access;
  bool orig_inline = FLAGS_daos_inline_submit;
  ~ScopedDaosSubmitFlags() {
    FLAGS_use_fake_block_access = orig_fake;
    FLAGS_daos_inline_submit = orig_inline;
  }
};

}  // namespace

TEST(DaosLayoutTest, NormalizesDefaultsAndComputesFullStripeBytes) {
  DaosOptions opts;
  opts.pool = "tank";
  opts.layout_version = 0;
  opts.otype.clear();
  opts.obj_shards = 0;
  opts.dkey_buckets = 0;
  opts.rp_oclass.clear();
  opts.ec_oclass.clear();
  opts.ec_cell_sz = 0;
  opts.full_stripe_bytes = 0;
  opts.rd_lvl = 0;
  opts.csum.clear();
  opts.csum_chunk_size = 0;

  std::string err;
  ASSERT_TRUE(NormalizeAndValidateDaosLayout(&opts, &err)) << err;
  EXPECT_EQ(opts.layout_version, 2u);
  EXPECT_EQ(opts.otype, "DAOS_OT_MULTI_UINT64");
  EXPECT_EQ(opts.obj_shards, 512u);
  EXPECT_EQ(opts.dkey_buckets, 32u);
  EXPECT_EQ(opts.rp_oclass, "RP_2GX");
  EXPECT_EQ(opts.ec_oclass, "AUTO");
  EXPECT_EQ(opts.ec_cell_sz, 65536u);
  EXPECT_EQ(opts.full_stripe_bytes, 262144u);
  EXPECT_EQ(opts.rd_lvl, 2u);
  EXPECT_EQ(opts.rd_fac, 1u);
  EXPECT_FALSE(opts.rd_fac_set);
  EXPECT_FALSE(opts.csum_server_verify);
  EXPECT_EQ(opts.csum, "off");
  EXPECT_EQ(opts.csum_chunk_size, 32768u);

  // Custom EC_4P2G1 + 64 KiB cell size -> 256 KiB full stripe.
  DaosOptions ec4;
  ec4.pool = "tank";
  ec4.otype = "multi_hashed";
  ec4.rp_oclass = "oc_rp_3g1";
  ec4.ec_oclass = "oc_ec_4p2g1";
  ec4.ec_cell_sz = 65536;
  ec4.full_stripe_bytes = 0;
  ec4.rd_fac_set = true;
  ec4.rd_fac = 0;  // RF:0 is valid
  ec4.csum = "OFF";
  ec4.csum_server_verify = true;
  ASSERT_TRUE(NormalizeAndValidateDaosLayout(&ec4, &err)) << err;
  EXPECT_EQ(ec4.otype, "DAOS_OT_MULTI_HASHED");
  EXPECT_EQ(ec4.rp_oclass, "RP_3G1");
  EXPECT_EQ(ec4.ec_oclass, "EC_4P2G1");
  EXPECT_EQ(ec4.full_stripe_bytes, 4u * 65536u);
  EXPECT_EQ(ec4.rd_fac, 0u);
  EXPECT_EQ(ec4.csum, "off");
  EXPECT_FALSE(ec4.csum_server_verify);

  for (const char* alias : {"none", "oFf"}) {
    DaosOptions no_ec;
    no_ec.pool = "tank";
    no_ec.ec_oclass = alias;
    for (int pass = 0; pass < 2; ++pass) {
      ASSERT_TRUE(NormalizeAndValidateDaosLayout(&no_ec, &err)) << err;
      EXPECT_EQ(no_ec.ec_oclass, "NONE");
      EXPECT_EQ(no_ec.full_stripe_bytes, 0u);
    }
  }
}

TEST(DaosLayoutTest, RejectsInvalidAddressingAndContainerParameters) {
  std::string err;
  EXPECT_FALSE(NormalizeAndValidateDaosLayout(nullptr, &err));

  {
    DaosOptions opts;  // empty pool
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  {
    DaosOptions opts;
    opts.pool = "tank";
    opts.obj_shards = 1000;  // not power of 2
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  {
    DaosOptions opts;
    opts.pool = "tank";
    opts.obj_shards = 131072;  // > 65536
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  {
    DaosOptions opts;
    opts.pool = "tank";
    opts.dkey_buckets = 12;  // not power of 2
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  {
    DaosOptions opts;
    opts.pool = "tank";
    opts.otype = "DAOS_OT_ARRAY_BYTE";
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  {
    DaosOptions opts;
    opts.pool = "tank";
    opts.ec_cell_sz = 6000;  // not multiple of 4096
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  {
    DaosOptions opts;
    opts.pool = "tank";
    opts.ec_oclass = "RP_2G1";  // replica class placed in ec_oclass
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  {
    DaosOptions opts;
    opts.pool = "tank";
    opts.rd_fac = 5;  // > 4
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  {
    DaosOptions opts;
    opts.pool = "tank";
    opts.csum = "sha256";
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  DaosOptions opts;
  opts.pool = "tank";
  for (const char* invalid_class :
       {"EC_4P2GX", "UNKNOWN", "RP_2Gjunk", "S1junk"}) {
    opts.rp_oclass = invalid_class;
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  opts.rp_oclass = "RP_2GX";
  for (const char* invalid_class : {"EC_4P0GX", "EC_4P2Gjunk"}) {
    opts.ec_oclass = invalid_class;
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  }
  opts.ec_oclass = "EC_4P2GX";
  opts.ec_cell_sz = 128 * 1024;
  EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  opts.ec_cell_sz = 4096;
  opts.full_stripe_bytes = 65535;
  EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  opts.ec_oclass = "auto";
  EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  opts.full_stripe_bytes = 65536;
  EXPECT_TRUE(NormalizeAndValidateDaosLayout(&opts, &err)) << err;

  EXPECT_EQ(DaosRpContainerLabel("fs"), "fs_rp");
  EXPECT_EQ(DaosEcContainerLabel("fs"), "fs_ec");
  EXPECT_TRUE(ValidateDaosContainerBaseLabel("", &err));
  EXPECT_TRUE(ValidateDaosContainerBaseLabel(std::string(124, 'a'), &err));
  for (const std::string& label :
       std::vector<std::string>{"fs_rp", "fs_Ec", std::string(125, 'a')}) {
    opts.container = label;
    EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err)) << label;
  }
}

TEST(DaosLayoutTest, DerivesContainerRedundancyFromClassesAndExplicitOverride) {
  DaosOptions opts;
  opts.pool = "tank";
  DaosContainerRdFac rf;
  std::string err;
  auto expect_rf = [&](const char* ec_class, uint32_t rp, uint32_t ec) {
    opts.ec_oclass = ec_class;
    ASSERT_TRUE(ResolveDaosContainerRdFac(opts, &rf, &err)) << err;
    EXPECT_EQ(rf.rp_rd_fac, rp);
    EXPECT_EQ(rf.ec_rd_fac, ec);
  };
  expect_rf("EC_4P2GX", 1, 2);
  expect_rf("EC_2P1GX", 1, 1);
  expect_rf("none", 1, 0);
  opts.rd_fac_set = true;
  opts.rd_fac = 2;
  expect_rf("EC_4P2GX", 1, 2);
  expect_rf("auto", 1, 0);
  opts.ec_oclass = "EC_2P1GX";
  EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  EXPECT_EQ(err, "DAOS rd_fac exceeds ec_oclass parity");
  opts.ec_oclass = "NONE";
  EXPECT_FALSE(NormalizeAndValidateDaosLayout(&opts, &err));
  EXPECT_EQ(err, "DAOS rd_fac exceeds rp_oclass tolerance");
  opts.rd_fac = 0;
  expect_rf("EC_4P2GX", 0, 0);
  expect_rf("OFF", 0, 0);
}

TEST(DaosLayoutTest, SerializesAndVerifiesContainerAttrDetectingAnyDrift) {
  DaosOptions base;
  base.pool = "tank";
  base.fs_id = 101;
  base.fs_name = "prod_\"quoted\"\\fs";
  std::string err;
  ASSERT_TRUE(NormalizeAndValidateDaosLayout(&base, &err)) << err;

  EXPECT_EQ(DaosFsLayoutAttrName(101), "dingofs.fs.101.layout");
  const std::string json = SerializeDaosLayoutAttr(base);
  EXPECT_TRUE(VerifyDaosLayoutAttrJson(json, base, &err)) << err;

  // Every single layout field drift must be caught at mount time.
  auto expect_drift = [&](auto mutator) {
    DaosOptions drifted = base;
    mutator(&drifted);
    std::string verr;
    EXPECT_FALSE(VerifyDaosLayoutAttrJson(json, drifted, &verr));
    EXPECT_FALSE(verr.empty());
  };

  expect_drift([](DaosOptions* o) { o->fs_id = 102; });
  expect_drift([](DaosOptions* o) { o->layout_version = 1; });
  expect_drift([](DaosOptions* o) { o->otype = "DAOS_OT_MULTI_HASHED"; });
  expect_drift([](DaosOptions* o) { o->obj_shards = 128; });
  expect_drift([](DaosOptions* o) { o->dkey_buckets = 128; });
  expect_drift([](DaosOptions* o) { o->rp_oclass = "RP_3G1"; });
  expect_drift([](DaosOptions* o) { o->ec_oclass = "EC_4P2G1"; });
  expect_drift([](DaosOptions* o) { o->ec_cell_sz = 131072; });
  expect_drift([](DaosOptions* o) { o->full_stripe_bytes = 524288; });

  const std::string rp_uuid = "aaaaaaaa-bbbb-cccc-dddd-000000000001";
  const std::string ec_uuid = "aaaaaaaa-bbbb-cccc-dddd-000000000002";
  const auto rp_json = SerializeDaosLayoutAttr(base, kDaosContRoleRp, ec_uuid);
  const auto ec_json = SerializeDaosLayoutAttr(base, kDaosContRoleEc, rp_uuid);
  std::string peer;
  ASSERT_TRUE(VerifyDaosLayoutAttrJson(rp_json, base, &err, "rp", "", &peer))
      << err;
  EXPECT_EQ(peer, ec_uuid);
  EXPECT_TRUE(VerifyDaosLayoutAttrJson(ec_json, base, &err, "ec", rp_uuid))
      << err;
  EXPECT_FALSE(VerifyDaosLayoutAttrJson(rp_json, base, &err, "ec", ec_uuid));
  EXPECT_FALSE(VerifyDaosLayoutAttrJson(ec_json, base, &err, "ec", ec_uuid));
  const auto layout = nlohmann::json::parse(rp_json);
  EXPECT_EQ(layout.at("fs_name"), base.fs_name);
  EXPECT_EQ(layout.at("small_bucket_bytes"), 65536);
  EXPECT_EQ(layout.at("bucket_wave_depth"), 1024);
  for (const char* field :
       {"small_bucket_bytes", "bucket_wave_depth", "role", "peer_uuid"}) {
    auto corrupt = layout;
    corrupt.erase(field);
    EXPECT_FALSE(VerifyDaosLayoutAttrJson(corrupt.dump(), base, &err)) << field;
    corrupt[field] = 1;
    EXPECT_FALSE(VerifyDaosLayoutAttrJson(corrupt.dump(), base, &err)) << field;
  }
  EXPECT_FALSE(VerifyDaosLayoutAttrJson("{broken_json", base, &err));
}

TEST(DaosAddressingTest, BitPacks64BitAkeyWithDomainSeparationAndZeroCollision) {
  // Standard prefixed and unprefixed BlockKeys produce identical packed akey.
  BlockKey bk(123456789ULL, 3U, 4194304U);
  const auto p_store = ParseDingoBlockKey(bk.StoreKey(), 0);
  const auto p_file = ParseDingoBlockKey(bk.Filename(), 0);
  const auto p_prefixed = ParseDingoBlockKey("myfs/" + bk.StoreKey(), 0);

  const uint64_t expected_akey =
      (123456789ULL << kDaosInlineBlockIndexBits) | 3ULL;
  EXPECT_EQ(p_store.akey_u64, expected_akey);
  EXPECT_EQ(p_file.akey_u64, expected_akey);
  EXPECT_EQ(p_prefixed.akey_u64, expected_akey);
  EXPECT_EQ(p_store.slice_id, 123456789ULL);
  EXPECT_EQ(p_store.block_size, 4194304u);
  EXPECT_TRUE(p_store.has_intrinsic_size);
  EXPECT_EQ(p_store.akey_u64 >> 63, 0u);  // Domain 0 (inline)

  // Regression: (slice_id=0, index=0) vs (slice_id=0, index=1) must NOT collide.
  const auto p00 = ParseDingoBlockKey("0_0_4096");
  const auto p01 = ParseDingoBlockKey("0_1_4096");
  const auto p10 = ParseDingoBlockKey("1_0_4096");
  EXPECT_EQ(p00.akey_u64, 0ULL);
  EXPECT_EQ(p01.akey_u64, 1ULL);
  EXPECT_EQ(p10.akey_u64, 1ULL << kDaosInlineBlockIndexBits);
  EXPECT_NE(p00.akey_u64, p01.akey_u64);

  const BlockKey max_key(kDaosMaxInlineSliceId, kDaosMaxInlineBlockIndex,
                         262144);
  const auto p_max = ParseDingoBlockKey(max_key.Filename());
  EXPECT_EQ(p_max.akey_u64, 0x7FFFFFFFFFFFFFFFULL);
  EXPECT_FALSE(p_max.is_hashed);
  EXPECT_TRUE(p_max.has_intrinsic_size);
  EXPECT_EQ(p_max.block_size, 262144u);

  // Overflow in either field hashes the key while preserving its metadata.
  const auto p_ovf = ParseDingoBlockKey(
      BlockKey(kDaosMaxInlineSliceId + 1, 0, 4194304).Filename());
  EXPECT_EQ(p_ovf.slice_id, kDaosMaxInlineSliceId + 1);
  EXPECT_EQ(p_ovf.akey_u64 >> 63, 1u);
  EXPECT_TRUE(p_ovf.is_hashed);
  EXPECT_TRUE(p_ovf.has_intrinsic_size);
  EXPECT_EQ(p_ovf.block_size, 4194304u);

  const auto p_index_ovf = ParseDingoBlockKey(
      BlockKey(123ULL, kDaosMaxInlineBlockIndex + 1, 262144).Filename());
  EXPECT_EQ(p_index_ovf.slice_id, 123ULL);
  EXPECT_EQ(p_index_ovf.akey_u64 >> 63, 1u);
  EXPECT_TRUE(p_index_ovf.is_hashed);
  EXPECT_TRUE(p_index_ovf.has_intrinsic_size);
  EXPECT_EQ(p_index_ovf.block_size, 262144u);

  // Non-BlockKey (TensorKey) uses Domain 1 (bit 63 == 1) and has_intrinsic_size=false.
  TensorKey tk("llama", 1, 0, "abcdef0123456789", "bfloat16");
  const auto p_tensor = ParseDingoBlockKey(tk.StoreKey(), 4194304);
  EXPECT_EQ(p_tensor.akey_u64 >> 63, 1u);
  EXPECT_FALSE(p_tensor.has_intrinsic_size);

  // Injectivity & in-slice monotonicity across 10,000 BlockKeys.
  std::unordered_set<uint64_t> seen;
  seen.reserve(10000);
  for (uint64_t sid = 1; sid <= 625; ++sid) {
    uint64_t prev = 0;
    for (uint32_t idx = 0; idx < 16; ++idx) {
      BlockKey k(sid, idx, 4194304);
      const auto parsed = ParseDingoBlockKey(k.StoreKey());
      EXPECT_TRUE(seen.insert(parsed.akey_u64).second);
      if (idx > 0) {
        EXPECT_GT(parsed.akey_u64, prev);
      }
      prev = parsed.akey_u64;
    }
  }
  EXPECT_EQ(seen.size(), 10000u);
}

TEST(DaosAddressingTest, DualRedundancyAndPutGetDeleteRoutingConsistency) {
  DaosOptions opts;
  opts.pool = "tank";
  opts.ec_oclass = "EC_4P2GX";
  std::string err;
  ASSERT_TRUE(NormalizeAndValidateDaosLayout(&opts, &err)) << err;

  auto expect_same_address = [](const DaosKeyRoute& a, const DaosKeyRoute& b) {
    EXPECT_EQ(a.is_bucketed, b.is_bucketed);
    EXPECT_EQ(a.use_ec, b.use_ec);
    EXPECT_EQ(a.can_punch_dkey, b.can_punch_dkey);
    EXPECT_EQ(a.wave, b.wave);
    EXPECT_EQ(a.shard_index, b.shard_index);
    EXPECT_EQ(a.bucket_index, b.bucket_index);
    EXPECT_EQ(a.dkey_u64, b.dkey_u64);
    EXPECT_EQ(a.akey_u64, b.akey_u64);
  };
  const uint64_t buckets = uint64_t{opts.obj_shards} * opts.dkey_buckets;
  const uint64_t wave_length = buckets * 1024;
  for (uint32_t size : {1, 4096, 32768, 65535}) {
    for (uint64_t slice : {wave_length - 1, wave_length, wave_length + 129}) {
      SCOPED_TRACE(::testing::Message()
                   << "size=" << size << " slice=" << slice);
      const auto key = BlockKey(slice, 3, size).StoreKey();
      const auto route = RouteDaosBlockKey(key, size, opts);
      EXPECT_TRUE(route.is_bucketed);
      EXPECT_FALSE(route.use_ec);
      EXPECT_FALSE(route.can_punch_dkey);
      EXPECT_EQ(route.shard_index, slice % opts.obj_shards);
      EXPECT_EQ(route.bucket_index,
                (slice / opts.obj_shards) % opts.dkey_buckets);
      EXPECT_EQ(route.wave, slice / wave_length);
      EXPECT_EQ(route.dkey_u64,
                (1ULL << 63) | (route.wave << 16) | route.bucket_index);
      EXPECT_EQ(route.akey_u64, (slice << kDaosInlineBlockIndexBits) | 3);
      expect_same_address(route, RouteDaosBlockKey(key, 0, opts));
    }
  }
  for (uint32_t size : {65536, 131072, 262143, 262144, 4194304}) {
    SCOPED_TRACE(size);
    const auto key = BlockKey(5002, 7, size).StoreKey();
    const auto route = RouteDaosBlockKey(key, 0, opts);
    EXPECT_FALSE(route.is_bucketed);
    EXPECT_EQ(route.use_ec, size >= 262144);
    EXPECT_EQ(route.can_punch_dkey, size >= 262144);
    EXPECT_EQ(route.dkey_u64, (5002ULL << kDaosInlineBlockIndexBits) | 7);
    EXPECT_EQ(route.akey_u64, 1u);
    EXPECT_EQ(route.bucket_index, 0u);
    EXPECT_EQ(route.wave, 0u);
    uint64_t lo, hi;
    DaosMurmurHash3_128(&route.dkey_u64, sizeof(uint64_t), 0x53485244ULL, &lo,
                        &hi);
    EXPECT_EQ(route.shard_index, lo % opts.obj_shards);
    expect_same_address(route, RouteDaosBlockKey(key, size, opts));
  }

  const auto tensor =
      TensorKey("model", 2, 0, "deadbeefcafe1234", "float16").StoreKey();
  for (const char* ec_class : {"EC_4P2GX", "NONE", "AUTO"}) {
    opts.ec_oclass = ec_class;
    ASSERT_TRUE(NormalizeAndValidateDaosLayout(&opts, &err)) << err;
    const auto lookup = RouteDaosBlockKey(tensor, 0, opts);
    EXPECT_FALSE(lookup.is_bucketed);
    EXPECT_EQ(lookup.use_ec, opts.ec_oclass == "EC_4P2GX");
    if (lookup.use_ec) {
      EXPECT_EQ(lookup.dkey_u64 >> 63, 1u);
      EXPECT_EQ(lookup.akey_u64, kDaosIndepDataAkeyU64);
      EXPECT_TRUE(lookup.can_punch_dkey);
    } else {
      EXPECT_EQ(lookup.dkey_u64 >> 63, 0u);
      EXPECT_EQ(lookup.akey_u64, kDaosIndepHashedDataAkeyU64);
      EXPECT_FALSE(lookup.can_punch_dkey);
    }
    for (uint64_t fallback : {4096, 4194304}) {
      expect_same_address(lookup, RouteDaosBlockKey(tensor, fallback, opts));
    }
  }
}

TEST(DaosAddressingTest, IndependentOverflowAndInlineKeysAreDisjoint) {
  // 105 is the first overflow offset whose low 63 bits route to the same
  // default shard with or without the domain bit.
  const auto hashed_key =
      BlockKey(kDaosMaxInlineSliceId + 105, 0, 262144).Filename();
  const uint64_t low63 =
      ParseDingoBlockKey(hashed_key).akey_u64 & ~kDaosBucketDkeyFlag;
  const auto packed_key = BlockKey(low63 >> kDaosInlineBlockIndexBits,
                                   low63 & kDaosMaxInlineBlockIndex, 262144)
                              .Filename();

  DaosOptions opts;
  opts.pool = "tank";
  std::string err;
  for (const char* ec_class : {"AUTO", "NONE", "EC_4P2GX"}) {
    SCOPED_TRACE(ec_class);
    opts.ec_oclass = ec_class;
    ASSERT_TRUE(NormalizeAndValidateDaosLayout(&opts, &err)) << err;
    const auto hashed = RouteDaosBlockKey(hashed_key, 0, opts);
    const auto packed = RouteDaosBlockKey(packed_key, 0, opts);
    ASSERT_EQ(hashed.shard_index, packed.shard_index);
    EXPECT_EQ(packed.dkey_u64 >> 63, 0u);
    EXPECT_EQ(packed.akey_u64, kDaosIndepDataAkeyU64);
    if (opts.ec_oclass == "EC_4P2GX") {
      EXPECT_EQ(hashed.dkey_u64 >> 63, 1u);
      EXPECT_EQ(hashed.dkey_u64, packed.dkey_u64 | kDaosBucketDkeyFlag);
      EXPECT_EQ(hashed.akey_u64, kDaosIndepDataAkeyU64);
      EXPECT_TRUE(hashed.can_punch_dkey);
      EXPECT_TRUE(packed.can_punch_dkey);
    } else {
      EXPECT_EQ(hashed.dkey_u64, packed.dkey_u64);
      EXPECT_EQ(hashed.akey_u64, kDaosIndepHashedDataAkeyU64);
      EXPECT_FALSE(hashed.can_punch_dkey);
      EXPECT_FALSE(packed.can_punch_dkey);
    }
    EXPECT_NE(std::tie(hashed.shard_index, hashed.dkey_u64, hashed.akey_u64),
              std::tie(packed.shard_index, packed.dkey_u64, packed.akey_u64));
  }
}

TEST(DaosAddressingTest, ShouldPunchDaosDkeyByLayoutAndKeyType) {
  DaosOptions opts;
  opts.pool = "tank";
  opts.ec_oclass = "EC_4P2GX";
  std::string err;
  ASSERT_TRUE(NormalizeAndValidateDaosLayout(&opts, &err)) << err;

  auto check = [](const DaosKeyRoute& route, bool integer_punch,
                  bool string_punch) {
    for (bool has_ec_table : {false, true}) {
      SCOPED_TRACE(has_ec_table);
      EXPECT_EQ(ShouldPunchDaosDkey(true, true, has_ec_table, route),
                integer_punch && has_ec_table);
      EXPECT_EQ(ShouldPunchDaosDkey(true, false, has_ec_table, route),
                string_punch);
      for (bool integer_keys : {false, true}) {
        EXPECT_EQ(ShouldPunchDaosDkey(false, integer_keys, has_ec_table, route),
                  !route.is_bucketed);
      }
    }
  };
  for (uint32_t size : {4096, 65535, 65536, 131072, 262144, 4194304}) {
    SCOPED_TRACE(size);
    const auto key = BlockKey(5002, 7, size).StoreKey();
    check(RouteDaosBlockKey(key, 0, opts), size >= 262144, size >= 65536);
  }
  const auto tensor =
      TensorKey("model", 2, 0, "deadbeefcafe1234", "float16").StoreKey();
  auto ec = RouteDaosBlockKey(tensor, 0, opts);
  check(ec, true, true);
  ec.can_punch_dkey = false;
  EXPECT_FALSE(ShouldPunchDaosDkey(true, true, true, ec));

  opts.ec_oclass = "NONE";
  ASSERT_TRUE(NormalizeAndValidateDaosLayout(&opts, &err)) << err;
  auto rp = RouteDaosBlockKey(tensor, 0, opts);
  check(rp, false, true);
  rp.can_punch_dkey = true;
  EXPECT_FALSE(ShouldPunchDaosDkey(true, true, true, rp));
}

TEST(DaosAddressingTest, WaveUses64BitBucketCountAtMaximumFanout) {
  DaosOptions opts;
  opts.obj_shards = opts.dkey_buckets = 65536;
  const uint64_t slice = (1ULL << 42) + (1ULL << 32) - 1;
  const auto route =
      RouteDaosBlockKey(BlockKey(slice, 1, 4096).StoreKey(), 0, opts);
  EXPECT_TRUE(route.is_bucketed);
  EXPECT_EQ(route.shard_index, 65535u);
  EXPECT_EQ(route.bucket_index, 65535u);
  EXPECT_EQ(route.wave, 1u);
  EXPECT_EQ(route.dkey_u64, (1ULL << 63) | 0x1FFFFu);
}

TEST(DaosLayoutTest, ChecksRdmaMrCacheEnvironment) {
  const struct {
    const char* value;
    bool enabled;
    bool optimal;
  } cases[] = {{nullptr, false, false},      {"", false, false},
               {"0", false, false},          {"1", true, false},
               {"memhooks", false, false},   {"userfaultfd", false, true},
               {"USERFAULTFD", false, true}, {"uffd", false, true},
               {"UfFd", false, true},        {"1 ", false, false},
               {"uffd ", false, false}};
  for (const auto& test : cases) {
    SCOPED_TRACE(test.value ? test.value : "(unset)");
    EXPECT_EQ(IsDaosMrcEnabled(test.value), test.enabled);
    EXPECT_EQ(IsDaosMrCacheMonitorOptimal(test.value), test.optimal);
  }
}

TEST(DaosLayoutTest, ResolvesEventQueuesAndRxmBufferSize) {
  EXPECT_EQ(ResolveDaosEventQueueCount(-1, 64), 0);
  EXPECT_EQ(ResolveDaosEventQueueCount(20, 4), 20);
  EXPECT_EQ(ResolveDaosEventQueueCount(0, 0), 4);
  EXPECT_EQ(ResolveDaosEventQueueCount(0, 39), 9);
  EXPECT_EQ(ResolveDaosEventQueueCount(0, 128), 16);
  EXPECT_FALSE(IsDaosRxmBufferSizeAdequate(nullptr));
  for (const char* value :
       {"", "-1", "32767", "32768x", "18446744073709551616"}) {
    EXPECT_FALSE(IsDaosRxmBufferSizeAdequate(value)) << value;
  }
  EXPECT_TRUE(IsDaosRxmBufferSizeAdequate("32768"));
  EXPECT_TRUE(IsDaosRxmBufferSizeAdequate("65536"));
  EXPECT_FALSE(IsDaosRxmBufferSizeAdequate("32768", 65536));
}

TEST(DaosSpaceEstimateTest, ComputesRedundancyAndScmWatermarkAccurately) {
  EXPECT_EQ(ParseDaosEcDataCells("EC_2P1G1"), 2u);
  EXPECT_EQ(ParseDaosEcParityCells("EC_2P1G1"), 1u);
  EXPECT_EQ(ParseDaosEcDataCells("OC_EC_16P2GX"), 16u);
  EXPECT_EQ(ParseDaosEcParityCells("OC_EC_16P2GX"), 2u);
  EXPECT_EQ(ParseDaosEcParityCells("RP_2G1"), 0u);

  EXPECT_EQ(ParseDaosRpReplicas("S1"), 1u);
  EXPECT_EQ(ParseDaosRpReplicas("OC_SX"), 1u);
  EXPECT_EQ(ParseDaosRpReplicas("RP_2G1"), 2u);
  EXPECT_EQ(ParseDaosRpReplicas("RP_3GX"), 3u);

  constexpr uint64_t kGiB = 1024ULL * 1024 * 1024;
  constexpr uint64_t kTiB = 1024ULL * kGiB;

  DaosPoolSpaceInfo space;
  space.scm_total_bytes = 64 * kGiB;
  space.scm_free_bytes = 60 * kGiB;  // plenty of SCM -> NVMe dominates
  space.nvme_total_bytes = 6 * kTiB;
  space.nvme_free_bytes = 3 * kTiB;

  // EC_2P1G1 -> 2/3 of 3 TiB = 2 TiB.
  DaosOptions ec_opts;
  ec_opts.pool = "tank";
  ec_opts.rp_oclass = "RP_2G1";
  ec_opts.ec_oclass = "EC_2P1G1";
  EXPECT_EQ(EstimateDaosLogicalFreeBytes(space, ec_opts, 4194304), 2 * kTiB);

  // S1 single-replica (no EC) -> 100% of 3 TiB = 3 TiB.
  DaosOptions s1_opts;
  s1_opts.pool = "tank";
  s1_opts.rp_oclass = "S1";
  s1_opts.ec_oclass = "NONE";
  s1_opts.rd_fac = 0;
  EXPECT_EQ(EstimateDaosLogicalFreeBytes(space, s1_opts, 4194304), 3 * kTiB);

  // RP_3G1 (no EC) -> 1/3 of 3 TiB = 1 TiB.
  DaosOptions rp3_opts;
  rp3_opts.pool = "tank";
  rp3_opts.rp_oclass = "RP_3G1";
  rp3_opts.ec_oclass = "AUTO";
  EXPECT_EQ(EstimateDaosLogicalFreeBytes(space, rp3_opts, 4194304), 1 * kTiB);

  // SCM exhausted below 5% emergency reserve -> 0 available bytes even if NVMe has 3 TiB free!
  DaosPoolSpaceInfo scm_full = space;
  scm_full.scm_free_bytes = (scm_full.scm_total_bytes / 20ULL);  // exact 5%
  EXPECT_EQ(EstimateDaosLogicalFreeBytes(scm_full, ec_opts, 4194304), 0ULL);

  // Overflow safety on huge multi-exabyte values.
  DaosPoolSpaceInfo huge;
  huge.scm_total_bytes = 1024 * kTiB;
  huge.scm_free_bytes = 1000 * kTiB;
  huge.nvme_total_bytes = std::numeric_limits<uint64_t>::max() / 2;
  huge.nvme_free_bytes = std::numeric_limits<uint64_t>::max() / 2;
  DaosOptions ec16;
  ec16.pool = "tank";
  ec16.ec_oclass = "EC_16P2GX";
  EXPECT_GT(EstimateDaosLogicalFreeBytes(huge, ec16, 4194304), 1000 * kTiB);
}

TEST(DaosAccesserUnitTest, EpochWatermarkHandlesSteadyStateAndRearmReordering) {
  struct Op {
    uint64_t seen_gen;
    Op* active_next;
  };
  Op tail{2, nullptr};
  Op head{2, &tail};
  bool draining = false;
  EXPECT_EQ(ComputeQueueDaosReclaimSafeGen(2, 2, &draining, &head), 2u);
  EXPECT_FALSE(draining);

  // Rearm puts the old operation at the back of the active list.
  tail.seen_gen = 1;
  EXPECT_EQ(ComputeQueueDaosReclaimSafeGen(2, 2, &draining, &head), 2u);
  draining = true;
  EXPECT_EQ(ComputeQueueDaosReclaimSafeGen(2, 2, &draining, &head), 1u);
  EXPECT_TRUE(draining);
  Op unbound{0, &head};
  EXPECT_EQ(ComputeQueueDaosReclaimSafeGen(2, 3, &draining, &unbound), 1u);
  EXPECT_TRUE(draining);
  head.active_next = nullptr;
  EXPECT_EQ(ComputeQueueDaosReclaimSafeGen(2, 1, &draining, &head), 2u);
  EXPECT_FALSE(draining);

  draining = true;
  EXPECT_EQ(ComputeQueueDaosReclaimSafeGen<Op>(3, 0, &draining, nullptr), 3u);
  EXPECT_FALSE(draining);
}

TEST(DaosAccesserUnitTest, EpochReclaimMultiQueueWatermarksAndBurstRetirement) {
  static_assert(alignof(DaosQueueReclaimWatermark) >= 64);
  struct Queue {
    DaosQueueReclaimWatermark reclaim_watermark;
  };
  struct Snapshot {
    uint64_t gen;
  };
  Queue fast, slow, failed;
  std::vector<Queue*> queues;
  EXPECT_EQ(ComputeDaosMinSafeReclaimGen(queues), kDaosReclaimGenExempt);
  queues = {&fast, &slow, &failed};
  fast.reclaim_watermark.safe_gen.store(4);
  failed.reclaim_watermark.safe_gen.store(kDaosReclaimGenExempt);

  std::vector<std::shared_ptr<const Snapshot>> retired;
  for (uint64_t gen = 1; gen <= 3; ++gen) {
    retired.push_back(std::make_shared<Snapshot>(Snapshot{gen}));
  }
  auto reclaim = [&] {
    return PopReclaimableDaosSnapshots(&retired,
                                       ComputeDaosMinSafeReclaimGen(queues));
  };
  EXPECT_EQ(ComputeDaosMinSafeReclaimGen(queues), 0u);
  EXPECT_TRUE(reclaim().empty());
  ASSERT_EQ(retired.size(), 3u);

  slow.reclaim_watermark.safe_gen.store(2);
  EXPECT_EQ(ComputeDaosMinSafeReclaimGen(queues), 2u);
  auto ready = reclaim();
  ASSERT_EQ(ready.size(), 1u);
  EXPECT_EQ(ready[0]->gen, 1u);
  ASSERT_EQ(retired.size(), 2u);
  EXPECT_EQ(retired[0]->gen, 2u);
  EXPECT_EQ(retired[1]->gen, 3u);

  slow.reclaim_watermark.safe_gen.store(5);
  EXPECT_EQ(ComputeDaosMinSafeReclaimGen(queues), 4u);
  ready = reclaim();
  ASSERT_EQ(ready.size(), 2u);
  EXPECT_EQ(ready[0]->gen, 2u);
  EXPECT_EQ(ready[1]->gen, 3u);
  EXPECT_TRUE(retired.empty());
  fast.reclaim_watermark.safe_gen.store(kDaosReclaimGenExempt);
  slow.reclaim_watermark.safe_gen.store(kDaosReclaimGenExempt);
  EXPECT_EQ(ComputeDaosMinSafeReclaimGen(queues), kDaosReclaimGenExempt);
}

TEST(DaosAccesserUnitTest, EpochReclaimClosesChildrenBeforeParents) {
  struct Pool {
    explicit Pool(std::vector<std::string>* log) : log(log) {}
    ~Pool() { log->push_back("poh"); }
    std::vector<std::string>* log;
  };
  struct Container {
    std::shared_ptr<const Pool> pool;
    ~Container() { pool->log->push_back("coh"); }
  };
  struct Snapshot {
    uint64_t gen{1};
    std::shared_ptr<const Container> cont;
    ~Snapshot() { cont->pool->log->push_back("oh"); }
  };

  std::vector<std::string> closed;
  auto cont = std::make_shared<Container>();
  cont->pool = std::make_shared<Pool>(&closed);
  auto snap = std::make_shared<Snapshot>();
  snap->cont = std::move(cont);
  std::vector<std::shared_ptr<const Snapshot>> retired;
  retired.push_back(std::move(snap));
  auto ready = PopReclaimableDaosSnapshots(&retired, 2);
  EXPECT_TRUE(retired.empty());
  EXPECT_TRUE(closed.empty());
  ready.clear();
  EXPECT_EQ(closed, (std::vector<std::string>{"oh", "coh", "poh"}));
}

TEST(DaosAccesserUnitTest, ContextCountHasHeadroomAndDoesNotOverflow) {
  EXPECT_EQ(ResolveDaosContextCount(0, 128), 64);
  EXPECT_EQ(ResolveDaosContextCount(18, 32), 64);
  EXPECT_EQ(ResolveDaosContextCount(32, 32), 80);
  EXPECT_EQ(ResolveDaosContextCount(120, 32), 128);
  EXPECT_EQ(ResolveDaosContextCount(std::numeric_limits<int>::max(), 32), 128);
}

TEST(DaosAccesserUnitTest, PhysicalCpusAreFirstAndWithinAffinity) {
  const auto allowed = GetAllowedCpus();
  const auto cores = GetPhysicalAllowedCpus();
  auto ordered = GetPhysicalAllowedCpus(true);
  ASSERT_LE(cores.size(), ordered.size());
  EXPECT_TRUE(std::equal(cores.begin(), cores.end(), ordered.begin()));
  EXPECT_TRUE(std::is_sorted(cores.begin(), cores.end()));
  std::sort(ordered.begin(), ordered.end());
  EXPECT_EQ(allowed, ordered);
  EXPECT_EQ(allowed.empty(), cores.empty());
}

TEST(DaosAccesserUnitTest, ReportsPollerSensitiveCallbackDomain) {
  DaosOptions opts;
  DaosAccesser accesser(opts);
  EXPECT_EQ(accesser.GetCallbackDomain(), CallbackDomain::kPollerSensitive);
}

TEST(DaosAccesserUnitTest, HistogramDistinguishesQuarterOctaves) {
  LatencyHistogram histogram;
  for (uint64_t us : {16, 20, 24, 28}) histogram.addLatency(us);
  EXPECT_NEAR(histogram.getPercentile(25), std::pow(2, 4.25), 1e-9);
  EXPECT_NEAR(histogram.getPercentile(50), std::pow(2, 4.5), 1e-9);
  EXPECT_NEAR(histogram.getPercentile(75), std::pow(2, 4.75), 1e-9);
  EXPECT_DOUBLE_EQ(histogram.getPercentile(100), 32.0);
  histogram.addLatency(0);
  histogram.addLatency(UINT64_MAX);
  EXPECT_TRUE(histogram.getHistogramExceeded());
}

TEST(DaosAccesserUnitTest, BenchSlotsRecycleAcrossConcurrentCompletions) {
  for (uint32_t depth : {1u, 63u, 64u, 65u, 257u}) {
    detail::FreeSlots slots(depth);
    uint32_t index;
    for (int round = 0; round < 3; ++round) {
      std::vector<bool> seen(depth);
      for (uint32_t i = 0; i < depth; ++i) {
        ASSERT_TRUE(slots.TryPop(&index));
        ASSERT_LT(index, depth);
        EXPECT_FALSE(seen[index]);
        seen[index] = true;
      }
      EXPECT_FALSE(slots.TryPop(&index));
      std::vector<std::thread> callbacks;
      for (uint32_t t = 0; t < 4; ++t) {
        callbacks.emplace_back([&, t] {
          for (uint32_t i = t; i < depth; i += 4) slots.Push(i);
        });
      }
      for (auto& thread : callbacks) thread.join();
    }
  }
}

TEST(DaosAccesserUnitTest, NonBlockingFastPathPredicateRespectsFlagsAndThrottles) {
  ScopedDaosSubmitFlags flag_guard;
  FLAGS_use_fake_block_access = false;
  FLAGS_daos_inline_submit = true;

  BlockAccessOptions opts;
  opts.type = AccesserType::kDaos;
  opts.daos_options.pool = "tank";
  opts.daos_options.container = "c1";

  {
    BlockAccesserImpl ba(opts);
    EXPECT_FALSE(opts.throttle_options.HasRateLimit());
    EXPECT_TRUE(ba.IsNonBlockingAsync());
  }

  // Disabling --daos_inline_submit disables inline submit.
  FLAGS_daos_inline_submit = false;
  {
    BlockAccesserImpl ba(opts);
    EXPECT_FALSE(ba.IsNonBlockingAsync());
  }
  FLAGS_daos_inline_submit = true;

  // Fake block accesser runs callbacks synchronously on caller stack -> must not take DAOS inline path.
  FLAGS_use_fake_block_access = true;
  {
    BlockAccesserImpl ba(opts);
    ASSERT_TRUE(ba.Init().ok());
    EXPECT_FALSE(ba.IsNonBlockingAsync());
    ASSERT_TRUE(ba.Stop().ok());
  }
  FLAGS_use_fake_block_access = false;

  // Any active rate or inflight-byte throttle disables inline submit.
  {
    BlockAccessOptions throttled = opts;
    throttled.throttle_options.iopsTotalLimit = 1000;
    BlockAccesserImpl ba(throttled);
    EXPECT_TRUE(throttled.throttle_options.HasRateLimit());
    EXPECT_FALSE(ba.IsNonBlockingAsync());
  }
  {
    BlockAccessOptions throttled = opts;
    throttled.throttle_options.bpsWriteMB = 100;
    BlockAccesserImpl ba(throttled);
    EXPECT_FALSE(ba.IsNonBlockingAsync());
  }
  {
    BlockAccessOptions throttled = opts;
    throttled.throttle_options.maxAsyncRequestInflightBytes = 16 * 1024 * 1024;
    BlockAccesserImpl ba(throttled);
    EXPECT_FALSE(throttled.throttle_options.HasRateLimit());
    EXPECT_FALSE(ba.IsNonBlockingAsync());
  }

  // Non-DAOS backends never report IsNonBlockingAsync().
  {
    BlockAccessOptions local_opts;
    local_opts.type = AccesserType::kLocalFile;
    local_opts.file_options.path = "/tmp/dingofs_nonblocking_check";
    BlockAccesserImpl ba(local_opts);
    EXPECT_FALSE(ba.IsNonBlockingAsync());
  }
}

TEST(DaosAccesserUnitTest, UninitializedAccesserHandlesEmptyBatchAndFailsCleanly) {
  DaosOptions opts;
  DaosAccesser accesser(opts);

  EXPECT_FALSE(accesser.ContainerExist());
  EXPECT_FALSE(accesser.BlockExist("blocks/0/0/1_0_4096"));
  EXPECT_TRUE(accesser.BatchDelete({}).ok());

  bool batch_cb_called = false;
  Status batch_st = Status::Internal("unset");
  auto empty_batch_ctx =
      std::make_shared<BatchDeleteObjectAsyncContext>(std::list<std::string>{});
  empty_batch_ctx->cb = [&](const BatchDeleteObjectAsyncContextSPtr& ctx) {
    batch_cb_called = true;
    batch_st = ctx->status;
  };
  accesser.AsyncBatchDelete({}, empty_batch_ctx);
  EXPECT_TRUE(batch_cb_called);
  EXPECT_TRUE(batch_st.ok()) << batch_st.ToString();

  // Non-empty calls on an uninitialized DaosAccesser return clean errors (never crash).
  static const char kBuf[] = "abcd";
  auto payload = PutPayload::Build({{kBuf, sizeof(kBuf) - 1}});
  EXPECT_FALSE(accesser.Put("blocks/0/0/1_0_4", payload).ok());

  std::string out;
  EXPECT_FALSE(accesser.Get("blocks/0/0/1_0_4", &out).ok());
  char rbuf[4]{};
  EXPECT_FALSE(accesser.Range("blocks/0/0/1_0_4", 0, 4, rbuf).ok());
  EXPECT_FALSE(accesser.Delete("blocks/0/0/1_0_4").ok());

  bool put_called = false;
  auto put_ctx =
      std::make_shared<PutObjectAsyncContext>("blocks/0/0/1_0_4", payload);
  put_ctx->cb = [&](const PutObjectAsyncContextSPtr& ctx) {
    put_called = true;
    EXPECT_FALSE(ctx->status.ok());
  };
  accesser.AsyncPut("blocks/0/0/1_0_4", put_ctx);
  EXPECT_TRUE(put_called);
}

TEST(DaosAccesserUnitTest,
     DefaultOptionsAreFailClosedFsLayoutAndRejectMissingFsId) {
  DaosOptions opts;
  EXPECT_TRUE(opts.use_fs_layout);
  EXPECT_TRUE(opts.verify_container_layout);
  EXPECT_EQ(opts.fs_id, 0u);

  // Even when pool and container are filled, omitting fs_id must fail closed
  // rather than silently dropping into raw benchmark gflag mode.
  opts.pool = "tank";
  opts.container = "c1";
  DaosAccesser accesser(opts);
  EXPECT_FALSE(accesser.Init());

  DaosProvisionState state{true, true};
  EXPECT_TRUE(
      ProvisionDaosContainerForCreateFs(&opts, &state).IsInvalidParam());
  EXPECT_FALSE(state.created_rp);
  EXPECT_FALSE(state.created_ec);
  EXPECT_TRUE(RecycleDaosFsData(opts).IsInvalidParam());
}

TEST(DaosAccesserUnitTest, DirectPassthroughRetryClassificationAndBackoff) {
  // Fatal errors must never be retried by Reactor or BlockStore direct path.
  EXPECT_FALSE(IsRetriableStorageStatus(Status::OK()));
  EXPECT_FALSE(IsRetriableStorageStatus(Status::NotFound(ENOENT, "missing")));
  EXPECT_FALSE(
      IsRetriableStorageStatus(Status::NotSupport(EOPNOTSUPP, "unsup")));
  EXPECT_FALSE(IsRetriableStorageStatus(Status::Abort("canceled")));
  EXPECT_FALSE(IsRetriableStorageStatus(Status::Stop("stopping")));
  EXPECT_FALSE(IsRetriableStorageStatus(Status::NoSpace(ENOSPC, "pool full")));
  EXPECT_FALSE(IsRetriableStorageStatus(Status::NoPermission(EACCES, "ro")));
  EXPECT_FALSE(IsRetriableStorageStatus(Status::NoPermitted(EPERM, "perm")));
  EXPECT_FALSE(IsRetriableStorageStatus(Status::InvalidParam(EINVAL, "bad")));

  // Transient/stale errors are eligible for Reactor non-blocking retry.
  EXPECT_TRUE(IsRetriableStorageStatus(Status::Stale(ESTALE, "excluded")));
  EXPECT_TRUE(IsRetriableStorageStatus(Status::Timeout(ETIMEDOUT, "cart")));
  EXPECT_TRUE(IsRetriableStorageStatus(Status::NetError(EIO, "hg")));
  EXPECT_TRUE(IsRetriableStorageStatus(Status::IoError(EIO, "transient")));
  EXPECT_TRUE(IsRetriableStorageStatus(Status::Internal("busy")));

  // Put quadratic backoff: 20ms * attempt^2 capped at 1000ms.
  EXPECT_EQ(ComputeDirectRetryBackoffNs(1, /*is_put=*/true),
            20ULL * 1000000ULL);
  EXPECT_EQ(ComputeDirectRetryBackoffNs(2, /*is_put=*/true),
            80ULL * 1000000ULL);
  EXPECT_EQ(ComputeDirectRetryBackoffNs(3, /*is_put=*/true),
            180ULL * 1000000ULL);
  EXPECT_EQ(ComputeDirectRetryBackoffNs(10, /*is_put=*/true),
            1000ULL * 1000000ULL);

  // Get/Delete linear backoff: 10ms * attempt capped at 500ms.
  EXPECT_EQ(ComputeDirectRetryBackoffNs(1, /*is_put=*/false),
            10ULL * 1000000ULL);
  EXPECT_EQ(ComputeDirectRetryBackoffNs(3, /*is_put=*/false),
            30ULL * 1000000ULL);
  EXPECT_EQ(ComputeDirectRetryBackoffNs(100, /*is_put=*/false),
            500ULL * 1000000ULL);

  // Cached-mode ObjectStorage leaves max_retries=0 so Reactor never
  // double-retries.
  static const char kByte = 'z';
  PutObjectAsyncContext put_ctx("blocks/0/0/1_0_1",
                                PutPayload::Build({{&kByte, 1}}));
  GetObjectAsyncContext get_ctx("blocks/0/0/1_0_1");
  DeleteObjectAsyncContext del_ctx("blocks/0/0/1_0_1");
  EXPECT_EQ(put_ctx.max_retries, 0u);
  EXPECT_FALSE(put_ctx.backend_retried);
  EXPECT_EQ(get_ctx.max_retries, 0u);
  EXPECT_FALSE(get_ctx.backend_retried);
  EXPECT_EQ(del_ctx.max_retries, 0u);
  EXPECT_FALSE(del_ctx.backend_retried);
  EXPECT_EQ(FLAGS_daos_max_inflight_per_eq, 512);
}

}  // namespace unit_test
}  // namespace blockaccess
}  // namespace dingofs
