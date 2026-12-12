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

/*
 * test_libdingofs.cc — unit tests for the libdingofs C API
 *
 * Tests are divided into two groups:
 *
 *   Group 1 – No cluster required
 *     These tests exercise parameter validation, handle lifecycle, and
 *     conf_set / conf_get round-trips.  They run on any machine.
 *
 *   Group 2 – Cluster required
 *     Full I/O tests.  Skipped when DINGOFS_MDS_ADDRS is not set.
 */

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>

#include "libdingofs.h"
#include "client/vfs/data_buffer.h"
#include "common/io_buffer.h"

void SetNextFdForTest(uintptr_t h, int fd);
bool HasDirForTest(uintptr_t h, uint64_t dh);

namespace mock_binding {
using Handle = std::pair<uint64_t, uint64_t>;  // inode, backend handle
Handle LastHandle();
std::vector<std::string> History(Handle handle);
void FailFlush(uint64_t fh);
void FailRelease(uint64_t fh);
void BlockIo(bool block);
bool WaitForBlockedIo();
}  // namespace mock_binding

/* ============================================================================
 * Minimal test runner
 * ============================================================================ */

static int g_pass = 0;
static int g_fail = 0;
static int g_skip = 0;

#define PASS(name)  do { printf("[ PASS ] %s\n", (name)); ++g_pass; } while (0)
#define FAIL(name, msg) \
    do { printf("[ FAIL ] %s — %s\n", (name), (msg)); ++g_fail; } while (0)
#define SKIP(name, reason) \
    do { printf("[ SKIP ] %s — %s\n", (name), (reason)); ++g_skip; } while (0)

/* Assert helper: evaluates expr, fails the test and returns on mismatch. */
#define EXPECT_EQ(name, actual, expected)                               \
    do {                                                                \
        int _a = (int)(actual);                                         \
        int _e = (int)(expected);                                       \
        if (_a != _e) {                                                 \
            printf("[ FAIL ] %s — expected %d, got %d\n",              \
                   (name), _e, _a);                                     \
            ++g_fail;                                                   \
            return;                                                     \
        }                                                               \
    } while (0)

#define EXPECT_NE(name, actual, expected)                               \
    do {                                                                \
        if ((actual) == (expected)) {                                   \
            printf("[ FAIL ] %s — unexpected value %d\n",              \
                   (name), (int)(expected));                            \
            ++g_fail;                                                   \
            return;                                                     \
        }                                                               \
    } while (0)

#define EXPECT_LT(name, actual, val)                                    \
    do {                                                                \
        if ((actual) >= (val)) {                                        \
            printf("[ FAIL ] %s — expected < %d, got %d\n",            \
                   (name), (int)(val), (int)(actual));                  \
            ++g_fail;                                                   \
            return;                                                     \
        }                                                               \
    } while (0)

/* ============================================================================
 * Group 1: no cluster needed
 * ============================================================================ */

/* dingofs_new / dingofs_delete */
static void test_new_delete() {
    const char* name = "new_delete";
    uintptr_t h = dingofs_new();
    EXPECT_NE(name, h, 0u);
    dingofs_delete(h);
    PASS(name);
}

/* Calling dingofs_delete(0) must not crash. */
static void test_delete_null() {
    dingofs_delete(0);
    PASS("delete_null");
}

