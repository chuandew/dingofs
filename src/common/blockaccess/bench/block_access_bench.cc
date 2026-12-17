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

#include "common/blockaccess/bench/block_access_bench.h"

#include <glog/logging.h>
#include <uuid/uuid.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <condition_variable>
#include <future>
#include <iomanip>
#include <iostream>
#include <list>
#include <numeric>
#include <optional>
#include <thread>
#include <type_traits>
#include <vector>

// Platform-specific includes for CPU affinity
#include <cstring>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "common/block/block_key.h"
#include "common/blockaccess/daos/daos_accesser.h"
#include "common/blockaccess/daos/daos_common.h"

// Helper function to set CPU affinity for a thread
static void SetThreadAffinity(uint32_t thread_id) {
#ifdef __linux__
  static const auto allowed_cpus =
      dingofs::blockaccess::GetPhysicalAllowedCpus(/*include_siblings=*/true);
  if (allowed_cpus.empty()) return;
  cpu_set_t cpuset;
  CPU_ZERO(&cpuset);
  CPU_SET(allowed_cpus[thread_id % allowed_cpus.size()], &cpuset);
  pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
#endif
}

namespace dingofs {
namespace blockaccess {

using Timer = std::chrono::steady_clock;
using TimePoint = std::chrono::time_point<Timer>;
using Duration = std::chrono::duration<double, std::milli>;

struct IoWindowTelemetry {
  double start_epoch_s{0.0};
  double end_epoch_s{0.0};
  double user_s_before{0.0};
  double sys_s_before{0.0};

  void Begin() {
    start_epoch_s = std::chrono::duration<double>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
#ifdef __linux__
    struct rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
      user_s_before = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec * 1e-6;
      sys_s_before = ru.ru_stime.tv_sec + ru.ru_stime.tv_usec * 1e-6;
    }
#endif
  }

  void EndAndPrint(const char* op, double io_ms, double init_ms,
                   double avg_key_bytes) {
    end_epoch_s = std::chrono::duration<double>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
    double user_s = 0.0;
    double sys_s = 0.0;
    long rss_kib = 0;
#ifdef __linux__
    struct rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
      user_s =
          (ru.ru_utime.tv_sec + ru.ru_utime.tv_usec * 1e-6) - user_s_before;
      sys_s =
          (ru.ru_stime.tv_sec + ru.ru_stime.tv_usec * 1e-6) - sys_s_before;
      rss_kib = ru.ru_maxrss;
    }
#endif
    std::cout << std::fixed << std::setprecision(6)
              << "[BENCH_TELEMETRY] op=" << op
              << " start_epoch=" << start_epoch_s
              << " end_epoch=" << end_epoch_s << std::setprecision(3)
              << " io_ms=" << io_ms << " user_s=" << user_s
              << " sys_s=" << sys_s << " rss_kib=" << rss_kib
              << " init_ms=" << init_ms << " avg_key_bytes=" << avg_key_bytes
              << '\n';
  }
};

// Branch prediction hints (duplicated here for compilation unit)
#ifdef __GNUC__
#define IF_UNLIKELY(condition) if (__builtin_expect((condition), 0))
#define IF_LIKELY(condition) if (__builtin_expect(!!(condition), 1))
#else
#define IF_UNLIKELY(condition) if (condition)
#define IF_LIKELY(condition) if (condition)
#endif

class FastSemaphore {
 public:
  explicit FastSemaphore(int permits) : count_(permits) {}

  __attribute__((always_inline)) void acquire() {
    // Fast path: try to decrement without blocking
    int old = count_.fetch_sub(1, std::memory_order_acquire);
    IF_LIKELY(old > 0) {
      return;  // Success, no need to block
    }

    // Slow path: need to wait
    slowAcquire();
  }

  __attribute__((always_inline)) void release() {
    // Fast path: try to increment and notify
    int old = count_.fetch_add(1, std::memory_order_release);
    IF_UNLIKELY(old < 0) {
      // Someone was waiting, wake them up
      std::lock_guard<std::mutex> lock(mtx_);
      cv_.notify_one();
    }
  }

 private:
  void slowAcquire() {
    // Spin briefly before blocking (reduces context switch overhead)
    for (int spin = 0; spin < 64; ++spin) {
      if (count_.load(std::memory_order_acquire) >= 0) {
        return;
      }
// Pause instruction reduces power consumption and improves SMT
#if defined(__x86_64__) || defined(__i386__)
      __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
      __asm__ volatile("yield" ::: "memory");
#endif
    }

    // Block on condition variable
    std::unique_lock<std::mutex> lock(mtx_);
    cv_.wait(lock,
             [this] { return count_.load(std::memory_order_acquire) >= 0; });
  }

  alignas(64) std::atomic<int> count_;  // Cache line aligned
  std::mutex mtx_;
  std::condition_variable cv_;
};

class ProgressTracker {
 public:
  ProgressTracker(uint32_t total_ops, const std::string& op_name,
                  uint64_t block_size)
      : total_ops_(total_ops),
        op_name_(op_name),
        block_size_(block_size),
        completed_(0),
        start_time_(Timer::now()) {
    print_thread_ = std::thread([this, stop = stop_.get_future()] {
      while (stop.wait_for(std::chrono::seconds(1)) ==
             std::future_status::timeout) {
        PrintProgress();
      }
    });
  }

  ~ProgressTracker() { StopPrinter(); }

  void Increment() { completed_.fetch_add(1, std::memory_order_relaxed); }
  void Add(uint32_t n) { completed_.fetch_add(n, std::memory_order_relaxed); }

  void PrintProgress() {
    auto now = Timer::now();
    auto elapsed =
        std::chrono::duration_cast<Duration>(now - start_time_).count();
    uint32_t completed = completed_.load(std::memory_order_relaxed);
    if (elapsed <= 0) elapsed = 0.001;
    double ops_per_sec = completed / (elapsed / 1000.0);
    double mb_per_sec =
        (completed * block_size_) / 1024.0 / 1024.0 / (elapsed / 1000.0);
    double progress = static_cast<double>(completed) / total_ops_ * 100;
    std::cout << "\r  " << op_name_ << ": " << completed << "/" << total_ops_
              << " (" << std::fixed << std::setprecision(1) << progress << "%) "
              << std::fixed << std::setprecision(1) << ops_per_sec << " ops/s "
              << std::fixed << std::setprecision(2) << mb_per_sec << " MB/s  ";
    std::cout.flush();
  }

  void Finish() {
    StopPrinter();
    auto now = Timer::now();
    auto elapsed =
        std::chrono::duration_cast<Duration>(now - start_time_).count();
    uint32_t completed = completed_.load(std::memory_order_relaxed);
    double ops_per_sec = completed / (elapsed / 1000.0);
    double mb_per_sec =
        (completed * block_size_) / 1024.0 / 1024.0 / (elapsed / 1000.0);
    std::cout << "\r  " << op_name_ << ": " << completed << "/" << total_ops_
              << " (100%) " << ops_per_sec << " ops/s " << mb_per_sec << " MB/s"
              << '\n';
  }

