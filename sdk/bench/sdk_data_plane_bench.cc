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

#include <fcntl.h>
#include <gflags/gflags.h>
#include <pthread.h>
#include <sched.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <future>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "c/libdingofs.h"

DEFINE_string(bench_mds_addr, "memory://sdk_bench",
              "MetaURL or bare MDS addresses");
DEFINE_string(bench_fs_name, "sdk_bench", "Fallback filesystem name");
DEFINE_string(bench_mount_point, "/sdk_bench", "SDK mount label");
DEFINE_string(bench_dir, "/sdk_bench", "Directory for benchmark files");
DEFINE_string(bench_conf, "", "Client gflags configuration file");
DEFINE_string(bench_mode, "randread",
              "verify|randread|randwrite|seqread|seqwrite|mixed70r30w");
DEFINE_int32(bench_threads, 1, "Number of workers");
DEFINE_int32(bench_io_size_kb, 4, "Performance request size in KiB");
DEFINE_int32(bench_file_size_mb, 64, "Size per performance file in MiB");
DEFINE_int32(bench_duration_sec, 10, "Measurement duration in seconds");
DEFINE_int32(bench_warmup_sec, 2, "Unmeasured warmup duration in seconds");
DEFINE_bool(bench_shared_file, false,
            "Use one performance file for all workers");
DEFINE_bool(bench_shared_fd, false,
            "Use one open file descriptor for all performance workers");
DEFINE_bool(bench_fdatasync, false,
            "Sync data after each measured or warmup write");
DEFINE_string(bench_pin_cpus, "", "Worker CPU list, e.g. 0-7,64-71");
DEFINE_int32(bench_latency_stride, 17,
             "Sample every Nth successful request (0 disables percentiles)");
DEFINE_int32(bench_dummy_port, 0, "Override the dummy server port");
DEFINE_bool(bench_fake_blockstore, false, "Enable the fake block store");
DEFINE_bool(bench_direct_blockstore, false, "Enable the direct block store");
DEFINE_bool(bench_fake_access, false, "Enable fake block access");
DEFINE_bool(bench_fake_poller_access, false, "Enable fake poller access");
DEFINE_int32(bench_fake_poller_threads, 0, "Override fake poller thread count");
DEFINE_int32(bench_fake_poller_latency_us, -1, "Override fake poller latency");
DEFINE_bool(bench_inline_submit, false, "Enable inline submission");
DEFINE_bool(bench_inline_completion, false, "Enable inline completion");
DEFINE_int32(bench_prefetch_blocks, -1, "Override prefetch blocks");
DEFINE_int32(bench_read_buffer_mb, 0, "Override total read buffer MiB");
DEFINE_int32(bench_write_buffer_mb, 0, "Override total write buffer MiB");
DEFINE_string(bench_vfs_opt, "",
              "Additional comma-separated key=value options");
DEFINE_string(bench_log_dir, "/tmp", "SDK log directory");
DEFINE_string(bench_log_level, "WARNING", "SDK log level");
DEFINE_bool(bench_cleanup, true, "Remove files created by this run");

