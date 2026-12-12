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
 * test_binding_logging.cc
 *
 * Group 1 — init_glog ownership (2 cases)
 *   init_glog=true  : BindingClient calls Logger::Init(), shuts down on Stop()
 *   init_glog=false : BindingClient leaves glog untouched
 *
 * Group 2 — log_dir priority (3 cases, all with init_glog=true)
 *   explicit log_dir  : logs written to config.log_dir
 *   conf_file log_dir : logs written to path from conf_file
 *   no log_dir set    : logs written to /tmp (matches glog's own default)
 *
 * Group 3 — startup configuration ordering
 *   trace conf flags : TraceManager captures flags after conf_file is loaded
 *
 * Group 4 — standalone MetaURL mounts and invalid scheme handling
 *
 * --- Subprocess design ---
 * DingoFS registers spdlog loggers once per process at BindingClient
 * construction time.  Creating a second instance in the same process
 * triggers duplicate-logger abort.  Each test case therefore runs as its
 * own child process via fork+exec.
 *
 *   ./test_binding_logging              ← parent: runs all children
 *   ./test_binding_logging <case-id>    ← child: runs one case
 */

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <set>
#include <cstring>
#include <dirent.h>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <glog/logging.h>

#include "../../c/libdingofs.h"
#include "binding_client.h"
#include "common/options/client.h"
#include "common/options/common.h"
#include "common/sync_point.h"

// Count credential lookups on the calling thread, including calls from the shim.
static thread_local unsigned credential_lookups = 0;
extern "C" uid_t __real_getuid();
extern "C" gid_t __real_getgid();
extern "C" uid_t __wrap_getuid() {
    ++credential_lookups;
    return __real_getuid();
}
extern "C" gid_t __wrap_getgid() {
    ++credential_lookups;
    return __real_getgid();
}

namespace dingofs::client {

class BindingClientTestPeer {
 public:
    static Context DataContext(const BindingClient& client) {
        return client.MakeDataContext();
    }

    // Simulate a cached identity different from the process's live identity.
    // This exercises the privilege-drop distinction on unprivileged runners.
    static bool CheckCredentials(BindingClient& client) {
        client.uid_ = getuid() ^ 1U;
        client.gid_ = getgid() ^ 1U;
        const unsigned before = credential_lookups;
        const Context cached = client.MakeDataContext();
        const unsigned after_cached = credential_lookups;
        FLAGS_vfs_access_logging = true;
        const Context logged = client.MakeDataContext();
        const unsigned after_logged = credential_lookups;
        FLAGS_vfs_access_logging = false;
        const Context meta = client.MakeContext();
        return after_cached == before && after_logged == before + 2 &&
               cached.uid == client.uid_ && cached.gid == client.gid_ &&
               logged.uid == getuid() && logged.gid == getgid() &&
               meta.uid == getuid() && meta.gid == getgid();
    }
};

}  // namespace dingofs::client

using dingofs::client::BindingClient;
using dingofs::client::BindingClientTestPeer;
using dingofs::client::BindingConfig;

/* ============================================================================
 * Minimal test runner
 * ============================================================================ */

static int g_pass = 0;
static int g_fail = 0;

#define PASS(n) \
    do { printf("[ PASS ] %s\n", (n)); ++g_pass; } while (0)

#define ASSERT(n, cond)                                                    \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("[ FAIL ] %s — assertion failed: %s\n", (n), #cond);   \
            ++g_fail;                                                      \
            return;                                                        \
        }                                                                  \
    } while (0)

/* ============================================================================
 * Filesystem helpers
 * ============================================================================ */

static std::string make_tmp_dir(const char* suffix) {
    std::string path = std::string("/tmp/dingofs-log-test-") + suffix;
    mkdir(path.c_str(), 0755);
    return path;
}