  uint32_t GetCompleted() const {
    return completed_.load(std::memory_order_relaxed);
  }

 private:
  void StopPrinter() {
    if (print_thread_.joinable()) {
      stop_.set_value();
      print_thread_.join();
    }
  }

  uint32_t total_ops_;
  std::string op_name_;
  uint64_t block_size_;
  std::atomic<uint32_t> completed_;
  std::promise<void> stop_;
  TimePoint start_time_;
  std::thread print_thread_;
};

namespace {

void AdviseHugePages(std::vector<char>& buffer, uint32_t block_size) {
#if defined(__linux__) && defined(MADV_HUGEPAGE)
  if (block_size < 256 * 1024 || buffer.empty()) return;
  static const long page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0) return;

  const auto addr = reinterpret_cast<uintptr_t>(buffer.data());
  const size_t offset = addr % page_size;
  // Linux rounds the length up to cover the last partial page.
  (void)madvise(reinterpret_cast<void*>(addr - offset), buffer.size() + offset,
                MADV_HUGEPAGE);
#endif
}

// Warm the same threads, queues and buffers used for the measured window.
// Preserve the original start-before-thread-creation timing without warmup.
class BenchWindow {
 public:
  BenchWindow(const BenchOptions& options, const char* name)
      : options_(options), name_(name), waiting_(options.threads) {
    if (options.warmup_ops == 0) Begin();
  }

  ProgressTracker& Ready() {
    if (options_.warmup_ops != 0) {
      std::unique_lock lock(mu_);
      if (--waiting_ == 0) {
        Begin();
        cv_.notify_all();
      } else {
        cv_.wait(lock, [this] { return waiting_ == 0; });
      }
    }
    return *progress_;
  }

  double Finish(double init_ms, double avg_key_bytes) {
    const double elapsed = Duration(Timer::now() - start_).count();
    progress_->Finish();
    telemetry_.EndAndPrint(name_, elapsed, init_ms, avg_key_bytes);
    return elapsed;
  }

 private:
  void Begin() {
    if (options_.warmup_ops != 0 && options_.start_at_epoch_ms != 0) {
      auto now_ms = []() -> uint64_t {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
      };
      uint64_t cur = now_ms();
      if (options_.start_at_epoch_ms > cur + 3) {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(options_.start_at_epoch_ms - cur - 2));
      }
      while (now_ms() < options_.start_at_epoch_ms) {
#if defined(__x86_64__) || defined(__i386__)
        __asm__ volatile("pause" ::: "memory");
#endif
      }
    }
    progress_.emplace(options_.num_ops, name_, options_.block_size);
    telemetry_.Begin();
    start_ = Timer::now();
  }

  const BenchOptions& options_;
  const char* name_;
  uint32_t waiting_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::optional<ProgressTracker> progress_;
  IoWindowTelemetry telemetry_;
  TimePoint start_;
};

struct AsyncWorker {
  AsyncWorker(uint32_t depth, std::vector<uint64_t>& latencies,
              std::atomic<uint32_t>& errors, const char* expected)
      : slots(depth),
        permits(depth),
        latencies(latencies),
        errors(errors),
        expected(expected) {}

  detail::FreeSlots slots;
  FastSemaphore permits;
  std::vector<uint64_t>& latencies;
  std::atomic<uint32_t>& errors;
  const char* expected;
  ProgressTracker* progress{nullptr};  // Null during warmup.
  std::atomic<uint32_t> remaining{0};
  std::mutex mu;
  std::condition_variable cv;
  bool done{false};

  void Wait() {
    std::unique_lock lock(mu);
    cv.wait(lock, [this] { return done; });
    done = false;
  }

  void Release(uint32_t slot) {
    slots.Push(slot);
    permits.release();
    // Wait for every release (including its notification) before the worker
    // can destroy the semaphore, the slots or the completion condition.
    if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      std::lock_guard lock(mu);
      done = true;
      cv.notify_one();
    }
  }
};

uint64_t NowMicros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             Timer::now().time_since_epoch())
      .count();
}

template <typename Context>
struct SlotContext : Context {
  using Context::Context;
  AsyncWorker* worker{nullptr};
  const std::string* key{nullptr};
  uint32_t slot_index{0};
  uint32_t op_index{0};

  static void OnDone(const std::shared_ptr<Context>& ctx) {
    const auto& slot = static_cast<const SlotContext&>(*ctx);
    auto& state = *slot.worker;
    const auto index = slot.op_index;
    if (state.progress) {
      state.latencies[index] = NowMicros() - slot.start_time;
      if ((index & 63) == 63) state.progress->Add(64);
    }
    bool ok = slot.status.ok();
    if constexpr (std::is_same_v<Context, GetObjectAsyncContext>) {
      ok = ok && slot.actual_len == slot.len &&
           (!state.expected ||
            std::memcmp(slot.buf, state.expected, slot.len) == 0);
    }
    if (!ok) {
      if (!state.progress) {
        LOG_FIRST_N(WARNING, 1) << "Warmup failed for " << *slot.key
                                << " status=" << slot.status.ToString();
      } else if (state.errors.fetch_add(1, std::memory_order_relaxed) == 0) {
        LOG(ERROR) << "Async request failed for " << *slot.key
                   << " status=" << slot.status.ToString();
      }
    }
    // The submitter can immediately rewrite this context after publication.
    state.Release(slot.slot_index);
  }
};

using PutSlotContext = SlotContext<PutObjectAsyncContext>;
using GetSlotContext = SlotContext<GetObjectAsyncContext>;

}  // namespace

void BenchResult::Print() const {
  std::cout << "=== " << op_name << " ===" << '\n';
  std::cout << "  Total ops: " << total_ops << '\n';
  if (error_ops > 0) {
    std::cout << "  Failed ops: " << error_ops << '\n';
  }
  std::cout << "  Total bytes: " << total_bytes << " ("
            << (total_bytes / 1024.0 / 1024.0) << " MB)" << '\n';
  std::cout << "  Total time: " << total_time_ms << " ms" << '\n';
  std::cout << "  Avg latency: " << avg_latency_us << " ms" << '\n';
  std::cout << "  P50 latency: " << p50_latency_us << " ms" << '\n';
  std::cout << "  P95 latency: " << p95_latency_us << " ms" << '\n';
  std::cout << "  P99 latency: " << p99_latency_us << " ms" << '\n';
  std::cout << "  Throughput: " << throughput_ops << " ops/s" << '\n';
  std::cout << "  Throughput: " << throughput_mb << " MB/s" << '\n';
}

BlockAccessBench::BlockAccessBench(const BenchOptions& options)
    : options_(options), pending_ops_(0) {}