namespace {

using Clock = std::chrono::steady_clock;
using Bytes = std::vector<char>;
constexpr size_t kKiB = 1024;
constexpr size_t kMiB = kKiB * kKiB;
constexpr size_t kBlock = 4 * kKiB;
constexpr int kReadOnly = O_RDONLY | O_NOATIME;

void Check(int rc, const std::string& operation) {
  if (rc < 0) throw std::runtime_error(operation + " rc=" + std::to_string(rc));
}

std::string GetOption(uintptr_t h, const std::string& key) {
  char value[16];
  Check(dingofs_conf_get(h, key.c_str(), value, sizeof(value)),
        "dingofs_conf_get " + key);
  return value;
}

std::map<std::string, std::string> Configure(uintptr_t h) {
  std::map<std::string, std::string> expected;
  if (!FLAGS_bench_conf.empty()) {
    Check(dingofs_conf_load(h, FLAGS_bench_conf.c_str()),
          "load " + FLAGS_bench_conf);
  }
  auto set = [h, &expected](const std::string& key, const std::string& value) {
    Check(dingofs_conf_set(h, key.c_str(), value.c_str()),
          "dingofs_conf_set " + key + "=" + value);
    // Record the canonical boolean, including any later bench_vfs_opt override.
    if (key == "vfs_inline_submit" || key == "vfs_inline_completion" ||
        key == "vfs_direct_block_store" || key == "vfs_use_fake_block_store") {
      expected[key] = GetOption(h, key);
    }
  };
  set("log.dir", FLAGS_bench_log_dir);
  set("log.level", FLAGS_bench_log_level);
  if (FLAGS_bench_dummy_port > 0)
    set("vfs_dummy_server_port", std::to_string(FLAGS_bench_dummy_port));
  auto set_switch = [&](const char* flag, const char* key) {
    const auto info = gflags::GetCommandLineFlagInfoOrDie(flag);
    if (!info.is_default) set(key, info.current_value);
  };
  set_switch("bench_fake_blockstore", "vfs_use_fake_block_store");
  set_switch("bench_direct_blockstore", "vfs_direct_block_store");
  if (FLAGS_bench_direct_blockstore) {
    set("cache_store", "none");
    set("enable_stage", "false");
  }
  if (FLAGS_bench_fake_access) set("use_fake_block_access", "true");
  if (FLAGS_bench_fake_poller_access) set("use_fake_poller_accesser", "true");
  if (FLAGS_bench_fake_poller_threads > 0)
    set("fake_poller_threads", std::to_string(FLAGS_bench_fake_poller_threads));
  if (FLAGS_bench_fake_poller_latency_us >= 0)
    set("fake_poller_latency_us",
        std::to_string(FLAGS_bench_fake_poller_latency_us));
  set_switch("bench_inline_submit", "vfs_inline_submit");
  set_switch("bench_inline_completion", "vfs_inline_completion");
  if (FLAGS_bench_prefetch_blocks >= 0)
    set("vfs_prefetch_blocks", std::to_string(FLAGS_bench_prefetch_blocks));
  if (FLAGS_bench_read_buffer_mb > 0)
    set("vfs_read_buffer_total_mb", std::to_string(FLAGS_bench_read_buffer_mb));
  if (FLAGS_bench_write_buffer_mb > 0)
    set("vfs_write_buffer_total_mb",
        std::to_string(FLAGS_bench_write_buffer_mb));

  const auto& opts = FLAGS_bench_vfs_opt;
  if (!opts.empty()) {
    size_t pos = 0;
    for (;;) {
      size_t end = opts.find(',', pos);
      auto item = opts.substr(pos, end - pos);
      size_t eq = item.find('=');
      if (eq == std::string::npos || eq == 0) {
        throw std::runtime_error("invalid bench_vfs_opt entry: " + item);
      }
      set(item.substr(0, eq), item.substr(eq + 1));
      if (end == std::string::npos) break;
      pos = end + 1;
    }
  }
  return expected;
}

void CheckBytes(ssize_t rc, size_t expected, const std::string& file,
                size_t offset, const char* operation) {
  if (rc != static_cast<ssize_t>(expected)) {
    throw std::runtime_error(
        file + " " + operation + " offset=" + std::to_string(offset) +
        " expected=" + std::to_string(expected) + " rc=" + std::to_string(rc));
  }
}

struct File {
  uintptr_t h;
  std::string path;
  int fd;
  File(uintptr_t h, const std::string& path, int flags)
      : h(h), path(path), fd(dingofs_open(h, path.c_str(), flags, 0644)) {
    Check(fd, "open " + path);
  }
  File(File&& other) noexcept
      : h(other.h),
        path(std::move(other.path)),
        fd(std::exchange(other.fd, -1)) {}
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  ~File() {
    if (fd >= 0) dingofs_close(h, fd);
  }
  void Close() {
    Check(dingofs_close(h, std::exchange(fd, -1)), "close " + path);
  }
  void Flush() { Check(dingofs_flush(h, fd), "flush " + path); }
  void Reopen(int flags = kReadOnly) {
    Flush();
    Close();
    fd = dingofs_open(h, path.c_str(), flags, 0);
    Check(fd, "reopen " + path);
  }
  void Read(size_t off, char* buf, size_t len) const {
    CheckBytes(dingofs_pread(h, fd, buf, len, off), len, path, off, "pread");
  }
  void Write(size_t off, const char* buf, size_t len) const {
    CheckBytes(dingofs_pwrite(h, fd, buf, len, off), len, path, off, "pwrite");
  }
};

// Track the files created by this run, including files from a failed case.
struct Workspace {
  uintptr_t h;
  std::string dir;
  bool created_dir = false;
  std::mutex mu;
  std::vector<std::string> files;