/* All functions with a handle parameter must return -EINVAL for h=0. */
static void test_null_handle() {
    const char* name = "null_handle_returns_EINVAL";

    EXPECT_EQ(name, dingofs_conf_set(0, "k", "v"),            -EINVAL);
    EXPECT_EQ(name, dingofs_conf_get(0, "k", NULL, 0),        -EINVAL);
    EXPECT_EQ(name, dingofs_mount(0, "addr", "fs", "/mnt"),   -EINVAL);
    EXPECT_EQ(name, dingofs_umount(0),                         -EINVAL);

    EXPECT_EQ(name, dingofs_open(0, "/f", O_RDONLY, 0),       -EINVAL);
    EXPECT_LT(name, dingofs_read(0, 1, NULL, 0),               0);
    EXPECT_LT(name, dingofs_write(0, 1, NULL, 0),              0);
    EXPECT_LT(name, dingofs_pread(0, 1, NULL, 0, 0),           0);
    EXPECT_LT(name, dingofs_pwrite(0, 1, NULL, 0, 0),          0);
    EXPECT_LT(name, (long)dingofs_lseek(0, 1, 0, SEEK_SET),   0);
    EXPECT_EQ(name, dingofs_flush(0, 1),                       -EINVAL);
    EXPECT_EQ(name, dingofs_fsync(0, 1, 0),                    -EINVAL);
    EXPECT_EQ(name, dingofs_close(0, 1),                       -EINVAL);
    EXPECT_EQ(name, dingofs_ftruncate(0, 1, 0),                -EINVAL);

    struct stat st;
    EXPECT_EQ(name, dingofs_stat(0, "/f", &st),                -EINVAL);
    EXPECT_EQ(name, dingofs_lstat(0, "/f", &st),               -EINVAL);
    EXPECT_EQ(name, dingofs_fstat(0, 1, &st),                  -EINVAL);
    EXPECT_EQ(name, dingofs_chmod(0, "/f", 0644),              -EINVAL);
    EXPECT_EQ(name, dingofs_chown(0, "/f", 0, 0),              -EINVAL);
    EXPECT_EQ(name, dingofs_truncate(0, "/f", 0),              -EINVAL);
    EXPECT_EQ(name, dingofs_utimes(0, "/f", NULL),             -EINVAL);
    EXPECT_EQ(name, dingofs_statfs(0, NULL),                   -EINVAL);

    EXPECT_EQ(name, dingofs_mkdir(0, "/d", 0755),              -EINVAL);
    EXPECT_EQ(name, dingofs_mkdirs(0, "/a/b", 0755),           -EINVAL);
    EXPECT_EQ(name, dingofs_rmdir(0, "/d"),                    -EINVAL);

    uint64_t dh = 0;
    EXPECT_EQ(name, dingofs_opendir(0, "/d", &dh),             -EINVAL);

    dingofs_dirent_t buf[4];
    EXPECT_LT(name, dingofs_readdir(0, 1, buf, 4),             0);
    EXPECT_EQ(name, dingofs_closedir(0, 1),                    -EINVAL);

    EXPECT_EQ(name, dingofs_rename(0, "/a", "/b"),             -EINVAL);
    EXPECT_EQ(name, dingofs_unlink(0, "/f"),                   -EINVAL);
    EXPECT_EQ(name, dingofs_link(0, "/a", "/b"),               -EINVAL);
    EXPECT_EQ(name, dingofs_symlink(0, "/t", "/l"),            -EINVAL);
    EXPECT_LT(name, dingofs_readlink(0, "/l", NULL, 0),        0);

    EXPECT_LT(name, dingofs_setxattr(0, "/f", "n", "v", 1, 0), 0);
    EXPECT_LT(name, dingofs_getxattr(0, "/f", "n", NULL, 0),   0);
    EXPECT_LT(name, dingofs_listxattr(0, "/f", NULL, 0),       0);
    EXPECT_EQ(name, dingofs_removexattr(0, "/f", "n"),         -EINVAL);

    PASS(name);
}

/* NULL path arguments must return -EINVAL. */
static void test_null_path() {
    const char* name = "null_path_returns_EINVAL";
    uintptr_t h = dingofs_new();

    EXPECT_EQ(name, dingofs_open(h, NULL, O_RDONLY, 0),          -EINVAL);
    EXPECT_EQ(name, dingofs_stat(h, NULL, NULL),                  -EINVAL);
    EXPECT_EQ(name, dingofs_lstat(h, NULL, NULL),                 -EINVAL);
    EXPECT_EQ(name, dingofs_chmod(h, NULL, 0644),                 -EINVAL);
    EXPECT_EQ(name, dingofs_chown(h, NULL, 0, 0),                 -EINVAL);
    EXPECT_EQ(name, dingofs_truncate(h, NULL, 0),                 -EINVAL);
    EXPECT_EQ(name, dingofs_utimes(h, NULL, NULL),                -EINVAL);
    EXPECT_EQ(name, dingofs_mkdir(h, NULL, 0755),                 -EINVAL);
    EXPECT_EQ(name, dingofs_mkdirs(h, NULL, 0755),                -EINVAL);
    EXPECT_EQ(name, dingofs_rmdir(h, NULL),                       -EINVAL);
    EXPECT_EQ(name, dingofs_rename(h, NULL, "/b"),                -EINVAL);
    EXPECT_EQ(name, dingofs_rename(h, "/a", NULL),                -EINVAL);
    EXPECT_EQ(name, dingofs_unlink(h, NULL),                      -EINVAL);
    EXPECT_EQ(name, dingofs_link(h, NULL, "/b"),                  -EINVAL);
    EXPECT_EQ(name, dingofs_link(h, "/a", NULL),                  -EINVAL);
    EXPECT_EQ(name, dingofs_symlink(h, NULL, "/l"),               -EINVAL);
    EXPECT_EQ(name, dingofs_symlink(h, "/t", NULL),               -EINVAL);
    EXPECT_LT(name, dingofs_setxattr(h, NULL, "n", "v", 1, 0),   0);
    EXPECT_LT(name, dingofs_setxattr(h, "/f", NULL, "v", 1, 0),  0);
    EXPECT_LT(name, dingofs_getxattr(h, NULL, "n", NULL, 0),      0);
    EXPECT_LT(name, dingofs_listxattr(h, NULL, NULL, 0),          0);
    EXPECT_EQ(name, dingofs_removexattr(h, NULL, "n"),            -EINVAL);
    EXPECT_EQ(name, dingofs_removexattr(h, "/f", NULL),           -EINVAL);

    dingofs_delete(h);
    PASS(name);
}