Status BlockAccessBench::PrepareDaos() {
  auto& opts = daos_options_;
  opts.use_fs_layout = options_.daos_fs_layout;
  opts.pool = options_.daos_pool;
  opts.pool_uuid = options_.daos_pool_uuid;
  opts.container = options_.daos_container;
  opts.container_uuid = options_.daos_cont_uuid;
  opts.sys = options_.daos_sys;
  opts.oclass = options_.daos_oclass;
  if (opts.EffectivePool().empty() || opts.EffectiveContainer().empty()) {
    return Status::InvalidParam(
        "DAOS requires a pool and container (label or UUID)");
  }
  if (!opts.use_fs_layout) {
    if (options_.daos_recycle_on_exit) {
      return Status::InvalidParam(
          "--daos_recycle_on_exit requires filesystem layout");
    }
    return Status::OK();
  }
  if (FLAGS_use_fake_block_access || FLAGS_use_fake_poller_accesser) {
    return Status::InvalidParam(
        "DAOS filesystem layout requires real block access");
  }
  opts.fs_id = options_.daos_fs_id;
  opts.fs_name = options_.daos_fs_name;
  opts.exclusive_container = options_.daos_exclusive;
  opts.rp_oclass = options_.daos_rp_oclass;
  opts.ec_oclass = options_.daos_ec_oclass;
  opts.ec_cell_sz = options_.daos_ec_cell_sz;
  opts.obj_shards = options_.daos_fs_shards;
  opts.dkey_buckets = options_.daos_fs_buckets;
  opts.csum = options_.daos_csum;
  opts.rd_fac_set = options_.daos_rd_fac >= 0;
  if (opts.rd_fac_set) opts.rd_fac = options_.daos_rd_fac;
  opts.rd_lvl = options_.daos_rd_lvl;
  if (options_.daos_provision) {
    if (opts.container.empty()) {
      return Status::InvalidParam(
          "--daos_provision requires a --daos_cont base label");
    }
    if (options_.verify_lifecycle) {
      DaosOptions sibling = opts;
      sibling.container += "_rb";
      sibling.container_uuid.clear();
      sibling.exclusive_container = true;
      DaosProvisionState state;
      auto status = ProvisionDaosContainerForCreateFs(&sibling, &state);
      if (!status.ok()) return status;
      status = RollbackDaosContainerForCreateFs(sibling, state);
      if (!status.ok()) return status;
      std::cout << "Rollback passed for " << sibling.container << '\n';
    }
    auto status = ProvisionDaosContainerForCreateFs(&opts);
    if (!status.ok()) return status;
    recycle_pending_ = options_.daos_recycle_on_exit;
    std::cout << "DAOS provisioned pool_uuid=" << opts.pool_uuid
              << " container=" << opts.container
              << " container_uuid=" << opts.container_uuid
              << " rp_container_uuid=" << opts.rp_container_uuid
              << " rp_oclass=" << opts.rp_oclass
              << " ec_oclass=" << opts.ec_oclass
              << " ec_cell_sz=" << opts.ec_cell_sz
              << " full_stripe_bytes=" << opts.full_stripe_bytes << std::endl;
  } else {
    std::string err;
    if (!NormalizeAndValidateDaosLayout(&opts, &err)) {
      return Status::InvalidParam(err);
    }
    if (IsDaosEcOclassAuto(opts.ec_oclass)) {
      return Status::InvalidParam(
          "Attach requires the resolved --daos_ec_oclass");
    }
  }
  if (options_.verify_lifecycle) {
    if (!HasConcreteDaosEcOclass(opts.ec_oclass)) {
      return Status::InvalidParam(
          "verify_lifecycle requires both RP and EC containers");
    }
    uuid_t uuid;
    if (uuid_parse(opts.EffectivePool().c_str(), uuid) != 0 ||
        uuid_parse(opts.EffectiveContainer().c_str(), uuid) != 0) {
      return Status::InvalidParam(
          "verify_lifecycle requires --daos_provision or --daos_pool_uuid and "
          "--daos_cont_uuid");
    }
    opts.pool_uuid = opts.EffectivePool();
    opts.container_uuid = opts.EffectiveContainer();
  }
  return Status::OK();
}

Status BlockAccessBench::Init() {
  if (options_.verify_lifecycle) {
    results_.emplace_back().op_name = "verify_lifecycle";
  }
  auto status = InitAccesser();
  if (!status.ok()) {
    if (options_.verify_lifecycle) {
      ++results_.back().total_ops;
      ++results_.back().error_ops;
    }
    Finish();
  }
  return status;
}

Status BlockAccessBench::InitAccesser() {
  if (options_.warmup_ops &&
      (!options_.num_ops_per_thread || !options_.threads)) {
    return Status::InvalidParam("Warmup requires at least one thread and key");
  }
  if (options_.verify_lifecycle && options_.accesser_type != kDaos) {
    return Status::InvalidParam("verify_lifecycle requires --access_type=daos");
  }
  if (options_.verify_lifecycle || options_.daos_provision) {
    options_.daos_fs_layout = true;
  }
  if (options_.daos_fs_layout && options_.key_prefix == "block_") {
    options_.daos_fs_key_format = true;
  }
  constexpr uint64_t kInlineSliceCount = kDaosMaxInlineSliceId + 1;
  if (options_.daos_fs_key_format && !options_.verify_lifecycle &&
      (options_.daos_slice_id_base > kInlineSliceCount ||
       options_.num_ops > kInlineSliceCount - options_.daos_slice_id_base)) {
    return Status::InvalidParam("Slice IDs exceed the inline BlockKey limit");
  }
  const auto init_t0 = Timer::now();
  BlockAccessOptions access_options;
  access_options.type = options_.accesser_type;

  switch (options_.accesser_type) {
    case AccesserType::kS3:
      access_options.s3_options.s3_info.bucket_name = options_.s3_bucket;
      access_options.s3_options.s3_info.endpoint = options_.s3_endpoint;
      access_options.s3_options.s3_info.ak = options_.s3_ak;
      access_options.s3_options.s3_info.sk = options_.s3_sk;
      FillAwsSdkConfigFromGFlags(&access_options.s3_options.aws_sdk_config);
      access_options.s3_options.aws_sdk_config.use_crt_client =
          options_.s3_use_crt_client;
      access_options.s3_options.aws_sdk_config.use_thread_pool =
          options_.s3_use_thread_pool;
      access_options.s3_options.aws_sdk_config.async_thread_num =
          options_.s3_async_thread_num;
      break;
    case AccesserType::kRados:
      access_options.rados_options.pool_name = options_.rados_pool;
      access_options.rados_options.mon_host = options_.rados_mon_host;
      access_options.rados_options.cluster_name = options_.rados_cluster_name;
      access_options.rados_options.user_name = options_.rados_user_name;
      access_options.rados_options.key = options_.rados_key;
      break;
    case AccesserType::kDaos: {
      auto status = PrepareDaos();
      if (!status.ok()) return status;
      access_options.daos_options = daos_options_;
      if (options_.verify_lifecycle) {
        // Require peer discovery from the anchor, with no label fallback.
        auto& mount = access_options.daos_options;
        mount.pool.clear();
        mount.container.clear();
        mount.rp_container_uuid.clear();
      }
      break;
    }
    case AccesserType::kLocalFile:
      access_options.file_options.path = options_.data_path;
      break;
    default:
      break;
  }
  FillThrottleOptionsFromGFlags(&access_options.throttle_options);

  accesser_ = NewShareBlockAccesser(access_options);
  if (accesser_ == nullptr) {
    return Status::Internal("failed to create accesser");
  }

  auto s = accesser_->Init();
  if (!s.ok()) {
    return s;
  }

  if (options_.accesser_type == kDaos) {
    recycle_pending_ = options_.daos_recycle_on_exit;
  }
  if (options_.verify_lifecycle) return Status::OK();

  // Warm up connection: check if container exists (triggers DNS/TCP/TLS
  // handshake)
  if (!accesser_->ContainerExist()) {
    LOG(WARNING)
        << "[bench] Container/bucket does not exist or connection failed";
  } else {
    VLOG(1) << "[bench] Connection warmed up successfully";
  }

  GenerateTestData();
  PreGenerateKeys();

  init_time_ms_ =
      std::chrono::duration<double, std::milli>(Timer::now() - init_t0).count();
  return Status::OK();
}