  Workspace(uintptr_t handle, std::string directory)
      : h(handle), dir(std::move(directory)) {
    struct stat st {};
    int rc = dingofs_stat(h, dir.c_str(), &st);
    if (rc == -ENOENT) {
      Check(dingofs_mkdirs(h, dir.c_str(), 0755), "mkdir " + dir);
      created_dir = true;
    } else {
      Check(rc, "stat " + dir);
      if (!S_ISDIR(st.st_mode))
        throw std::runtime_error("expected directory: " + dir);
    }
  }
  std::string Path(const std::string& name) const { return dir + "/" + name; }
  File Create(const std::string& name) {
    auto path = Path(name);
    struct stat st {};
    int rc = dingofs_stat(h, path.c_str(), &st);
    if (rc == 0)
      throw std::runtime_error("benchmark file already exists: " + path);
    if (rc != -ENOENT) Check(rc, "stat " + path);
    File file(h, path, O_RDWR | O_CREAT | O_EXCL);
    std::lock_guard lock(mu);
    files.push_back(path);
    return file;
  }
  ~Workspace() { Cleanup(); }

  // Attempt every removal even when an earlier one fails. Explicit callers
  // check the result, while unwinding preserves the original I/O error.
  int Cleanup() {
    if (!FLAGS_bench_cleanup) return 0;
    int error = 0;
    auto record = [&](int rc, const std::string& path) {
      if (rc < 0 && rc != -ENOENT) {
        std::fprintf(stderr, "remove %s rc=%d\n", path.c_str(), rc);
        error = rc;
      }
    };
    for (const auto& path : files)
      record(dingofs_unlink(h, path.c_str()), path);
    files.clear();
    if (std::exchange(created_dir, false))
      record(dingofs_rmdir(h, dir.c_str()), dir);
    return error;
  }
};

constexpr uint64_t kGoldenRatio = 0x9e3779b97f4a7c15ULL;
uint64_t SplitMix64(uint64_t x) {
  x += kGoldenRatio;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

void FillPattern(uint64_t file_id, uint64_t file_offset, uint64_t epoch,
                 char* buf, size_t len) {
  while (len > 0) {
    uint64_t word = SplitMix64((file_id << 40) ^ (epoch << 28) ^
                               ((file_offset / 8) * kGoldenRatio));
    const size_t skip = file_offset % 8;
    const size_t count = std::min(len, 8 - skip);
    for (size_t i = 0; i < count; ++i) {
      buf[i] = static_cast<char>(word >> (8 * (skip + i)));
    }
    file_offset += count;
    buf += count;
    len -= count;
  }
}

bool VerifyPattern(const std::string& path, size_t off, const char* expected,
                   const char* actual, size_t len) {
  auto mismatch = std::mismatch(expected, expected + len, actual);
  if (mismatch.first == expected + len) return true;
  std::fprintf(stderr, "file=%s offset=%zu expected_hex=%02x actual_hex=%02x\n",
               path.c_str(), off + (mismatch.first - expected),
               static_cast<unsigned char>(*mismatch.first),
               static_cast<unsigned char>(*mismatch.second));
  return false;
}

void ReadAndCompare(const File& f, size_t off, const char* expected,
                    Bytes& actual) {
  f.Read(off, actual.data(), actual.size());
  if (!VerifyPattern(f.path, off, expected, actual.data(), actual.size())) {
    throw std::runtime_error("data mismatch");
  }
}

void VerifyImage(const File& f, const Bytes& expected) {
  Bytes actual(kBlock);
  for (size_t off = 0; off < expected.size(); off += actual.size()) {
    ReadAndCompare(f, off, expected.data() + off, actual);
  }
}

void Aligned(Workspace& ws) {
  File f = ws.Create("aligned");
  Bytes image(8 * kMiB);
  FillPattern(1, 0, 1, image.data(), image.size());
  for (size_t off = 0; off < image.size(); off += kBlock) {
    f.Write(off, image.data() + off, kBlock);
  }
  f.Reopen();
  std::mt19937_64 rng(1);
  for (size_t len : {kBlock, 128 * kKiB}) {
    Bytes actual(len);
    std::vector<size_t> blocks(image.size() / len);
    std::iota(blocks.begin(), blocks.end(), 0);
    for (int pass = 0; pass < 2; ++pass) {
      if (pass) std::shuffle(blocks.begin(), blocks.end(), rng);
      for (size_t block : blocks) {
        size_t off = block * len;
        ReadAndCompare(f, off, image.data() + off, actual);
      }
    }
  }
  f.Close();
}

void WriteRange(const File& f, Bytes& image, uint64_t id, size_t off,
                size_t len, uint64_t epoch) {
  FillPattern(id, off, epoch, image.data() + off, len);
  f.Write(off, image.data() + off, len);
}

void Unaligned(Workspace& ws) {
  File f = ws.Create("unaligned");
  Bytes image(6 * kMiB);
  WriteRange(f, image, 2, 0, image.size(), 1);
  for (auto [off, len] :
       {std::pair{13, 4093}, {65520, 65549}, {4194290, 131083}}) {
    WriteRange(f, image, 2, off, len, 2);
  }
  f.Reopen();
  VerifyImage(f, image);
  f.Close();
}

void CrossChunk(Workspace& ws) {
  File f = ws.Create("cross_chunk");
  constexpr size_t start = 64 * kMiB - 128 * kKiB;
  Bytes image(256 * kKiB);
  for (int epoch : {1, 2}) {
    FillPattern(3, start, epoch, image.data(), image.size());
    if (epoch == 1) {
      f.Write(start, image.data(), image.size());
    } else {
      // Offset the 4K grid by half a page so one request straddles 64 MiB.
      size_t pos = 0;
      while (pos < image.size()) {
        size_t len =
            std::min(pos == 0 ? kBlock / 2 : kBlock, image.size() - pos);
        f.Write(start + pos, image.data() + pos, len);
        pos += len;
      }
    }
    f.Reopen();
    for (size_t len : {kBlock, 64 * kKiB, image.size()}) {
      Bytes actual(len);
      for (size_t pos = 0; pos < image.size(); pos += len) {
        ReadAndCompare(f, start + pos, image.data() + pos, actual);
      }
    }
    if (epoch == 1) f.Reopen(O_RDWR);
  }
  f.Close();
}

void Overwrites(Workspace& ws) {
  File f = ws.Create("overwrites");
  Bytes image(8 * kMiB);
  WriteRange(f, image, 4, 0, image.size(), 1);
  std::mt19937_64 rng(4);
  for (int i = 0; i < 200; ++i) {
    size_t len = 1 + rng() % (192 * kKiB);
    if (i == 0) len = 1;
    if (i == 1) len = 192 * kKiB;
    size_t off = rng() % (image.size() - len + 1);
    WriteRange(f, image, 4, off, len, i + 2);
  }
  f.Reopen();
  VerifyImage(f, image);
  f.Close();
}

// Release ready workers together. A setup error must also wake any peers
// already at the barrier, including when the OS cannot start another thread.
class StartBarrier {
 public:
  explicit StartBarrier(int workers) : remaining_(workers) {}
  Clock::time_point Wait() {
    std::unique_lock lock(mu_);
    if (--remaining_ == 0) {
      start_ = Clock::now();
      cv_.notify_all();
    }
    cv_.wait(lock, [&] { return remaining_ == 0 || error_; });
    if (error_) std::rethrow_exception(error_);
    return start_;
  }

  void Cancel(std::exception_ptr error) {
    std::lock_guard lock(mu_);
    if (!error_) error_ = error;
    cv_.notify_all();
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  int remaining_;
  Clock::time_point start_;
  std::exception_ptr error_;
};

template <typename Work>
void Parallel(int n, Work work) {
  StartBarrier barrier(n);
  std::vector<std::future<void>> workers;
  workers.reserve(n);
  try {
    for (int i = 0; i < n; ++i) {
      workers.emplace_back(std::async(std::launch::async, [&, i] {
        try {
          work(i, barrier);
        } catch (...) {
          barrier.Cancel(std::current_exception());
          throw;
        }
      }));
    }
    for (auto& worker : workers) worker.get();
  } catch (...) {
    barrier.Cancel(std::current_exception());
    throw;
  }
}

void MixedCorrectness(Workspace& ws) {
  const int threads = std::max(4, FLAGS_bench_threads);
  constexpr size_t blocks = 1024;
  std::vector<std::array<uint32_t, blocks>> epochs(threads);
  auto name = [](int tid) { return "mixed_" + std::to_string(tid); };

  Parallel(threads, [&](int tid, StartBarrier& barrier) {
    File f = ws.Create(name(tid));
    Bytes initial(blocks * kBlock);
    const uint64_t id = 5ULL + tid;
    epochs[tid].fill(1);
    WriteRange(f, initial, id, 0, initial.size(), 1);
    f.Flush();
    Bytes expected(kBlock), actual(kBlock);
    std::mt19937_64 rng(id);
    barrier.Wait();
    for (int i = 0; i < 2000; ++i) {
      size_t block = rng() % blocks;
      size_t off = block * kBlock;
      auto& epoch = epochs[tid][block];
      if (rng() % 100 < 70) {
        FillPattern(id, off, epoch, expected.data(), kBlock);
        ReadAndCompare(f, off, expected.data(), actual);
      } else {
        FillPattern(id, off, ++epoch, expected.data(), kBlock);
        f.Write(off, expected.data(), kBlock);
      }
      if ((i + 1) % 100 == 0) f.Flush();
    }
    f.Close();
  });

  Bytes expected(kBlock), actual(kBlock);
  for (int tid = 0; tid < threads; ++tid) {
    File f(ws.h, ws.Path(name(tid)), kReadOnly);
    for (size_t block = 0; block < blocks; ++block) {
      size_t off = block * kBlock;
      FillPattern(5ULL + tid, off, epochs[tid][block], expected.data(), kBlock);
      ReadAndCompare(f, off, expected.data(), actual);
    }
    f.Close();
  }
}

void Lifecycle(Workspace& ws) {
  File f = ws.Create("lifecycle");
  Bytes image(2 * kBlock);
  WriteRange(f, image, 6, 0, image.size(), 1);
  f.Flush();
  for (int round = 0; round < 16; ++round) {
    const int fd = f.fd;
    // Writers operate on the second block, readers validate the first.
    FillPattern(6, kBlock, round + 2, image.data() + kBlock, kBlock);
    Parallel(3, [&](int tid, StartBarrier& barrier) {
      if (tid == 2) {
        barrier.Wait();
        f.Close();
        return;
      }
      Bytes actual(kBlock);
      for (int i = 0;; ++i) {
        ssize_t rc = tid == 0
                         ? dingofs_pread(ws.h, fd, actual.data(), kBlock, 0)
                         : dingofs_pwrite(ws.h, fd, image.data() + kBlock,
                                          kBlock, kBlock);
        if (i > 0 && rc == -EBADF) break;
        CheckBytes(rc, kBlock, f.path, tid * kBlock, tid ? "pwrite" : "pread");
        if (tid == 0 &&
            !VerifyPattern(f.path, 0, image.data(), actual.data(), kBlock)) {
          throw std::runtime_error("data mismatch during close");
        }
        if (i == 0) barrier.Wait();
      }
    });
    File check(ws.h, f.path, kReadOnly);
    VerifyImage(check, image);
    check.Close();
    if (round < 15) {
      f.fd = dingofs_open(ws.h, f.path.c_str(), O_RDWR, 0);
      Check(f.fd, "open " + f.path);
    }
  }
}

void Verify(Workspace& ws) {
  struct Case {
    const char* name;
    void (*run)(Workspace&);
  };
  for (auto test : {Case{"aligned_seq_and_rand_4k", Aligned},
                    {"unaligned_odd_boundaries", Unaligned},
                    {"cross_64mb_chunk_boundary", CrossChunk},
                    {"partial_and_overlapping_overwrites", Overwrites},
                    {"concurrent_mixed_70r30w_correctness", MixedCorrectness},
                    {"concurrent_io_and_close_lifecycle", Lifecycle}}) {
    try {
      test.run(ws);
      std::cout << "[ PASS ] " << test.name << std::endl;
    } catch (...) {
      std::cerr << "[ FAIL ] " << test.name << '\n';
      throw;
    }
  }
}

std::vector<int> ParseCpus(const std::string& list) {
  std::vector<int> cpus;
  if (list.empty()) return cpus;
  const char* pos = list.data();
  const char* end = pos + list.size();
  auto number = [&] {
    int cpu = -1;
    auto result = std::from_chars(pos, end, cpu);
    if (result.ec != std::errc{} || cpu < 0 || cpu >= CPU_SETSIZE)
      throw std::runtime_error("invalid CPU list: " + list);
    pos = result.ptr;
    return cpu;
  };
  for (;;) {
    int first = number(), last = first;
    if (pos != end && *pos == '-') {
      ++pos;
      last = number();
      if (last < first)
        throw std::runtime_error("descending CPU range: " + list);
    }
    for (int cpu = first; cpu <= last; ++cpu) cpus.push_back(cpu);
    if (pos == end) return cpus;
    if (*pos++ != ',') throw std::runtime_error("invalid CPU list: " + list);
  }
}

uint64_t NextRandom(uint64_t& state) {
  state ^= state >> 12;
  state ^= state << 25;
  state ^= state >> 27;
  return state * 2685821657736338717ULL;
}

struct Stats {
  uint64_t read_ops = 0, write_ops = 0, bytes = 0, errors = 0;
  std::chrono::nanoseconds latency{0};
  std::vector<int64_t> samples;
  double wall_s = 0;
};

enum class Mode { kVerify, kRandRead, kRandWrite, kSeqRead, kSeqWrite, kMixed };

Mode ParseMode(const std::string& mode) {
  if (mode == "verify") return Mode::kVerify;
  if (mode == "randread") return Mode::kRandRead;
  if (mode == "randwrite") return Mode::kRandWrite;
  if (mode == "seqread") return Mode::kSeqRead;
  if (mode == "seqwrite") return Mode::kSeqWrite;
  if (mode == "mixed70r30w") return Mode::kMixed;
  throw std::runtime_error("unknown bench_mode: " + mode);
}

Stats Benchmark(Workspace& ws, Mode mode, const std::vector<int>& cpus) {
  const bool read_only = mode == Mode::kRandRead || mode == Mode::kSeqRead;
  const bool sequential = mode == Mode::kSeqRead || mode == Mode::kSeqWrite;
  const size_t io_size = FLAGS_bench_io_size_kb * kKiB;
  const size_t file_size = FLAGS_bench_file_size_mb * kMiB;
  const size_t blocks = file_size / io_size;
  const int threads = FLAGS_bench_threads;
  const bool shared_file = FLAGS_bench_shared_file || FLAGS_bench_shared_fd;
  auto name = [shared_file](int i) {
    return shared_file ? "shared_data" : "t_" + std::to_string(i);
  };

  Bytes seed(kMiB);
  FillPattern(0, 0, 0, seed.data(), seed.size());
  for (int i = 0; i < (shared_file ? 1 : threads); ++i) {
    File f = ws.Create(name(i));
    if (mode != Mode::kSeqWrite) {
      for (size_t off = 0; off < file_size; off += seed.size()) {
        f.Write(off, seed.data(), seed.size());
      }
      f.Flush();
    }
    f.Close();
  }

  const int flags = read_only ? kReadOnly : O_RDWR;
  std::optional<File> shared;
  if (FLAGS_bench_shared_fd) shared.emplace(ws.h, ws.Path(name(0)), flags);
  std::vector<Stats> results(threads);
  Parallel(threads, [&](int tid, StartBarrier& barrier) {
    if (!cpus.empty()) {
      int cpu = cpus[tid % cpus.size()];
      cpu_set_t mask;
      CPU_ZERO(&mask);
      CPU_SET(cpu, &mask);
      Check(-pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask),
            "pin worker to CPU " + std::to_string(cpu));
    }
    std::optional<File> own;
    if (!shared) own.emplace(ws.h, ws.Path(name(tid)), flags);
    const File& f = shared ? *shared : *own;
    Stats stats;
    Bytes buf(io_size, 'A' + tid % 26);
    uint64_t rng = SplitMix64(tid + 1);
    size_t block = 0;
    auto start = barrier.Wait() + std::chrono::seconds(FLAGS_bench_warmup_sec);
    auto stop = start + std::chrono::seconds(FLAGS_bench_duration_sec);
    auto finished = start;
    const auto stride = FLAGS_bench_latency_stride;
    for (;;) {
      bool read =
          read_only || (mode == Mode::kMixed && NextRandom(rng) % 100 < 70);
      if (!sequential) block = NextRandom(rng) % blocks;
      size_t off = block * io_size;
      if (sequential && ++block == blocks) block = 0;
      auto before = Clock::now();
      if (before >= stop) break;
      ssize_t rc = read ? dingofs_pread(ws.h, f.fd, buf.data(), io_size, off)
                        : dingofs_pwrite(ws.h, f.fd, buf.data(), io_size, off);
      if (!read && rc == static_cast<ssize_t>(io_size) &&
          FLAGS_bench_fdatasync) {
        int sync = dingofs_fsync(ws.h, f.fd, 1);
        if (sync < 0) rc = sync;
      }
      finished = Clock::now();
      if (before < start) {
        CheckBytes(rc, io_size, f.path, off,
                   read ? "warmup pread" : "warmup pwrite/fsync");
        continue;
      }
      if (rc != static_cast<ssize_t>(io_size)) {
        if (stats.errors++ == 0)
          std::fprintf(stderr, "%s %s offset=%zu size=%zu rc=%zd\n",
                       f.path.c_str(), read ? "pread" : "pwrite/fsync", off,
                       io_size, rc);
      } else {
        ++(read ? stats.read_ops : stats.write_ops);
        stats.bytes += io_size;
        auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            finished - before);
        stats.latency += elapsed;
        if (stride && stats.samples.size() < 250000 &&
            (stats.read_ops + stats.write_ops - 1) % stride == 0) {
          stats.samples.push_back(elapsed.count());
        }
      }
    }
    stats.wall_s =
        std::chrono::duration<double>(std::max(stop, finished) - start).count();
    if (own) own->Close();
    results[tid] = std::move(stats);
  });

  if (shared) shared->Close();

  Stats total;
  for (const auto& s : results) {
    total.read_ops += s.read_ops;
    total.write_ops += s.write_ops;
    total.bytes += s.bytes;
    total.errors += s.errors;
    total.latency += s.latency;
    total.samples.insert(total.samples.end(), s.samples.begin(),
                         s.samples.end());
    total.wall_s = std::max(total.wall_s, s.wall_s);
  }
  return total;
}

void PrintResult(Stats& s) {
  std::sort(s.samples.begin(), s.samples.end());
  auto percentile = [&](size_t p) {
    if (s.samples.empty()) return 0.0;
    return s.samples[(p * s.samples.size() - 1) / 100] / 1000.0;
  };
  auto ops = s.read_ops + s.write_ops;
  std::cout << std::fixed << std::setprecision(3)
            << "RESULT mode=" << FLAGS_bench_mode
            << " threads=" << FLAGS_bench_threads
            << " io_kb=" << FLAGS_bench_io_size_kb
            << " shared=" << (FLAGS_bench_shared_file || FLAGS_bench_shared_fd)
            << " shared_fd=" << FLAGS_bench_shared_fd
            << " fdatasync=" << FLAGS_bench_fdatasync << " wall_s=" << s.wall_s
            << " ops=" << ops << " iops=" << ops / s.wall_s
            << " read_iops=" << s.read_ops / s.wall_s
            << " write_iops=" << s.write_ops / s.wall_s
            << " bw_mibs=" << s.bytes / s.wall_s / kMiB
            << " avg_us=" << (ops ? s.latency.count() / 1000.0 / ops : 0)
            << " p50_us=" << percentile(50) << " p95_us=" << percentile(95)
            << " p99_us=" << percentile(99) << " errors=" << s.errors << '\n';
}

int Run() {
  const auto mode = ParseMode(FLAGS_bench_mode);
  auto cpus = ParseCpus(FLAGS_bench_pin_cpus);
  if (FLAGS_bench_threads <= 0 || FLAGS_bench_dir.empty() ||
      FLAGS_bench_dir[0] != '/')
    throw std::runtime_error(
        "bench_threads must be positive and bench_dir absolute");
  if (mode != Mode::kVerify &&
      (FLAGS_bench_io_size_kb <= 0 || FLAGS_bench_file_size_mb <= 0 ||
       FLAGS_bench_file_size_mb * kMiB < FLAGS_bench_io_size_kb * kKiB ||
       FLAGS_bench_duration_sec <= 0 || FLAGS_bench_warmup_sec < 0 ||
       FLAGS_bench_latency_stride < 0)) {
    throw std::runtime_error(
        "invalid performance size, duration, warmup, or latency stride");
  }
  uintptr_t h = dingofs_new();
  if (!h) throw std::runtime_error("dingofs_new failed");
  bool mounted = false;
  Stats result;
  try {
    const auto expected = Configure(h);
    Check(dingofs_mount(h, FLAGS_bench_mds_addr.c_str(),
                        FLAGS_bench_fs_name.c_str(),
                        FLAGS_bench_mount_point.c_str()),
          "mount " + FLAGS_bench_mds_addr);
    mounted = true;
    for (const auto& [key, value] : expected) {
      const auto actual = GetOption(h, key);
      if (actual != value) {
        throw std::runtime_error(key + " expected=" + value +
                                 " actual=" + actual);
      }
    }
    Workspace ws(h, FLAGS_bench_dir);
    if (mode == Mode::kVerify) {
      Verify(ws);
    } else {
      result = Benchmark(ws, mode, cpus);
    }
    Check(ws.Cleanup(), "clean up " + ws.dir);
    mounted = false;
    Check(dingofs_umount(h), "unmount");
  } catch (...) {
    if (mounted) dingofs_umount(h);
    dingofs_delete(h);
    throw;
  }
  dingofs_delete(h);
  if (mode != Mode::kVerify) PrintResult(result);
  return result.errors ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  gflags::ParseCommandLineFlags(&argc, &argv, true);
  try {
    return Run();
  } catch (const std::exception& e) {
    std::cerr << "sdk_data_plane_bench: " << e.what() << '\n';
    return 1;
  }
}