/* conf_set / conf_get round-trip for every well-known key. */
static void test_conf_roundtrip() {
    const char* name = "conf_roundtrip";
    uintptr_t h = dingofs_new();
    char buf[256];

    /* log.dir */
    EXPECT_EQ(name, dingofs_conf_set(h, "log.dir", "/tmp/test"), 0);
    EXPECT_EQ(name, dingofs_conf_get(h, "log.dir", buf, sizeof(buf)), 0);
    if (strcmp(buf, "/tmp/test") != 0) {
        FAIL(name, "log.dir mismatch");
        dingofs_delete(h);
        return;
    }

    /* log.level */
    EXPECT_EQ(name, dingofs_conf_set(h, "log.level", "WARNING"), 0);
    EXPECT_EQ(name, dingofs_conf_get(h, "log.level", buf, sizeof(buf)), 0);
    if (strcmp(buf, "WARNING") != 0) {
        FAIL(name, "log.level mismatch");
        dingofs_delete(h);
        return;
    }

    /* log.v */
    EXPECT_EQ(name, dingofs_conf_set(h, "log.v", "2"), 0);
    EXPECT_EQ(name, dingofs_conf_get(h, "log.v", buf, sizeof(buf)), 0);
    if (strcmp(buf, "2") != 0) {
        FAIL(name, "log.v mismatch");
        dingofs_delete(h);
        return;
    }

    dingofs_delete(h);
    PASS(name);
}

static void test_conf_init_glog() {
    const char* name = "conf_init_glog";
    uintptr_t h = dingofs_new();
    char value[8];
    for (const auto& c : {std::pair{"false", "false"}, {"1", "true"},
                          {"0", "false"}, {"true", "true"}}) {
        EXPECT_EQ(name, dingofs_conf_set(h, "init.glog", c.first), 0);
        EXPECT_EQ(name, dingofs_conf_get(h, "init_glog", value, sizeof(value)), 0);
        EXPECT_EQ(name, strcmp(value, c.second), 0);
    }
    EXPECT_EQ(name, dingofs_conf_set(h, "init_glog", "yes"), -EINVAL);
    EXPECT_EQ(name, dingofs_conf_get(h, "init.glog", value, sizeof(value)), 0);
    EXPECT_EQ(name, strcmp(value, "true"), 0);
    dingofs_delete(h);
    PASS(name);
}

/* conf_get with a too-small buffer must return -ERANGE. */
static void test_conf_erange() {
    const char* name = "conf_erange";
    uintptr_t h = dingofs_new();

    dingofs_conf_set(h, "log.dir", "/tmp/some/long/path");

    char small[3];
    EXPECT_EQ(name,
              dingofs_conf_get(h, "log.dir", small, sizeof(small)),
              -ERANGE);

    dingofs_delete(h);
    PASS(name);
}

/* conf_set with invalid log.v must return -EINVAL. */
static void test_conf_invalid_log_v() {
    const char* name = "conf_invalid_log_v";
    uintptr_t h = dingofs_new();

    EXPECT_EQ(name, dingofs_conf_set(h, "log.v", "notanumber"), -EINVAL);

    dingofs_delete(h);
    PASS(name);
}

/* Multiple independent instances must not interfere. */
static void test_multiple_instances() {
    const char* name = "multiple_instances";

    uintptr_t h1 = dingofs_new();
    uintptr_t h2 = dingofs_new();

    EXPECT_NE(name, h1, h2);

    /* Each instance has its own log.dir — writes must not bleed across. */
    dingofs_conf_set(h1, "log.dir", "/tmp/h1");
    dingofs_conf_set(h2, "log.dir", "/tmp/h2");

    char buf1[64], buf2[64];
    dingofs_conf_get(h1, "log.dir", buf1, sizeof(buf1));
    dingofs_conf_get(h2, "log.dir", buf2, sizeof(buf2));

    if (strcmp(buf1, "/tmp/h1") != 0 || strcmp(buf2, "/tmp/h2") != 0) {
        FAIL(name, "instance config leaked between handles");
        dingofs_delete(h1);
        dingofs_delete(h2);
        return;
    }

    dingofs_delete(h1);
    dingofs_delete(h2);
    PASS(name);
}

/* Operations on an invalid fd must return -EBADF. */
static void test_invalid_fd() {
    const char* name = "invalid_fd";
    uintptr_t h = dingofs_new();

    char buf[16];
    for (int fd : {-1, 0, 1, 2}) {
        EXPECT_EQ(name, dingofs_pread(h, fd, buf, sizeof(buf), 0), -EBADF);
        EXPECT_EQ(name, dingofs_pwrite(h, fd, buf, sizeof(buf), 0), -EBADF);
        EXPECT_EQ(name, dingofs_close(h, fd), -EBADF);
    }
    EXPECT_EQ(name, dingofs_read(h, 999, buf, sizeof(buf)),   -EBADF);
    EXPECT_EQ(name, dingofs_write(h, 999, buf, sizeof(buf)),  -EBADF);
    EXPECT_EQ(name, dingofs_flush(h, 999),                    -EBADF);
    EXPECT_EQ(name, dingofs_fsync(h, 999, 0),                 -EBADF);
    EXPECT_EQ(name, dingofs_close(h, 999),                    -EBADF);
    EXPECT_EQ(name, dingofs_ftruncate(h, 999, 0),             -EBADF);

    struct stat st;
    EXPECT_EQ(name, dingofs_fstat(h, 999, &st),               -EBADF);
    EXPECT_LT(name, (int)dingofs_lseek(h, 999, 0, SEEK_SET),  0);

    dingofs_delete(h);
    PASS(name);
}