void BlockAccessBench::GenerateTestData() {
  // Pre-allocate per-thread buffers to avoid false sharing
  // Each buffer is cache-line aligned for better performance
  const size_t cache_line_size = 64;
  const size_t aligned_block_size =
      (options_.block_size + cache_line_size - 1) & ~(cache_line_size - 1);

  test_data_pool_.resize(options_.threads);
  for (uint32_t t = 0; t < options_.threads; ++t) {
    // Allocate aligned memory for DMA-friendly access
    test_data_pool_[t].resize(aligned_block_size);
    AdviseHugePages(test_data_pool_[t], options_.block_size);
    // Fill with pattern that includes thread ID for debugging
    uint8_t pattern = static_cast<uint8_t>(t);
    std::generate(test_data_pool_[t].begin(),
                  test_data_pool_[t].begin() + options_.block_size,
                  [&pattern]() { return pattern++; });
  }
}

void BlockAccessBench::PreGenerateKeys() {
  keys_.reserve(options_.num_ops);
  uint64_t total_key_bytes = 0;
  for (uint32_t t = 0; t < options_.threads; ++t) {
    for (uint32_t i = 0; i < options_.num_ops_per_thread; ++i) {
      if (options_.daos_fs_key_format) {
        const uint64_t slice = options_.daos_slice_id_base + keys_.size();
        keys_.push_back(BlockKey(slice, 0, options_.block_size).StoreKey());
      } else {
        keys_.emplace_back(options_.key_prefix + std::to_string(t) + "_" +
                           std::to_string(i) + options_.key_suffix);
      }
      total_key_bytes += keys_.back().size();
    }
  }
  avg_key_bytes_ =
      keys_.empty() ? 0.0 : static_cast<double>(total_key_bytes) / keys_.size();
}

Status BlockAccessBench::PrefillDataForGet() {
  std::cout << "Pre-filling data for GET benchmark..." << '\n';

  std::atomic<uint32_t> completed{0};
  std::vector<std::thread> threads;
  uint32_t num_threads = options_.threads;
  uint32_t num_ops_per_thread = options_.num_ops_per_thread;

  auto start = Timer::now();

  // 并行预写入，提高预填充速度
  threads.reserve(num_threads);
  for (uint32_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([this, t, num_ops_per_thread, &completed]() {
      const auto& buffer = test_data_pool_[t % options_.threads];
      auto payload = PutPayload::Build({{buffer.data(), options_.block_size}});
      for (uint32_t i = 0; i < num_ops_per_thread; ++i) {
        auto key = keys_[(t * num_ops_per_thread) + i];
        auto s = accesser_->Put(key, payload);
        if (!s.ok()) {
          LOG(ERROR) << "Failed to prefill key " << key << ": " << s.ToString();
          return;
        }
        uint32_t current = ++completed;
        if (current % 100 == 0 || current == options_.num_ops) {
          std::cout << "  Prefilled " << current << "/" << options_.num_ops
                    << " blocks\r";
          std::cout.flush();
        }
      }
    });
  }

  for (auto& t : threads) {
    t.join();
  }

  if (completed != options_.num_ops) {
    return Status::Internal("Failed to prefill all benchmark keys");
  }
  auto end = Timer::now();
  double prefill_time_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(end - start)
          .count();
  double throughput_mb =
      (static_cast<double>(options_.num_ops) * options_.block_size) / 1024.0 /
      1024.0 / (prefill_time_ms / 1000.0);

  std::cout << "\nPre-fill complete in " << prefill_time_ms << " ms ("
            << throughput_mb << " MB/s)" << '\n';
  return Status::OK();
}

double BlockAccessBench::GetPercentile(const LatencyHistogram& histogram,
                                       double p) {
  if (histogram.getNumStoredValues() == 0) return 0;
  return histogram.getPercentile(p);
}

void BlockAccessBench::WaitAsync() {
  std::unique_lock<std::mutex> lock(mtx_);
  cv_.wait(lock, [this] { return pending_ops_ == 0; });
}