static void rm_dir(const std::string& dir) {
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    struct dirent* ent;
    while ((ent = readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        unlink((dir + "/" + ent->d_name).c_str());
    }
    closedir(d);
    rmdir(dir.c_str());
}

/* True when at least one entry in dir starts with prefix. */
static bool dir_has_file_with_prefix(const std::string& dir,
                                     const std::string& prefix) {
    DIR* d = opendir(dir.c_str());
    if (!d) return false;
    struct dirent* ent;
    bool found = false;
    while ((ent = readdir(d)) != nullptr) {
        if (strncmp(ent->d_name, prefix.c_str(), prefix.size()) == 0) {
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

/* Emit LOG(INFO), flush, then check that a file with the given prefix exists
 * in the given directory.  Returns true on success. */
static bool check_log_file_in(const std::string& dir, const std::string& prefix,
                               const char* test_name) {
    LOG(INFO) << test_name << " marker";
    google::FlushLogFiles(google::GLOG_INFO);
    return dir_has_file_with_prefix(dir, prefix);
}

/* Build a minimal BindingConfig with an unreachable MDS. */
static BindingConfig make_config(const std::string& log_dir,
                                 const std::string& conf_file = "") {
    BindingConfig cfg;
    cfg.mds_addrs   = "127.0.0.1:9999";
    cfg.fs_name     = "test-fs";
    cfg.mount_point = "/mnt/test";
    cfg.init_glog   = true;
    cfg.log_dir     = log_dir;
    cfg.conf_file   = conf_file;
    cfg.log_level   = "INFO";
    return cfg;
}

/* ============================================================================
 * Group 1 — init_glog ownership
 * ============================================================================ */

/* init_glog=true: BindingClient initialises glog and shuts it down on Stop(). */
static void test_init_glog_true() {
    const char* name = "init_glog=true  →  BindingClient owns glog";

    std::string log_dir = make_tmp_dir("own-true");

    ASSERT(name, !google::IsGoogleLoggingInitialized());

    {
        BindingClient client;
        client.Start(make_config(log_dir));

        ASSERT(name, google::IsGoogleLoggingInitialized());
        ASSERT(name, check_log_file_in(log_dir, "dingofs-binding.info.log.", name));

        client.Stop();
        ASSERT(name, !google::IsGoogleLoggingInitialized());
    }

    rm_dir(log_dir);
    PASS(name);
}

/* init_glog=false: BindingClient must not touch glog at all. */
static void test_init_glog_false() {
    const char* name = "init_glog=false  →  BindingClient leaves glog alone";

    std::string log_dir = make_tmp_dir("own-false");

    FLAGS_log_dir = log_dir;
    google::InitGoogleLogging("test-app");
    google::SetStderrLogging(google::GLOG_FATAL);
    ASSERT(name, google::IsGoogleLoggingInitialized());

    {
        BindingConfig cfg;
        cfg.mds_addrs   = "127.0.0.1:9999";
        cfg.fs_name     = "test-fs";
        cfg.mount_point = "/mnt/test";
        cfg.init_glog   = false;

        BindingClient client;
        client.Start(cfg);

        ASSERT(name, !dir_has_file_with_prefix(log_dir, "dingofs-binding."));

        client.Stop();
        ASSERT(name, google::IsGoogleLoggingInitialized());
    }

    google::ShutdownGoogleLogging();
    ASSERT(name, !google::IsGoogleLoggingInitialized());

    rm_dir(log_dir);
    PASS(name);
}

/* ============================================================================
 * Group 2 — log_dir priority
 *
 * All three cases use init_glog=true.  glog creates files as:
 *   {log_dir}/dingofs-binding.info.log.{timestamp}
 * so we check for that prefix in the expected directory.
 * ============================================================================ */

/* Case 1: config.log_dir explicitly set → logs go there. */
static void test_log_dir_explicit() {
    const char* name = "log_dir: explicit config.log_dir  →  logs in that dir";

    std::string log_dir = make_tmp_dir("dir-explicit");

    {
        BindingClient client;
        client.Start(make_config(log_dir));

        ASSERT(name, check_log_file_in(log_dir, "dingofs-binding.info.log.", name));

        client.Stop();
    }

    rm_dir(log_dir);
    PASS(name);
}

/* Case 2: conf_file sets log_dir → logs go to the path from conf_file. */
static void test_log_dir_from_conf_file() {
    const char* name = "log_dir: set via conf_file  →  logs in conf_file dir";

    std::string log_dir  = make_tmp_dir("dir-conffile");
    std::string conf_path = "/tmp/dingofs-log-test-dir-conffile.conf";

    /* Write a gflags conf file with log_dir set. */
    FILE* f = fopen(conf_path.c_str(), "w");
    ASSERT(name, f != nullptr);
    fprintf(f, "--log_dir=%s\n", log_dir.c_str());
    fclose(f);

    {
        BindingConfig cfg = make_config(/*log_dir=*/"", conf_path);
        BindingClient client;
        client.Start(cfg);

        ASSERT(name, check_log_file_in(log_dir, "dingofs-binding.info.log.", name));

        client.Stop();
    }

    unlink(conf_path.c_str());
    rm_dir(log_dir);
    PASS(name);
}

/* Case 3: neither config.log_dir nor conf_file sets log_dir.
 * Expected: logs go to /tmp, matching glog's own default.
 * We must NOT see logs in ~/.dingo/log/. */
static void test_log_dir_default_tmp() {
    const char* name = "log_dir: not set  →  logs in /tmp (glog default)";

    {
        BindingConfig cfg;
        cfg.mds_addrs   = "127.0.0.1:9999";
        cfg.fs_name     = "test-fs";
        cfg.mount_point = "/mnt/test";
        cfg.init_glog   = true;
        cfg.log_level   = "INFO";
        /* log_dir and conf_file intentionally left empty */

        BindingClient client;
        client.Start(cfg);

        ASSERT(name, check_log_file_in("/tmp", "dingofs-binding.info.log.", name));

        /* DingoFS default dir (~/.dingo/log/) must NOT have been used. */
        const char* dingofs_default = getenv("HOME");
        if (dingofs_default) {
            std::string default_log = std::string(dingofs_default) + "/.dingo/log";
            ASSERT(name, !dir_has_file_with_prefix(default_log,
                                                   "dingofs-binding.info.log."));
        }

        client.Stop();
    }

    /* Clean up the /tmp log files we just created. */
    DIR* d = opendir("/tmp");
    if (d) {
        struct dirent* ent;
        while ((ent = readdir(d)) != nullptr) {
            if (strncmp(ent->d_name, "dingofs-binding.", 16) == 0)
                unlink((std::string("/tmp/") + ent->d_name).c_str());
        }
        closedir(d);
    }

    PASS(name);
}

/* ============================================================================
 * Group 3 — startup configuration ordering
 * ============================================================================ */

static void test_trace_config_from_conf_file() {
    const char* name =
        "trace config: TraceManager captures flags after conf_file load";

#ifdef NDEBUG
    PASS(name);
#else
    const std::string endpoint = "127.0.0.1:14317";
    const std::string conf_path = "/tmp/dingofs-trace-test-conffile.conf";
    FILE* f = fopen(conf_path.c_str(), "w");
    ASSERT(name, f != nullptr);
    fprintf(f, "--otlp_export_endpoint=%s\n", endpoint.c_str());
    fclose(f);

    bool captured = false;
    std::string captured_endpoint;
    dingofs::SyncPoint::GetInstance()->SetCallBack(
        "TraceManager::TraceManager:after_config_capture", [&](void*) {
            captured = true;
            captured_endpoint = dingofs::FLAGS_otlp_export_endpoint;
        });
    dingofs::SyncPoint::GetInstance()->EnableProcessing();

    BindingConfig cfg = make_config(/*log_dir=*/"", conf_path);
    cfg.init_glog = false;
    BindingClient client;
    client.Start(cfg);

    dingofs::SyncPoint::GetInstance()->DisableProcessing();
    dingofs::SyncPoint::GetInstance()->ClearAllCallBacks();
    client.Stop();
    unlink(conf_path.c_str());

    ASSERT(name, captured);
    ASSERT(name, captured_endpoint == endpoint);
    PASS(name);
#endif
}

struct TempDir {
    const char* path;
    ~TempDir() { std::filesystem::remove_all(path); }
};

static void test_conf_set_after_load(const char* name, bool via_set) {
    char tmp[] = "/tmp/dingofs-conf-order-XXXXXX";
    ASSERT(name, mkdtemp(tmp));
    TempDir dir{tmp};
    ASSERT(name, setenv("DINGOFS_BASE_DIR", tmp, 1) == 0);
    const auto path = std::string(tmp) + "/client.conf";
    FILE* f = fopen(path.c_str(), "w");
    ASSERT(name, f);
    fprintf(f, "--vfs_inline_submit=false\n--vfs_inline_completion=false\n");
    fclose(f);

    const auto h = dingofs_new();
    ASSERT(name, h);
    ASSERT(name, dingofs_conf_set(h, "vfs_inline_completion", "true") == 0);
    if (via_set) {
        ASSERT(name, dingofs_conf_set(h, "conf.file", path.c_str()) == 0);
    } else {
        ASSERT(name, dingofs_conf_load(h, path.c_str()) == 0);
    }
    ASSERT(name, dingofs_conf_set(h, "vfs_inline_submit", "true") == 0);
    ASSERT(name, dingofs_conf_set(h, "vfs_use_fake_block_store", "true") == 0);
    ASSERT(name, dingofs_conf_set(h, "log.dir", tmp) == 0);
    const auto missing = path + ".missing";
    ASSERT(name, dingofs_conf_set(h, "conf.file", missing.c_str()) == -ENOENT);
    ASSERT(name, dingofs_conf_set(h, "conf.file", "") == -EINVAL);
    ASSERT(name, dingofs_mount(h, "memory://order", "order", "/order") == 0);
    char value[16];
    ASSERT(name, dingofs_conf_get(h, "vfs_inline_submit", value,
                                  sizeof(value)) == 0);
    ASSERT(name, strcmp(value, "true") == 0);
    ASSERT(name, dingofs_conf_get(h, "vfs_inline_completion", value,
                                  sizeof(value)) == 0);
    ASSERT(name, strcmp(value, "false") == 0);
    ASSERT(name, dingofs_umount(h) == 0);
    dingofs_delete(h);
    PASS(name);
}

static void test_concurrent_conf_set(const char* name) {
    const auto h = dingofs_new();
    ASSERT(name, h);
    std::atomic<bool> failed{false};
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i) {
        workers.emplace_back([h, i, &failed] {
            const char* flag = i % 2 ? "true" : "false";
            for (int j = 0; j < 100; ++j) {
                char value[16];
                if (dingofs_conf_set(h, "vfs_inline_submit", flag) != 0 ||
                    dingofs_conf_set(h, "init.glog", flag) != 0 ||
                    dingofs_conf_get(h, "init.glog", value, sizeof(value)) ||
                    (strcmp(value, "true") && strcmp(value, "false"))) {
                    failed = true;
                    return;
                }
            }
        });
    }
    for (auto& worker : workers) worker.join();
    dingofs_delete(h);
    ASSERT(name, !failed.load());
    PASS(name);
}

/* Group 4 — standalone MetaURL mounts */
static void test_meta_url(const char* name, bool local) {
    char tmp[] = "/tmp/dingofs-meta-url-XXXXXX";
    ASSERT(name, mkdtemp(tmp));
    TempDir dir{tmp};
    const std::string base = std::string(tmp) + "/base";
    const std::string data = std::string(tmp) + "/data";
    ASSERT(name, mkdir(base.c_str(), 0700) == 0);
    ASSERT(name, mkdir(data.c_str(), 0700) == 0);
    ASSERT(name, setenv("DINGOFS_BASE_DIR", base.c_str(), 1) == 0);
    BindingConfig cfg = make_config(tmp);
    cfg.mds_addrs = local ? "local://loc_test?storage=file&path=" + data
                          : "memory://mem_test";
    if (!local) {
        // Keep real bytes in the local stage/cache while running without S3.
        ASSERT(name,
               BindingClient::SetOption("use_fake_block_access", "true").ok());
        ASSERT(name, BindingClient::SetOption("cache_dir", data).ok());
        ASSERT(name,
               BindingClient::SetOption("vfs_data_writeback", "true").ok());
    }
    BindingClient client;
    auto has_current_data_context = [&] {
        const auto ctx = BindingClientTestPeer::DataContext(client);
        return ctx.uid == getuid() && ctx.gid == getgid() &&
               ctx.pid == getpid() && ctx.umask == 0;
    };
    if (!local) {
        dingofs::client::FLAGS_vfs_access_logging = false;
        ASSERT(name, has_current_data_context());
        ASSERT(name, BindingClientTestPeer::CheckCredentials(client));
    }
    ASSERT(name, client.Start(cfg).ok());
    if (!local) {
        ASSERT(name, has_current_data_context());  // Start refreshed the cache.
    }
    dingofs::Attr attr{};
    uint64_t fh, size;
    constexpr char bytes[] = "MetaURL\0round trip";
    ASSERT(name, client.Create(1, "file", getuid(), getgid(), 0600,
                               O_RDWR | O_CREAT, &fh, &attr).ok());
    ASSERT(name, client.Write(attr.ino, bytes, sizeof(bytes), 0, fh, &size).ok());
    ASSERT(name, size == sizeof(bytes));
    ASSERT(name, client.Flush(attr.ino, fh).ok());
    ASSERT(name, client.Fsync(attr.ino, 0, fh).ok());
    ASSERT(name, client.Release(attr.ino, fh).ok());
    ASSERT(name, client.Open(attr.ino, O_RDONLY | O_NOATIME, &fh).ok());
    dingofs::client::DataBuffer buf;
    ASSERT(name, client.Read(attr.ino, &buf, sizeof(bytes), 0, fh, &size).ok());
    ASSERT(name, size == sizeof(bytes));
    std::string actual;
    for (const auto& vec : buf.GatherIOVecs()) {
        actual.append(static_cast<const char*>(vec.iov_base), vec.iov_len);
    }
    ASSERT(name, actual == std::string(bytes, sizeof(bytes)));
    ASSERT(name, client.Release(attr.ino, fh).ok());
    ASSERT(name, client.Unlink(1, "file").ok());
    ASSERT(name, client.Stop().ok());
    PASS(name);
}

static void test_create_flags(const char* name, bool local) {
    char tmp[] = "/tmp/dingofs-create-XXXXXX";
    ASSERT(name, mkdtemp(tmp));
    TempDir dir{tmp};
    ASSERT(name, setenv("DINGOFS_BASE_DIR", tmp, 1) == 0);
    const auto h = dingofs_new();
    ASSERT(name, h);
    const std::string data = std::string(tmp) + "/data";
    ASSERT(name, mkdir(data.c_str(), 0700) == 0);
    const std::string url = local ? "local://flags?storage=file&path=" + data
                                  : "memory://flags";
    ASSERT(name, dingofs_conf_set(h, "log.dir", tmp) == 0);
    if (!local) {
        ASSERT(name, dingofs_conf_set(h, "use_fake_block_access", "true") == 0);
        ASSERT(name, dingofs_conf_set(h, "cache_dir", data.c_str()) == 0);
        ASSERT(name, dingofs_conf_set(h, "vfs_data_writeback", "true") == 0);
    }
    ASSERT(name, dingofs_mount(h, url.c_str(), "flags", "/flags") == 0);
    constexpr int flags = O_CREAT | O_RDWR;
    int fd = dingofs_open(h, "/file", flags, 0600);
    ASSERT(name, fd >= 0);
    ASSERT(name, dingofs_write(h, fd, "abc", 3) == 3);
    ASSERT(name, dingofs_close(h, fd) == 0);
    ASSERT(name, dingofs_open(h, "/file", flags | O_EXCL, 0600) == -EEXIST);
    fd = dingofs_open(h, "/file", flags, 0600);
    ASSERT(name, fd >= 0);
    char bytes[3];
    ASSERT(name, dingofs_read(h, fd, bytes, 3) == 3);
    ASSERT(name, memcmp(bytes, "abc", 3) == 0);
    ASSERT(name, dingofs_close(h, fd) == 0);
    fd = dingofs_open(h, "/file", flags | O_TRUNC, 0600);
    ASSERT(name, fd >= 0);
    struct stat st{};
    ASSERT(name, dingofs_fstat(h, fd, &st) == 0 && st.st_size == 0);
    ASSERT(name, dingofs_read(h, fd, bytes, 3) == 0);
    ASSERT(name, dingofs_close(h, fd) == 0);

    ASSERT(name, dingofs_mkdir(h, "/dir", 0700) == 0);
    ASSERT(name, dingofs_open(h, "/dir", flags | O_TRUNC, 0644) == -EISDIR);
    if (!local) {
        std::set<std::string> remaining;
        for (int i = 0; i < 300; ++i) {
            auto file = std::to_string(i);
            remaining.insert(file);
            fd = dingofs_open(h, ("/dir/" + file).c_str(), flags, 0600);
            ASSERT(name, fd >= 0 && dingofs_close(h, fd) == 0);
        }
        uint64_t dh;
        ASSERT(name, dingofs_opendir(h, "/dir", &dh) == 0);
        dingofs_dirent_t entries[128];
        for (int expected : {128, 128, 46, 0}) {  // Includes . and ..
            int n = dingofs_readdir(h, dh, entries, 128);
            ASSERT(name, n == expected);
            for (int i = 0; i < n; ++i) {
                std::string file = entries[i].d_name;
                if (file == "." || file == "..") continue;
                ASSERT(name, remaining.erase(file) == 1);
            }
        }
        ASSERT(name, remaining.empty());
        ASSERT(name, dingofs_closedir(h, dh) == 0);
    }
    ASSERT(name, dingofs_umount(h) == 0);
    dingofs_delete(h);
    PASS(name);
}

static void test_invalid_meta_config(const char* name) {
    char tmp[] = "/tmp/dingofs-invalid-meta-XXXXXX";
    ASSERT(name, mkdtemp(tmp));
    TempDir dir{tmp};
    ASSERT(name, setenv("DINGOFS_BASE_DIR", tmp, 1) == 0);
    BindingConfig cfg = make_config(tmp);
    BindingClient client;
    cfg.fs_name.clear();
    ASSERT(name, client.Start(cfg).IsInvalidParam());
    cfg.mds_addrs = "mds:///fs";
    ASSERT(name, client.Start(cfg).IsInvalidParam());
    cfg.mds_addrs = "local://fresh?storage=file";
    ASSERT(name, client.Start(cfg).IsInvalidParam());
    client.Stop();
    PASS(name);
}

static void test_meta_url_invalid_scheme() {
    BindingClient client;
    BindingConfig cfg = make_config("");
    cfg.mds_addrs = "bogus://foo";
    ASSERT("meta_url_invalid_scheme", client.Start(cfg).IsInvalidParam());
    PASS("meta_url_invalid_scheme");
}

/* ============================================================================
 * Entry point
 * ============================================================================ */

static int run_child(const char* exe, const char* arg) {
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }
    if (pid == 0) { execl(exe, exe, arg, nullptr); _exit(127); }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int main(int argc, char* argv[]) {
    /* ── subprocess: run exactly one test case ── */
    if (argc >= 2) {
        const char* id = argv[1];
        if      (strcmp(id, "own-true")     == 0) test_init_glog_true();
        else if (strcmp(id, "own-false")    == 0) test_init_glog_false();
        else if (strcmp(id, "dir-explicit") == 0) test_log_dir_explicit();
        else if (strcmp(id, "dir-conffile") == 0) test_log_dir_from_conf_file();
        else if (strcmp(id, "dir-default")  == 0) test_log_dir_default_tmp();
        else if (strcmp(id, "trace-conffile") == 0)
            test_trace_config_from_conf_file();
        else if (strcmp(id, "conf-set-after-load") == 0)
            test_conf_set_after_load(id, false);
        else if (strcmp(id, "conf-file") == 0)
            test_conf_set_after_load(id, true);
        else if (strcmp(id, "concurrent-conf-set") == 0)
            test_concurrent_conf_set(id);
        else if (strcmp(id, "meta_url_memory") == 0) test_meta_url(id, false);
        else if (strcmp(id, "meta_url_local") == 0) test_meta_url(id, true);
        else if (strcmp(id, "create_memory") == 0) test_create_flags(id, false);
        else if (strcmp(id, "create_local") == 0) test_create_flags(id, true);
        else if (strcmp(id, "invalid_meta_config") == 0) test_invalid_meta_config(id);
        else if (strcmp(id, "meta_url_invalid_scheme") == 0) test_meta_url_invalid_scheme();
        else { fprintf(stderr, "unknown case: %s\n", id); return 1; }
        return g_fail > 0 ? 1 : 0;
    }

    /* ── parent: fork one child per case ── */
    printf("=== BindingClient logging tests ===\n\n");

    struct { const char* id; const char* label; } cases[] = {
        /* Group 1: init_glog ownership */
        {"own-true",     "[own] init_glog=true   →  BindingClient owns glog"},
        {"own-false",    "[own] init_glog=false  →  BindingClient leaves glog alone"},
        /* Group 2: log_dir priority */
        {"dir-explicit", "[dir] explicit config.log_dir  →  logs in that dir"},
        {"dir-conffile", "[dir] log_dir via conf_file     →  logs in conf_file dir"},
        {"dir-default",  "[dir] no log_dir set            →  logs in /tmp"},
        /* Group 3: startup configuration ordering */
        {"trace-conffile",
         "[trace] conf_file flags loaded before TraceManager construction"},
        {"conf-set-after-load", "only conf_set after conf_load overrides file flags"},
        {"conf-file", "conf.file validates the path and resets prior options"},
        {"concurrent-conf-set", "concurrent config updates on one handle"},
        {"meta_url_memory", "memory MetaURL data contexts and byte round trip"},
        {"meta_url_local", "local MetaURL real-byte round trip"},
        {"create_memory", "memory create flags and paged readdir"},
        {"create_local", "local create flags"},
        {"invalid_meta_config", "empty filesystem, empty MDS addresses and missing local path"},
        {"meta_url_invalid_scheme", "unsupported MetaURL scheme returns InvalidParam"},
    };

    int total_pass = 0, total_fail = 0;
    for (const auto& c : cases) {
        int rc = run_child(argv[0], c.id);
        if (rc == 0) {
            printf("[ PASS ] %s\n", c.label);
            ++total_pass;
        } else {
            printf("[ FAIL ] %s  (exit %d)\n", c.label, rc);
            ++total_fail;
        }
    }

    printf("\n=== Results: %d passed, %d failed ===\n", total_pass, total_fail);
    return total_fail > 0 ? 1 : 0;
}