// These tests link the in-memory BindingClient. Mount resets its filesystem.
struct MockMount {
    uintptr_t h = dingofs_new();
    int rc = dingofs_mount(h, "mock", "mockfs", "/mock");
    bool mounted = rc == 0;

    int Unmount() {
        mounted = false;
        return dingofs_umount(h);
    }
    ~MockMount() {
        if (mounted) Unmount();
        dingofs_delete(h);
    }
};

static void test_positioned_io_bounds() {
    const char* name = "positioned_io_bounds";
    MockMount fs;
    EXPECT_EQ(name, fs.rc, 0);
    int fd = dingofs_open(fs.h, "/file", O_CREAT | O_RDWR, 0600);
    EXPECT_EQ(name, fd >= 3, true);
    char byte = 'x';
    const size_t huge = static_cast<size_t>(SSIZE_MAX) + 1;
    EXPECT_EQ(name, dingofs_read(fs.h, fd, &byte, huge), -EINVAL);
    EXPECT_EQ(name, dingofs_write(fs.h, fd, &byte, huge), -EINVAL);
    EXPECT_EQ(name, dingofs_pread(fs.h, fd, &byte, 1, -1), -EINVAL);
    EXPECT_EQ(name, dingofs_pwrite(fs.h, fd, &byte, 1, -1), -EINVAL);
    EXPECT_EQ(name, dingofs_pread(fs.h, fd, &byte, huge, 0), -EINVAL);
    EXPECT_EQ(name, dingofs_pwrite(fs.h, fd, &byte, huge, 0), -EINVAL);

    EXPECT_EQ(name, dingofs_write(fs.h, fd, &byte, 1), 1);
    const off_t max_offset = std::numeric_limits<off_t>::max();
    EXPECT_EQ(name, dingofs_lseek(fs.h, fd, max_offset, SEEK_CUR), -EOVERFLOW);
    EXPECT_EQ(name, dingofs_lseek(fs.h, fd, max_offset, SEEK_END), -EOVERFLOW);
    EXPECT_EQ(name, dingofs_lseek(fs.h, fd, 0, SEEK_CUR), 1);
    EXPECT_EQ(name, dingofs_close(fs.h, fd), 0);
    PASS(name);
}

static void test_close_error_priority() {
    const char* name = "close_error_priority";
    MockMount fs;
    EXPECT_EQ(name, fs.rc, 0);
    for (bool fail_flush : {false, true}) {
        int fd = dingofs_open(fs.h, "/file", O_CREAT | O_RDWR, 0600);
        EXPECT_EQ(name, fd >= 3, true);
        auto file = mock_binding::LastHandle();
        mock_binding::FailRelease(file.second);
        if (fail_flush) mock_binding::FailFlush(file.second);
        EXPECT_EQ(name, dingofs_close(fs.h, fd), fail_flush ? -ENOSPC : -EIO);
        const std::vector<std::string> expected{"Flush", "Release"};
        EXPECT_EQ(name, mock_binding::History(file) == expected, true);
    }
    PASS(name);
}

static void test_concurrent_readdir() {
    const char* name = "concurrent_readdir";
    MockMount fs;
    EXPECT_EQ(name, fs.rc, 0);
    EXPECT_EQ(name, dingofs_mkdir(fs.h, "/a", 0700), 0);
    EXPECT_EQ(name, dingofs_mkdir(fs.h, "/b", 0700), 0);
    uint64_t dh;
    EXPECT_EQ(name, dingofs_opendir(fs.h, "/", &dh), 0);

    dingofs_dirent_t entries[2]{};
    int results[2];
    std::atomic<int> ready{0};
    auto read_one = [&](int i) {
        ++ready;
        while (ready.load() != 2) std::this_thread::yield();
        results[i] = dingofs_readdir(fs.h, dh, &entries[i], 1);
    };
    std::thread first(read_one, 0);
    std::thread second(read_one, 1);
    first.join();
    second.join();
    EXPECT_EQ(name, results[0], 1);
    EXPECT_EQ(name, results[1], 1);
    std::string names = std::string(entries[0].d_name) + entries[1].d_name;
    EXPECT_EQ(name, names == "ab" || names == "ba", true);
    EXPECT_EQ(name, dingofs_readdir(fs.h, dh, entries, 1), 0);
    EXPECT_EQ(name, dingofs_closedir(fs.h, dh), 0);
    PASS(name);
}