void BlockAccessBench::RunPutBench() {
  std::vector<std::thread> threads;
  uint32_t num_threads = options_.threads;
  uint32_t num_ops_per_thread = options_.num_ops_per_thread;
  uint32_t total_ops = options_.num_ops;

  std::vector<LatencyHistogram> thread_histograms(num_threads);
  std::atomic<uint32_t> error_ops{0};
  BenchWindow window(options_, "PUT");

  threads.reserve(num_threads);
  for (uint32_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([this, t, num_ops_per_thread, &thread_histograms,
                          &error_ops, &window]() {
      if (options_.bind_to_cpu) {
        SetThreadAffinity(t);
      }
      auto& histogram = thread_histograms[t];
      const auto& thread_buffer = test_data_pool_[t];
      auto payload =
          PutPayload::Build({{thread_buffer.data(), options_.block_size}});
      for (uint32_t i = 0; i < options_.warmup_ops; ++i) {
        const auto& key =
            keys_[t * num_ops_per_thread + i % num_ops_per_thread];
        const auto status = accesser_->Put(key, payload);
        if (!status.ok()) {
          LOG_FIRST_N(WARNING, 1)
              << "Warmup failed for " << key << " status=" << status.ToString();
        }
      }
      auto& progress = window.Ready();
      for (uint32_t i = 0; i < num_ops_per_thread; ++i) {
        const auto& key = keys_[(t * num_ops_per_thread) + i];
        auto op_start = Timer::now();
        auto s = accesser_->Put(key, payload);
        auto op_end = Timer::now();
        IF_UNLIKELY(!s.ok()) {
          error_ops.fetch_add(1, std::memory_order_relaxed);
        }
        double latency_us =
            std::chrono::duration_cast<std::chrono::microseconds>(op_end -
                                                                  op_start)
                .count();
        histogram.addLatency(static_cast<uint64_t>(latency_us));
        progress.Increment();
      }
    });
  }

  for (auto& t : threads) {
    t.join();
  }

  const double total_time_ms = window.Finish(init_time_ms_, avg_key_bytes_);

  LatencyHistogram combined_histogram;
  for (auto& histo : thread_histograms) {
    combined_histogram += histo;
  }

  double avg_latency = combined_histogram.getAverageMicroSec() / 1000.0;

  BenchResult result;
  result.op_name = "PUT";
  result.total_ops = total_ops;
  result.error_ops = error_ops.load();
  result.total_bytes = static_cast<uint64_t>(total_ops) * options_.block_size;
  result.total_time_ms = total_time_ms;
  result.avg_latency_us = avg_latency;
  result.p50_latency_us = GetPercentile(combined_histogram, 50) / 1000.0;
  result.p95_latency_us = GetPercentile(combined_histogram, 95) / 1000.0;
  result.p99_latency_us = GetPercentile(combined_histogram, 99) / 1000.0;
  result.throughput_ops = total_ops / (result.total_time_ms / 1000.0);
  result.throughput_mb =
      result.total_bytes / 1024.0 / 1024.0 / (result.total_time_ms / 1000.0);

  results_.push_back(result);
}

void BlockAccessBench::RunAsyncPutBench() {
  RunAsyncBench<PutSlotContext>("ASYNC_PUT");
}

void BlockAccessBench::RunGetBench() {
  std::vector<std::thread> threads;
  uint32_t num_threads = options_.threads;
  uint32_t num_ops_per_thread = options_.num_ops_per_thread;
  uint32_t total_ops = options_.num_ops;

  std::vector<LatencyHistogram> thread_histograms(num_threads);
  std::atomic<uint32_t> error_ops{0};

  const size_t cache_line_size = 64;
  const size_t aligned_block_size =
      (options_.block_size + cache_line_size - 1) & ~(cache_line_size - 1);
  std::vector<char> read_buffer_pool(num_threads * aligned_block_size);

  BenchWindow window(options_, "GET");

  threads.reserve(num_threads);
  for (uint32_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([this, t, num_ops_per_thread, aligned_block_size,
                          &thread_histograms, &read_buffer_pool, &error_ops,
                          &window]() {
      if (options_.bind_to_cpu) {
        SetThreadAffinity(t);
      }

      auto& histogram = thread_histograms[t];
      char* buffer = &read_buffer_pool[t * aligned_block_size];
      const char* expected = test_data_pool_[t].data();

      for (uint32_t i = 0; i < options_.warmup_ops; ++i) {
        const auto& key =
            keys_[t * num_ops_per_thread + i % num_ops_per_thread];
        const auto status =
            accesser_->Range(key, 0, options_.block_size, buffer);
        if (!status.ok()) {
          LOG_FIRST_N(WARNING, 1)
              << "Warmup failed for " << key << " status=" << status.ToString();
        }
      }
      auto& progress = window.Ready();
      for (uint32_t i = 0; i < num_ops_per_thread; ++i) {
        const auto& key = keys_[(t * num_ops_per_thread) + i];
        auto op_start = Timer::now();
        auto s = accesser_->Range(key, 0, options_.block_size, buffer);
        auto op_end = Timer::now();
        IF_UNLIKELY(!s.ok()) {
          error_ops.fetch_add(1, std::memory_order_relaxed);
        }
        else if (options_.verify &&
                 std::memcmp(buffer, expected, options_.block_size) != 0) {
          error_ops.fetch_add(1, std::memory_order_relaxed);
        }
        double latency_us =
            std::chrono::duration_cast<std::chrono::microseconds>(op_end -
                                                                  op_start)
                .count();
        histogram.addLatency(static_cast<uint64_t>(latency_us));
        progress.Increment();
      }
    });
  }

  for (auto& t : threads) {
    t.join();
  }

  const double total_time_ms = window.Finish(init_time_ms_, avg_key_bytes_);

  LatencyHistogram combined_histogram;
  for (auto& histo : thread_histograms) {
    combined_histogram += histo;
  }

  double avg_latency = combined_histogram.getAverageMicroSec() / 1000.0;

  BenchResult result;
  result.op_name = "GET";
  result.total_ops = total_ops;
  result.error_ops = error_ops.load();
  result.total_bytes = static_cast<uint64_t>(total_ops) * options_.block_size;
  result.total_time_ms = total_time_ms;
  result.avg_latency_us = avg_latency;
  result.p50_latency_us = GetPercentile(combined_histogram, 50) / 1000.0;
  result.p95_latency_us = GetPercentile(combined_histogram, 95) / 1000.0;
  result.p99_latency_us = GetPercentile(combined_histogram, 99) / 1000.0;
  result.throughput_ops = total_ops / (result.total_time_ms / 1000.0);
  result.throughput_mb =
      result.total_bytes / 1024.0 / 1024.0 / (result.total_time_ms / 1000.0);

  results_.push_back(result);
}

void BlockAccessBench::RunAsyncGetBench() {
  RunAsyncBench<GetSlotContext>("ASYNC_GET");
}