static void test_closedir_waits_for_readdir() {
    const char* name = "closedir_waits_for_readdir";
    MockMount fs;
    EXPECT_EQ(name, fs.rc, 0);
    EXPECT_EQ(name, dingofs_mkdir(fs.h, "/child", 0700), 0);
    uint64_t dh;
    EXPECT_EQ(name, dingofs_opendir(fs.h, "/", &dh), 0);
    auto dir = mock_binding::LastHandle();
    mock_binding::BlockIo(true);
    dingofs_dirent_t entry{};
    int nread, rc;
    std::thread reader([&] { nread = dingofs_readdir(fs.h, dh, &entry, 1); });
    bool entered = mock_binding::WaitForBlockedIo();
    std::thread closer([&] { rc = dingofs_closedir(fs.h, dh); });
    // Observe table removal without blocking on the active reader's mutex.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (HasDirForTest(fs.h, dh) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    bool removed = !HasDirForTest(fs.h, dh);
    auto before_resume = mock_binding::History(dir);
    mock_binding::BlockIo(false);
    reader.join();
    closer.join();

    EXPECT_EQ(name, entered && removed, true);
    EXPECT_EQ(name, before_resume.empty(), true);
    EXPECT_EQ(name, nread, 1);
    EXPECT_EQ(name, std::strcmp(entry.d_name, "child"), 0);
    EXPECT_EQ(name, rc, 0);
    const std::vector<std::string> expected{"ReadDir", "ReleaseDir"};
    EXPECT_EQ(name, mock_binding::History(dir) == expected, true);
    EXPECT_EQ(name, dingofs_readdir(fs.h, dh, &entry, 1), -EBADF);
    EXPECT_EQ(name, dingofs_closedir(fs.h, dh), -EBADF);
    PASS(name);
}

static void test_failed_open_unreserves_fd() {
    const char* name = "failed_open_unreserves_fd";
    MockMount fs;
    EXPECT_EQ(name, fs.rc, 0);
    constexpr int fd = 37;
    SetNextFdForTest(fs.h, fd);
    EXPECT_EQ(name, dingofs_open(fs.h, "/missing", O_RDONLY, 0), -ENOENT);
    SetNextFdForTest(fs.h, fd);
    EXPECT_EQ(name, dingofs_open(fs.h, "/file", O_CREAT | O_RDWR, 0600), fd);
    EXPECT_EQ(name, dingofs_close(fs.h, fd), 0);
    PASS(name);
}

static void test_fd_wrap_skips_occupied() {
    const char* name = "fd_wrap_skips_occupied";
    MockMount fs;
    EXPECT_EQ(name, fs.rc, 0);
    int held = dingofs_open(fs.h, "/file", O_CREAT | O_RDWR, 0600);
    EXPECT_EQ(name, held, 3);
    SetNextFdForTest(fs.h, INT_MAX);
    int fd_max = dingofs_open(fs.h, "/file", O_RDONLY, 0);
    int fd_wrapped = dingofs_open(fs.h, "/file", O_RDONLY, 0);
    EXPECT_EQ(name, fd_max, INT_MAX);
    EXPECT_EQ(name, fd_wrapped, 4);
    EXPECT_EQ(name, dingofs_lseek(fs.h, held, 0, SEEK_CUR), 0);
    EXPECT_EQ(name, dingofs_close(fs.h, fd_wrapped), 0);
    EXPECT_EQ(name, dingofs_close(fs.h, fd_max), 0);
    EXPECT_EQ(name, dingofs_close(fs.h, held), 0);
    PASS(name);
}

static void test_data_buffer_copy_to() {
    const char* name = "data_buffer_copy_to";
    dingofs::client::DataBuffer buffer;
    char dst[] = "#####";
    EXPECT_EQ(name, buffer.CopyTo(dst, 5), 0);
    buffer.RawIOBuffer()->IOBuf().append("abcd", 4);
    EXPECT_EQ(name, buffer.CopyTo(nullptr, 4), 0);
    EXPECT_EQ(name, buffer.CopyTo(dst, 0), 0);
    EXPECT_EQ(name, std::strcmp(dst, "#####"), 0);
    EXPECT_EQ(name, buffer.CopyTo(dst, 2), 2);
    EXPECT_EQ(name, std::strcmp(dst, "ab###"), 0);
    EXPECT_EQ(name, buffer.CopyTo(dst, 5), 4);
    EXPECT_EQ(name, std::strcmp(dst, "abcd#"), 0);
    PASS(name);
}

static void test_read_copy_bounds() {
    const char* name = "read_copy_bounds";
    MockMount fs;
    EXPECT_EQ(name, fs.rc, 0);
    int fd = dingofs_open(fs.h, "/data", O_CREAT | O_RDWR, 0600);
    EXPECT_EQ(name, fd >= 3, true);

    // Larger than an IOBuf backing block, with distinct data across blocks.
    std::string data(128 * 1024, '\0');
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<char>(i % 251);
    }
    EXPECT_EQ(name, dingofs_pwrite(fs.h, fd, data.data(), data.size(), 0),
              data.size());

    for (bool positional : {false, true}) {
        auto read_at = [&](std::string& dst, off_t off) {
            if (positional) {
                return dingofs_pread(fs.h, fd, dst.data(), dst.size(), off);
            }
            return dingofs_read(fs.h, fd, dst.data(), dst.size());
        };
        EXPECT_EQ(name, dingofs_lseek(fs.h, fd, 0, SEEK_SET), 0);
        std::string dst(data.size() + 32, '#');
        EXPECT_EQ(name, read_at(dst, 0), data.size());
        EXPECT_EQ(name, dst == data + std::string(32, '#'), true);

        std::fill(dst.begin(), dst.end(), '#');
        EXPECT_EQ(name, read_at(dst, data.size()), 0);
        EXPECT_EQ(name, dst == std::string(dst.size(), '#'), true);
    }
    EXPECT_EQ(name, dingofs_close(fs.h, fd), 0);
    PASS(name);
}