template <typename Slot>
void BlockAccessBench::RunAsyncBench(const char* name) {
  constexpr bool is_get = std::is_same_v<Slot, GetSlotContext>;
  const auto num_threads = options_.threads;
  const auto count = options_.num_ops_per_thread;
  const auto total_ops = options_.num_ops;
  const auto depth = std::max(1u, options_.iodepth);
  const size_t stride =
      (static_cast<size_t>(options_.block_size) + 63) & ~size_t{63};

  std::vector<std::vector<uint64_t>> thread_latencies(
      num_threads, std::vector<uint64_t>(count));
  std::vector<std::vector<char>> buffers(num_threads);
  if constexpr (is_get) {
    for (auto& buffer : buffers) {
      buffer.resize(depth * stride);
      AdviseHugePages(buffer, options_.block_size);
    }
  }
  std::atomic<uint32_t> error_ops{0};
  BenchWindow window(options_, name);
  std::vector<std::thread> threads;
  threads.reserve(num_threads);
  for (uint32_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([&, t] {
      if (options_.bind_to_cpu) SetThreadAffinity(t);
      const char* data = test_data_pool_[t].data();
      AsyncWorker state(depth, thread_latencies[t], error_ops,
                        options_.verify ? data : nullptr);

      // The immutable origin_key is unused. Each submission passes its actual
      // storage key separately and saves a pointer for error reporting.
      std::vector<std::shared_ptr<Slot>> slots;
      slots.reserve(depth);
      if constexpr (is_get) {
        for (uint32_t i = 0; i < depth; ++i) {
          auto slot = std::make_shared<Slot>("");
          slot->buf = buffers[t].data() + i * stride;
          slot->len = options_.block_size;
          slots.push_back(std::move(slot));
        }
      } else {
        const auto payload = PutPayload::Build({{data, options_.block_size}});
        for (uint32_t i = 0; i < depth; ++i) {
          slots.push_back(std::make_shared<Slot>("", payload));
        }
      }
      for (uint32_t i = 0; i < depth; ++i) {
        slots[i]->worker = &state;
        slots[i]->slot_index = i;
      }

      auto run = [&](uint32_t n) {
        if (n == 0) return;
        state.remaining.store(n, std::memory_order_relaxed);
        for (uint32_t i = 0; i < n; ++i) {
          state.permits.acquire();
          uint32_t index;
          CHECK(state.slots.TryPop(&index));
          const auto& slot = slots[index];
          const auto& key = keys_[static_cast<size_t>(t) * count + i];
          slot->key = &key;
          slot->op_index = i;
          slot->cb = &Slot::OnDone;
          slot->status = Status::OK();
          slot->retry = 0;
          slot->backend_retried = false;
          slot->start_time = NowMicros();
          if constexpr (is_get) {
            slot->actual_len = 0;
            accesser_->AsyncGet(key, slot);
          } else {
            accesser_->AsyncPut(key, slot);
          }
        }
        state.Wait();
      };

      // Drain before wrapping so two writes never target the same key.
      for (uint32_t left = options_.warmup_ops; left > 0;) {
        const auto n = std::min(left, count);
        run(n);
        left -= n;
      }
      state.progress = &window.Ready();
      run(count);
      state.progress->Add(count % 64);
    });
  }
  for (auto& thread : threads) thread.join();

  const double total_time_ms = window.Finish(init_time_ms_, avg_key_bytes_);

  LatencyHistogram combined_histogram;
  for (const auto& lats : thread_latencies) {
    for (uint64_t latency : lats) {
      combined_histogram.addLatency(latency);
    }
  }

  double avg_latency = combined_histogram.getAverageMicroSec() / 1000.0;

  BenchResult result;
  result.op_name = name;
  result.total_ops = total_ops;
  result.error_ops = error_ops.load();
  result.total_bytes = static_cast<uint64_t>(total_ops) * options_.block_size;
  result.total_time_ms = total_time_ms;
  result.avg_latency_us = avg_latency;
  result.p50_latency_us = GetPercentile(combined_histogram, 50) / 1000.0;
  result.p95_latency_us = GetPercentile(combined_histogram, 95) / 1000.0;
  result.p99_latency_us = GetPercentile(combined_histogram, 99) / 1000.0;
  result.throughput_ops = total_ops / (result.total_time_ms / 1000.0);
  result.throughput_mb =
      result.total_bytes / 1024.0 / 1024.0 / (result.total_time_ms / 1000.0);

  results_.push_back(result);
}

void BlockAccessBench::RunRangeBench() {
  std::vector<std::thread> threads;
  uint32_t num_threads = options_.threads;
  uint32_t num_ops_per_thread = options_.num_ops_per_thread;
  uint32_t total_ops = options_.num_ops;

  const size_t range_offset = static_cast<size_t>(options_.range_offset);
  const size_t range_size = options_.range_size > 0
                                ? static_cast<size_t>(options_.range_size)
                                : static_cast<size_t>(options_.block_size);

  const size_t cache_line_size = 64;
  const size_t aligned_range_size =
      (range_size + cache_line_size - 1) & ~(cache_line_size - 1);

  std::vector<LatencyHistogram> thread_histograms(num_threads);
  std::atomic<uint32_t> error_ops{0};

  std::vector<char> range_buffer_pool(num_threads * aligned_range_size);

  ProgressTracker progress(total_ops, "RANGE", range_size);

  IoWindowTelemetry telem;
  telem.Begin();
  auto start = Timer::now();

  threads.reserve(num_threads);
  for (uint32_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([this, t, num_ops_per_thread, range_offset, range_size,
                          aligned_range_size, &thread_histograms,
                          &range_buffer_pool, &error_ops, &progress]() {
      if (options_.bind_to_cpu) {
        SetThreadAffinity(t);
      }

      auto& histogram = thread_histograms[t];
      char* buffer = &range_buffer_pool[t * aligned_range_size];
      const bool can_verify =
          options_.verify && (range_offset + range_size <= options_.block_size);
      const char* expected =
          can_verify ? (test_data_pool_[t].data() + range_offset) : nullptr;

      for (uint32_t i = 0; i < num_ops_per_thread; ++i) {
        auto key = keys_[(t * num_ops_per_thread) + i];
        auto op_start = Timer::now();
        auto s = accesser_->Range(key, static_cast<off_t>(range_offset),
                                  range_size, buffer);
        auto op_end = Timer::now();
        IF_UNLIKELY(!s.ok()) {
          error_ops.fetch_add(1, std::memory_order_relaxed);
        } else if (can_verify &&
                   std::memcmp(buffer, expected, range_size) != 0) {
          error_ops.fetch_add(1, std::memory_order_relaxed);
        }
        double latency_us =
            std::chrono::duration_cast<std::chrono::microseconds>(op_end -
                                                                  op_start)
                .count();
        histogram.addLatency(static_cast<uint64_t>(latency_us));
        progress.Increment();
      }
    });
  }

  for (auto& t : threads) {
    t.join();
  }

  auto end = Timer::now();
  progress.Finish();
  double total_time_ms =
      std::chrono::duration<double, std::milli>(end - start).count();

  LatencyHistogram combined_histogram;
  for (auto& histo : thread_histograms) {
    combined_histogram += histo;
  }

  double avg_latency = combined_histogram.getAverageMicroSec() / 1000.0;

  BenchResult result;
  telem.EndAndPrint("RANGE", total_time_ms, init_time_ms_, avg_key_bytes_);
  result.op_name = "RANGE";
  result.total_ops = total_ops;
  result.error_ops = error_ops.load();
  result.total_bytes = static_cast<uint64_t>(total_ops) * range_size;
  result.total_time_ms = total_time_ms;
  result.avg_latency_us = avg_latency;
  result.p50_latency_us = GetPercentile(combined_histogram, 50) / 1000.0;
  result.p95_latency_us = GetPercentile(combined_histogram, 95) / 1000.0;
  result.p99_latency_us = GetPercentile(combined_histogram, 99) / 1000.0;
  result.throughput_ops = total_ops / (result.total_time_ms / 1000.0);
  result.throughput_mb =
      result.total_bytes / 1024.0 / 1024.0 / (result.total_time_ms / 1000.0);

  results_.push_back(result);
}

namespace {

// Wait for each callback before reusing the payload or read buffer. This also
// handles a submit failure that invokes the callback inline.
template <typename Context, typename Submit>
Status AwaitCompletion(const std::shared_ptr<Context>& ctx, Submit submit) {
  auto done = std::make_shared<std::promise<void>>();
  auto future = done->get_future();
  ctx->cb = [done](const auto&) { done->set_value(); };
  submit(ctx);
  future.get();
  return ctx->status;
}

struct LifecycleBlock {
  BlockKey key;
  bool overwritten{false};
  bool deleted{false};

  std::string Pattern() const {
    // The inline BlockKey uses 63 bits. Reserve the high bit for overwrites
    // and mix each word independently with the SplitMix64 permutation.
    const uint64_t seed = (uint64_t{overwritten} << 63) |
                          (key.id << kDaosInlineBlockIndexBits) | key.index;
    std::string bytes(key.size, '\0');
    for (size_t offset = 0; offset < bytes.size(); offset += sizeof(uint64_t)) {
      uint64_t x = seed + (offset / 8 + 1) * 0x9e3779b97f4a7c15ULL;
      x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
      x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
      x ^= x >> 31;
      std::memcpy(bytes.data() + offset, &x,
                  std::min(sizeof(x), bytes.size() - offset));
    }
    return bytes;
  }
};

class DaosLifecycleVerifier {
 public:
  DaosLifecycleVerifier(BlockAccesser& accesser, BenchResult& result)
      : accesser_(accesser), result_(result) {}

  void Run(const DaosOptions& opts, uint64_t base) {
    const uint64_t stride = uint64_t{opts.obj_shards} * opts.dkey_buckets;
    constexpr size_t kBurst = 1200;
    if (!Check(base <= kDaosMaxInlineSliceId - (kBurst - 1) * stride,
               "Slice IDs exceed the inline BlockKey limit"))
      return;

    // Advancing by one full shard x bucket space holds both coordinates
    // constant, crossing the wave boundary even for nonzero client bases.
    for (size_t i = 0; i < kBurst; ++i) {
      blocks_.push_back({BlockKey(base + i * stride, 0, 4096)});
    }
    uint32_t index = 1;
    for (uint32_t size : {8192, 16384, 32768, 65536, 131072, 262144, 524288,
                          1048576, 2097152, 4194304}) {
      for (int i = 0; i < 6; ++i) {
        blocks_.push_back({BlockKey(base, index++, size)});
      }
    }
    for (const auto& block : blocks_) {
      const auto& key = block.key;
      const auto store_key = key.StoreKey();
      const auto route = RouteDaosBlockKey(store_key, 0, opts);
      const uint64_t packed = (key.id << kDaosInlineBlockIndexBits) | key.index;
      const bool small = key.size < kDaosSmallBucketThresholdBytes;
      bool valid = route.has_intrinsic_size && route.block_size == key.size &&
                   route.use_ec == (key.size >= kDaosEcThresholdBytes) &&
                   route.is_bucketed == small;
      if (small) {
        valid =
            valid && route.shard_index == base % opts.obj_shards &&
            route.bucket_index == base / opts.obj_shards % opts.dkey_buckets &&
            route.wave == key.id / stride / kDaosSmallBucketWaveDepth &&
            route.akey_u64 == packed;
      } else {
        valid = valid && route.dkey_u64 == packed &&
                route.akey_u64 == kDaosIndepDataAkeyU64;
      }
      if (!Check(valid, "DAOS routing", store_key)) return;
    }

    for (size_t i = 0; i < blocks_.size(); ++i) {
      Write(blocks_[i], i % 2 != 0);
    }
    VerifyAll();
    const auto missing = BlockKey(base, index, 4096).StoreKey();
    Check(!accesser_.BlockExist(missing), "BlockExist expected false", missing);

    // Each group of six has an overwrite, two individual deletes, two batch
    // deletes and a survivor. The 4 KiB burst supplies 200 akeys per batch.
    for (size_t i = 0; i < blocks_.size(); i += 6) {
      auto& block = blocks_[i];
      block.overwritten = true;
      Write(block, true);
    }
    VerifyAll();
    for (size_t i = 0; i < blocks_.size(); i += 6) {
      Delete(blocks_[i + 1], false);
      Delete(blocks_[i + 2], true);
    }
    VerifyAll();
    BatchDelete(false);
    VerifyAll();
    BatchDelete(true);
    VerifyAll();
  }

 private:
  bool Check(bool ok, const char* operation, const std::string& key = "",
             const Status& status = Status::OK()) {
    ++result_.total_ops;
    if (ok) return true;
    ++result_.error_ops;
    if (result_.error_ops <= 10) {
      std::cerr << "verify_lifecycle: " << operation << " failed " << key
                << " status=" << status.ToString() << '\n';
    }
    return false;
  }

  void Write(const LifecycleBlock& block, bool async) {
    const auto key = block.key.StoreKey();
    const auto data = block.Pattern();
    auto payload = PutPayload::Build({{data.data(), data.size()}});
    if (async) {
      auto ctx = std::make_shared<PutObjectAsyncContext>(key, payload);
      auto s = AwaitCompletion(
          ctx, [&](const auto& c) { accesser_.AsyncPut(key, c); });
      Check(s.ok(), "AsyncPut", key, s);
    } else {
      auto s = accesser_.Put(key, payload);
      Check(s.ok(), "Put", key, s);
    }
  }

  void VerifyAll() {
    for (const auto& block : blocks_) Verify(block);
  }

  void Verify(const LifecycleBlock& block) {
    const auto key = block.key.StoreKey();
    const auto expected = block.deleted ? std::string() : block.Pattern();
    Check(accesser_.BlockExist(key) == !block.deleted, "BlockExist", key);

    auto check_read = [&](const char* op, const Status& s,
                          const std::string& data, size_t offset, size_t length,
                          size_t actual) {
      bool ok = block.deleted
                    ? s.IsNotFound()
                    : s.ok() && actual == length &&
                          std::memcmp(data.data(), expected.data() + offset,
                                      length) == 0;
      if (!Check(ok, op, key, s) && result_.error_ops <= 10) {
        std::cerr << "  offset=" << offset << " length=" << length
                  << " actual=" << actual << " deleted=" << block.deleted
                  << '\n';
      }
    };
    std::string data;
    auto s = accesser_.Get(key, &data);
    check_read("Get", s, data, 0, block.key.size, data.size());

    auto check_slice = [&](size_t offset, size_t length) {
      // Poison every byte so even a one-byte short read is visible.
      std::string buf(length, '\0');
      auto poison = [&] {
        if (!block.deleted) {
          std::transform(expected.begin() + offset,
                         expected.begin() + offset + length, buf.begin(),
                         [](char c) { return static_cast<char>(~c); });
        }
      };
      poison();
      auto range = accesser_.Range(key, offset, length, buf.data());
      check_read("Range", range, buf, offset, length, buf.size());

      auto ctx = std::make_shared<GetObjectAsyncContext>(key);
      poison();
      ctx->buf = buf.data();
      ctx->offset = offset;
      ctx->len = length;
      auto get = AwaitCompletion(
          ctx, [&](const auto& c) { accesser_.AsyncGet(key, c); });
      check_read("AsyncGet", get, buf, offset, length, ctx->actual_len);
    };
    check_slice(0, block.key.size);
    if (!block.deleted) {
      check_slice(137, 1000);
      if (block.key.size >= 131072) check_slice(65000, 4096);
    }
  }