static void test_umount_retires_handles() {
    const char* name = "umount_retires_handles";
    const std::vector<std::string> file_calls{"Flush", "Release"};
    for (bool fail_flush : {false, true}) {
        MockMount fs;
        EXPECT_EQ(name, fs.rc, 0);
        int fd1 = dingofs_open(fs.h, "/file", O_CREAT | O_RDWR, 0600);
        auto file1 = mock_binding::LastHandle();
        int fd2 = dingofs_open(fs.h, "/file", O_RDONLY, 0);
        auto file2 = mock_binding::LastHandle();
        EXPECT_EQ(name, fd1 >= 3 && fd2 >= 3 && fd1 != fd2, true);
        EXPECT_EQ(name, dingofs_mkdir(fs.h, "/other", 0700), 0);
        uint64_t dh1, dh2;
        EXPECT_EQ(name, dingofs_opendir(fs.h, "/", &dh1), 0);
        auto dir1 = mock_binding::LastHandle();
        EXPECT_EQ(name, dingofs_opendir(fs.h, "/other", &dh2), 0);
        auto dir2 = mock_binding::LastHandle();
        dingofs_dirent_t dirent;
        EXPECT_EQ(name, dingofs_readdir(fs.h, dh1, &dirent, 1), 1);

        if (fail_flush) mock_binding::FailFlush(file1.second);
        EXPECT_EQ(name, fs.Unmount(), fail_flush ? -ENOSPC : 0);
        for (auto file : {file1, file2}) {
            EXPECT_EQ(name, mock_binding::History(file) == file_calls, true);
        }
        for (auto dir : {dir1, dir2}) {
            EXPECT_EQ(name, mock_binding::History(dir) ==
                                std::vector<std::string>{"ReleaseDir"}, true);
        }
        EXPECT_EQ(name, mock_binding::History({0, 0}) ==
                            std::vector<std::string>{"Stop"}, true);
        EXPECT_EQ(name, dingofs_lseek(fs.h, fd1, 0, SEEK_CUR), -EBADF);
        EXPECT_EQ(name, dingofs_lseek(fs.h, fd2, 0, SEEK_CUR), -EBADF);
        EXPECT_EQ(name, dingofs_readdir(fs.h, dh1, &dirent, 1), -EBADF);
        EXPECT_EQ(name, dingofs_readdir(fs.h, dh2, &dirent, 1), -EBADF);
    }
    PASS(name);
}

static void test_close_during_positioned_io() {
    const char* name = "close_during_positioned_io";
    MockMount fs;
    EXPECT_EQ(name, fs.rc, 0);
    int fd = dingofs_open(fs.h, "/shared", O_CREAT | O_RDWR, 0600);
    EXPECT_EQ(name, fd >= 3, true);
    EXPECT_EQ(name, dingofs_pwrite(fs.h, fd, "x", 1, 0), 1);

    constexpr int kThreads = 16;
    std::atomic<int> ready{0};
    std::atomic<bool> closed{false};
    std::atomic<int> errors{0};
    std::vector<std::thread> workers;
    for (int i = 0; i < kThreads; ++i) {
        workers.emplace_back([&, i] {
            char byte = 'x';
            auto io = [&] {
                return i % 2 == 0 ? dingofs_pread(fs.h, fd, &byte, 1, 0)
                                  : dingofs_pwrite(fs.h, fd, &byte, 1, 0);
            };
            if (io() != 1) ++errors;
            ++ready;
            while (!closed.load()) {
                ssize_t rc = io();
                if (rc == -EBADF) break;
                if (rc != 1 || byte != 'x') {
                    ++errors;
                    break;
                }
            }
        });
    }
    while (ready.load() != kThreads) std::this_thread::yield();
    int rc = dingofs_close(fs.h, fd);
    closed.store(true);
    for (auto& worker : workers) worker.join();

    EXPECT_EQ(name, rc, 0);
    EXPECT_EQ(name, errors.load(), 0);
    char byte;
    EXPECT_EQ(name, dingofs_pread(fs.h, fd, &byte, 1, 0), -EBADF);
    EXPECT_EQ(name, dingofs_pwrite(fs.h, fd, "x", 1, 0), -EBADF);
    PASS(name);
}