  void Delete(LifecycleBlock& block, bool async) {
    const auto key = block.key.StoreKey();
    if (async) {
      auto ctx = std::make_shared<DeleteObjectAsyncContext>(key);
      auto s = AwaitCompletion(
          ctx, [&](const auto& c) { accesser_.AsyncDelete(key, c); });
      Check(s.ok(), "AsyncDelete", key, s);
    } else {
      auto s = accesser_.Delete(key);
      Check(s.ok(), "Delete", key, s);
    }
    block.deleted = true;
  }

  void BatchDelete(bool async) {
    std::list<std::string> keys;
    for (size_t i = async ? 4 : 3; i < blocks_.size(); i += 6) {
      keys.push_back(blocks_[i].key.StoreKey());
      blocks_[i].deleted = true;
    }
    if (async) {
      auto ctx = std::make_shared<BatchDeleteObjectAsyncContext>(keys);
      auto s = AwaitCompletion(
          ctx, [&](const auto& c) { accesser_.AsyncBatchDelete(keys, c); });
      Check(s.ok(), "AsyncBatchDelete", "", s);
    } else {
      auto s = accesser_.BatchDelete(keys);
      Check(s.ok(), "BatchDelete", "", s);
    }
  }

  BlockAccesser& accesser_;
  BenchResult& result_;
  std::vector<LifecycleBlock> blocks_;
};

}  // namespace

void BlockAccessBench::Run() {
  if (options_.verify_lifecycle) {
    DaosLifecycleVerifier verifier(*accesser_, results_.back());
    verifier.Run(daos_options_, options_.daos_slice_id_base);
  } else {
    RunBenchmarks();
  }
  Finish();
}

void BlockAccessBench::Finish() {
  auto record = [this](const char* op, const Status& status) {
    if (!options_.verify_lifecycle) {
      if (status.ok()) return;
      results_.emplace_back().op_name = op;
    }
    ++results_.back().total_ops;
    if (!status.ok()) {
      ++results_.back().error_ops;
      std::cerr << op << " failed: " << status.ToString() << '\n';
    }
  };
  if (accesser_) {
    record("Stop", accesser_->Stop());
    accesser_.reset();
  }
  if (recycle_pending_) {
    recycle_pending_ = false;
    record("RecycleDaosFsData", RecycleDaosFsData(daos_options_));
  }
  if (options_.verify_lifecycle) {
    const auto& result = results_.back();
    std::cout << "verify_lifecycle " << (result.error_ops ? "FAIL" : "PASS")
              << " checks=" << result.total_ops
              << " failures=" << result.error_ops << '\n';
  }
}

void BlockAccessBench::RunBenchmarks() {
  std::cout << "Running benchmark..." << '\n';
  std::cout << "  Accesser type: " << AccesserType2Str(options_.accesser_type)
            << '\n';
  std::cout << "  Threads: " << options_.threads << '\n';
  std::cout << "  Num ops per thread: " << options_.num_ops_per_thread << '\n';
  if (options_.warmup_ops) {
    std::cout << "  Warmup ops per thread: " << options_.warmup_ops << '\n';
  }
  std::cout << "  Total ops: " << options_.num_ops << '\n';
  std::cout << "  Block size: " << options_.block_size << '\n';

  auto wait_start_barrier = [this]() {
    if (options_.start_at_epoch_ms == 0) return;
    auto now_ms = []() -> uint64_t {
      return static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count());
    };
    uint64_t cur = now_ms();
    if (options_.start_at_epoch_ms > cur + 3) {
      std::this_thread::sleep_for(
          std::chrono::milliseconds(options_.start_at_epoch_ms - cur - 2));
    }
    while (now_ms() < options_.start_at_epoch_ms) {
#if defined(__x86_64__) || defined(__i386__)
      __asm__ volatile("pause" ::: "memory");
#endif
    }
  };

  if (options_.warmup_ops == 0 && (options_.run_put || options_.run_async_put)) {
    wait_start_barrier();
  }

  if (options_.run_put) {
    std::cout << "\n--- PUT benchmark ---" << '\n';
    RunPutBench();
  }

  if (options_.run_async_put) {
    std::cout << "\n--- ASYNC PUT benchmark ---" << '\n';
    RunAsyncPutBench();
  }

  // 如果需要 prefill 数据，在测试开始前完成（不计入测试时间）
  if ((options_.run_get || options_.run_async_get || options_.run_range) &&
      !options_.skip_prefill) {
    auto s = PrefillDataForGet();
    if (!s.ok()) {
      auto& result = results_.emplace_back();
      result.op_name = "PREFILL";
      result.total_ops = result.error_ops = 1;
      std::cerr << "Prefill failed: " << s.ToString() << '\n';
      return;
    }
    // prefill 后可选延迟，让存储后端完成后台处理（如 MinIO flush 到磁盘）
    if (options_.prefill_delay_sec > 0) {
      std::cout << "Waiting " << options_.prefill_delay_sec
                << " seconds for storage backend to settle..." << '\n';
      std::this_thread::sleep_for(
          std::chrono::seconds(options_.prefill_delay_sec));
    }
  }

  if (options_.warmup_ops == 0 &&
      (options_.run_get || options_.run_async_get || options_.run_range) &&
      !options_.run_put && !options_.run_async_put) {
    wait_start_barrier();
  }

  if (options_.run_get) {
    std::cout << "\n--- GET benchmark ---" << '\n';
    RunGetBench();
  }

  if (options_.run_async_get) {
    std::cout << "\n--- ASYNC GET benchmark ---" << '\n';
    RunAsyncGetBench();
  }

  if (options_.run_range) {
    std::cout << "\n--- RANGE benchmark ---" << '\n';
    RunRangeBench();
  }

  std::cout << "\n=== RESULTS ===" << '\n';
  for (const auto& result : results_) {
    result.Print();
    std::cout << '\n';
  }
}

}  // namespace blockaccess
}  // namespace dingofs