static void test_close_waits_for_blocked_read() {
    const char* name = "close_waits_for_blocked_read";
    MockMount fs;
    EXPECT_EQ(name, fs.rc, 0);
    int fd = dingofs_open(fs.h, "/file", O_CREAT | O_RDWR, 0600);
    EXPECT_EQ(name, fd >= 3, true);
    auto file = mock_binding::LastHandle();
    EXPECT_EQ(name, dingofs_pwrite(fs.h, fd, "x", 1, 0), 1);

    mock_binding::BlockIo(true);
    char byte = 0;
    ssize_t nread;
    std::thread reader([&] { nread = dingofs_pread(fs.h, fd, &byte, 1, 0); });
    bool entered = mock_binding::WaitForBlockedIo();
    int rc;
    std::thread closer([&] { rc = dingofs_close(fs.h, fd); });
    // EBADF proves close has removed the fd while the read is still in flight.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    off_t pos;
    while ((pos = dingofs_lseek(fs.h, fd, 0, SEEK_CUR)) != -EBADF &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    auto before_resume = mock_binding::History(file);
    mock_binding::BlockIo(false);
    reader.join();
    closer.join();

    EXPECT_EQ(name, entered, true);
    EXPECT_EQ(name, pos, -EBADF);
    EXPECT_EQ(name, before_resume.empty(), true);
    EXPECT_EQ(name, nread, 1);
    EXPECT_EQ(name, byte, 'x');
    EXPECT_EQ(name, rc, 0);
    const std::vector<std::string> expected{"Read", "Flush", "Release"};
    EXPECT_EQ(name, mock_binding::History(file) == expected, true);
    PASS(name);
}

/* Operations on an invalid dh must return -EBADF. */
static void test_invalid_dh() {
    const char* name = "invalid_dh";
    uintptr_t h = dingofs_new();

    dingofs_dirent_t buf[4];
    EXPECT_EQ(name, dingofs_readdir(h, 999, buf, 4),   -EBADF);
    EXPECT_EQ(name, dingofs_closedir(h, 999),           -EBADF);

    dingofs_delete(h);
    PASS(name);
}

/* readdir with count ≤ 0 must return -EINVAL. */
static void test_readdir_invalid_count() {
    const char* name = "readdir_invalid_count";
    uintptr_t h = dingofs_new();

    dingofs_dirent_t buf[4];
    EXPECT_EQ(name, dingofs_readdir(h, 1, buf,  0), -EINVAL);
    EXPECT_EQ(name, dingofs_readdir(h, 1, buf, -1), -EINVAL);

    dingofs_delete(h);
    PASS(name);
}

/* ============================================================================
 * Group 2: cluster-dependent (skipped when DINGOFS_MDS_ADDRS is unset)
 * ============================================================================ */

static void test_io_ops(const char* mds_addrs,
                            const char* fsname,
                            const char* mountpoint) {
    uintptr_t h = dingofs_new();
    dingofs_conf_set(h, "log.dir",   "/tmp/dingofs-test-log");
    dingofs_conf_set(h, "log.level", "WARNING");

    if (dingofs_mount(h, mds_addrs, fsname, mountpoint) != 0) {
        SKIP("io_ops", "mount failed — cluster may not be running");
        dingofs_delete(h);
        return;
    }

    const char* dir  = "/libdingofs_test_dir";
    const char* file = "/libdingofs_test_dir/data.bin";

    /* Declare all locals before any goto targets. */
    const char* payload = "dingofs-c-api-test";
    int         fd      = -1;
    ssize_t     wn, rn, lr, xn;
    struct stat st;
    char        rbuf[64];
    char        pbuf[4];
    char        newpath[128];
    char        lpath[128];
    char        lbuf[256];
    char        xbuf[16];
    uint64_t    dh  = 0;
    int         total = 0, n = 0;
    dingofs_dirent_t dbuf[16];

#define CK(expr, label)                                                 \
    do {                                                                \
        int _r = (int)(expr);                                           \
        if (_r < 0) {                                                   \
            printf("[ FAIL ] io_ops/%s  errno=%d (%s)\n",          \
                   (label), -_r, strerror(-_r));                        \
            ++g_fail;                                                   \
            dingofs_umount(h); dingofs_delete(h); return;              \
        }                                                               \
    } while (0)

    /* mkdir */
    CK(dingofs_mkdir(h, dir, 0755), "mkdir");

    /* write */
    fd = dingofs_open(h, file, O_WRONLY | O_CREAT, 0644);
    CK(fd, "open(write)");
    wn = dingofs_write(h, fd, payload, strlen(payload));
    if (wn != (ssize_t)strlen(payload)) {
        printf("[ FAIL ] io_ops/write  wrote %zd expected %zu\n",
               wn, strlen(payload));
        ++g_fail;
        dingofs_close(h, fd);
        goto cleanup;
    }
    CK(dingofs_close(h, fd), "close(write)");

    /* stat */
    CK(dingofs_stat(h, file, &st), "stat");
    if (st.st_size != (off_t)strlen(payload)) {
        printf("[ FAIL ] io_ops/stat_size  expected %zu got %ld\n",
               strlen(payload), (long)st.st_size);
        ++g_fail;
        goto cleanup;
    }

    /* read */
    fd = dingofs_open(h, file, O_RDONLY, 0);
    CK(fd, "open(read)");
    memset(rbuf, 0, sizeof(rbuf));
    rn = dingofs_read(h, fd, rbuf, sizeof(rbuf) - 1);
    if (rn != (ssize_t)strlen(payload) ||
        memcmp(rbuf, payload, strlen(payload)) != 0) {
        printf("[ FAIL ] io_ops/read  got %zd bytes: \"%s\"\n", rn, rbuf);
        ++g_fail;
        dingofs_close(h, fd);
        goto cleanup;
    }
    CK(dingofs_close(h, fd), "close(read)");

    /* pwrite / pread */
    fd = dingofs_open(h, file, O_RDWR, 0);
    CK(fd, "open(rdwr)");
    CK(dingofs_pwrite(h, fd, "XX", 2, 0), "pwrite");
    memset(pbuf, 0, sizeof(pbuf));
    CK(dingofs_pread(h, fd, pbuf, 2, 0), "pread");
    if (memcmp(pbuf, "XX", 2) != 0) {
        printf("[ FAIL ] io_ops/pread  got %.2s\n", pbuf);
        ++g_fail;
    }
    CK(dingofs_close(h, fd), "close(rdwr)");

    /* truncate */
    CK(dingofs_truncate(h, file, 4), "truncate");
    CK(dingofs_stat(h, file, &st), "stat after truncate");
    if (st.st_size != 4) {
        printf("[ FAIL ] io_ops/truncate_size  expected 4 got %ld\n",
               (long)st.st_size);
        ++g_fail;
    }

    /* rename */
    snprintf(newpath, sizeof(newpath), "%s/renamed.bin", dir);
    CK(dingofs_rename(h, file, newpath), "rename");

    /* symlink / readlink */
    snprintf(lpath, sizeof(lpath), "%s/link.bin", dir);
    CK(dingofs_symlink(h, newpath, lpath), "symlink");
    memset(lbuf, 0, sizeof(lbuf));
    lr = dingofs_readlink(h, lpath, lbuf, sizeof(lbuf) - 1);
    if (lr < 0) {
        printf("[ FAIL ] io_ops/readlink  errno=%d\n", (int)-lr);
        ++g_fail;
    }

    /* xattr */
    CK(dingofs_setxattr(h, newpath, "user.k", "val", 3, 0), "setxattr");
    memset(xbuf, 0, sizeof(xbuf));
    xn = dingofs_getxattr(h, newpath, "user.k", xbuf, sizeof(xbuf));
    if (xn != 3 || memcmp(xbuf, "val", 3) != 0) {
        printf("[ FAIL ] io_ops/getxattr  got %zd \"%.*s\"\n",
               xn, (int)xn, xbuf);
        ++g_fail;
    }
    CK(dingofs_removexattr(h, newpath, "user.k"), "removexattr");

    /* opendir / readdir */
    CK(dingofs_opendir(h, dir, &dh), "opendir");
    while ((n = dingofs_readdir(h, dh, dbuf, 16)) > 0) total += n;
    CK(n, "readdir");    /* n == 0 means EOF, which is fine */
    (void)total;
    CK(dingofs_closedir(h, dh), "closedir");

cleanup:
    /* clean up regardless of intermediate failures */
    dingofs_unlink(h, lpath);
    dingofs_unlink(h, newpath);
    dingofs_unlink(h, file);   /* in case rename was skipped */
    dingofs_rmdir(h,  dir);

    dingofs_umount(h);
    dingofs_delete(h);

    if (g_fail == 0)
        PASS("io_ops");

#undef CK
}

/* ============================================================================
 * Entry point
 * ============================================================================ */

int main(void) {
    printf("=== libdingofs unit tests ===\n\n");

    /* Group 1: no cluster */
    test_new_delete();
    test_delete_null();
    test_null_handle();
    test_null_path();
    test_conf_roundtrip();
    test_conf_init_glog();
    test_conf_erange();
    test_conf_invalid_log_v();
    test_multiple_instances();
    test_invalid_fd();
    test_failed_open_unreserves_fd();
    test_fd_wrap_skips_occupied();
    test_data_buffer_copy_to();
    test_read_copy_bounds();
    test_umount_retires_handles();
    test_close_during_positioned_io();
    test_close_waits_for_blocked_read();
    test_positioned_io_bounds();
    test_close_error_priority();
    test_concurrent_readdir();
    test_closedir_waits_for_readdir();
    test_invalid_dh();
    test_readdir_invalid_count();

    /* Group 2: I/O tests — always run against the in-memory mock.
     * When DINGOFS_MDS_ADDRS / DINGOFS_FS_NAME / DINGOFS_MOUNT_POINT are
     * set the same function is exercised against a real cluster. */
    const char* mds_addrs  = getenv("DINGOFS_MDS_ADDRS");
    const char* fsname     = getenv("DINGOFS_FS_NAME");
    const char* mountpoint = getenv("DINGOFS_MOUNT_POINT");

    test_io_ops(
        mds_addrs  ? mds_addrs  : "mock",
        fsname     ? fsname     : "mockfs",
        mountpoint ? mountpoint : "/mock"
    );

    printf("\n=== Results: %d passed, %d failed, %d skipped ===\n",
           g_pass, g_fail, g_skip);
    return g_fail > 0 ? 1 : 0;
}
