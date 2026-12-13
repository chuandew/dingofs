/*
 * Copyright (c) 2025 dingodb.com, Inc. All Rights Reserved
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

#include "client/vfs/hub/vfs_hub.h"

#include <fmt/format.h>
#include <gflags/gflags.h>
#include <glog/logging.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <thread>

#include "blockcache/api/memory.h"
#include "client/vfs/blockstore/block_store_impl.h"
#include "client/vfs/blockstore/direct_block_store.h"
#include "client/vfs/blockstore/fake_block_store.h"
#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/common/cleanup_executor.h"
#include "client/vfs/common/completion_lane.h"
#include "client/vfs/common/helper.h"
#include "client/vfs/compaction/compactor_impl.h"
#include "client/vfs/components/maintenance_manager.h"
#include "client/vfs/components/prefetch_manager.h"
#include "client/vfs/data/reader/reader_registry.h"
#include "client/vfs/data/reader/reader_registry_task.h"
#include "client/vfs/data/write_pressure_controller.h"
#include "client/vfs/data/writer_table.h"
#include "client/vfs/data/writer_table_task.h"
#include "client/vfs/metasystem/local/metasystem.h"
#include "client/vfs/metasystem/mds/metasystem.h"
#include "client/vfs/metasystem/memory/metasystem.h"
#include "client/vfs/metasystem/meta_wrapper.h"
#include "client/vfs/vfs.h"
#include "client/vfs/vfs_meta.h"
#include "common/blockaccess/accesser_common.h"
#include "common/blockaccess/block_accesser.h"
#include "common/blockaccess/prefix_block_accesser.h"
#include "common/blockaccess/rados/rados_common.h"
#include "common/directory.h"
#include "common/options/blockaccess.h"
#include "common/options/cache.h"
#include "common/options/client.h"
#include "common/status.h"
#include "common/version.h"
#include "utils/executor/thread/executor_impl.h"

namespace dingofs {
namespace client {
namespace vfs {

static const std::string kFlushExecutorName = "vfs_flush";
static const std::string kReadExecutorName = "vfs_read";
static const std::string kReadCleanupExecutorName = "vfs_read_cleanup";
static const std::string kWriteBackgroundExecutorName = "vfs_write_bg";
static const std::string kCBExecutorName = "vfs_callback";

Status VFSHubImpl::ResolveCleanupExecutorThreads(int* out_threads) {
  if (FLAGS_vfs_cleanup_executor_thread <= 0) {
    return Status::InvalidParam("vfs_cleanup_executor_thread must be positive");
  }
  *out_threads = FLAGS_vfs_cleanup_executor_thread;
  return Status::OK();
}

static MetaSystemUPtr BuildMetaSystem(const VFSConfig& vfs_conf,
                                      const ClientId& client_id,
                                      TraceManager& trace_manager,
                                      Compactor& compactor) {
  if (vfs_conf.metasystem_type == MetaSystemType::MEMORY) {
    return std::make_unique<memory::MemoryMetaSystem>(vfs_conf.fs_name);

  } else if (vfs_conf.metasystem_type == MetaSystemType::LOCAL) {
    return std::make_unique<local::LocalMetaSystem>(
        GetDefaultDir(kMetaDir), vfs_conf.fs_name, vfs_conf.storage_info);

  } else if (vfs_conf.metasystem_type == MetaSystemType::MDS) {
    return meta::MDSMetaSystem::Build(vfs_conf.fs_name, vfs_conf.mds_addrs,
                                      client_id, trace_manager, compactor);
  }

  return nullptr;
}

VFSHubImpl::VFSHubImpl(const VFSConfig& vfs_conf, ClientId client_id,
                       TraceManager& trace_manager)
    : trace_manager_(trace_manager),
      client_id_(client_id),
      vfs_conf_(vfs_conf) {}

WriterTable* VFSHubImpl::GetWriterTable() {
  CHECK_NOTNULL(writer_table_);
  return writer_table_.get();
}

VFSHubImpl::~VFSHubImpl() {
  // Quiesce before tearing members down. Stop() is idempotent, so this is a
  // no-op after a normal shutdown that already stopped the hub; but it is the
  // only thing that stops live components when Start() failed half-way and the
  // external Stop() path was skipped -- otherwise e.g. ~BatchProcessor would
  // pthread_cond_destroy a condition variable its worker is still waiting on
  // and hang the process forever.
  //
  // skip_unmount=false: the only case where this actually runs (rather than
  // no-op) is a dying process whose external Stop() never ran -- it should
  // deregister its own client_id from the MDS (UnmountFs is per-client_id, it
  // never touches a peer's mount). A successful handover already ran an
  // explicit Stop(/*skip_unmount=*/true), so this is a no-op there and does not
  // override it.
  Stop(/*skip_unmount=*/false);

  if (maintenance_manager_ != nullptr) {
    maintenance_manager_.reset();
  }

  if (handle_manager_ != nullptr) {
    handle_manager_.reset();
  }

  if (write_pressure_controller_ != nullptr) {
    write_pressure_controller_.reset();
  }

  if (writer_table_ != nullptr) {
    writer_table_.reset();
  }

  completion_lane_.reset();
  blocking_lane_.reset();
  cleanup_executor_.reset();

  if (read_executor_ != nullptr) {
    read_executor_.reset();
  }

  if (read_cleanup_executor_ != nullptr) {
    read_cleanup_executor_.reset();
  }

  if (write_background_executor_ != nullptr) {
    write_background_executor_.reset();
  }

  if (flush_executor_ != nullptr) {
    flush_executor_.reset();
  }

  if (warmup_manager_ != nullptr) {
    warmup_manager_.reset();
  }

  if (prefetch_manager_ != nullptr) {
    prefetch_manager_.reset();
  }

  if (block_store_ != nullptr) {
    block_store_.reset();
  }

  if (meta_wrapper_ != nullptr) {
    meta_wrapper_.reset();
  }

  if (compactor_ != nullptr) {
    compactor_.reset();
  }

  if (logclean_manager_ != nullptr) {
    logclean_manager_.reset();
  }
}

static Status ValidateDirectBlockStore(
    const blockaccess::BlockAccesserThrottleOptions& limits) {
  if (FLAGS_vfs_use_fake_block_store)
    return Status::InvalidParam(
        "direct block store conflicts with vfs_use_fake_block_store");
  if (blockaccess::FLAGS_use_fake_block_access)
    return Status::InvalidParam(
        "direct block store conflicts with use_fake_block_access");
  if (blockcache::FLAGS_enable_cache && blockcache::FLAGS_cache_store != "none")
    return Status::InvalidParam(
        "direct block store requires enable_cache=false or cache_store=none");
  if (!blockcache::FLAGS_cache_group.empty())
    return Status::InvalidParam(
        "direct block store requires an empty cache_group");
  if (blockcache::FLAGS_enable_stage)
    return Status::InvalidParam(
        "direct block store requires enable_stage=false");
  if (FLAGS_vfs_data_writeback || !FLAGS_vfs_data_writeback_suffix.empty())
    return Status::InvalidParam(
        "direct block store requires vfs_data_writeback=false and an empty "
        "vfs_data_writeback_suffix");
  if (limits.HasRateLimit() || limits.maxAsyncRequestInflightBytes)
    return Status::InvalidParam(
        "direct block store requires zero IOPS, bandwidth and inflight-byte "
        "limits");
  return Status::OK();
}

Status VFSHubImpl::Start(bool skip_mount) {
  CHECK(started_.load(std::memory_order_relaxed) == false)
      << "unexpected start";

  blockaccess::FillThrottleOptionsFromGFlags(
      &blockaccess_options_.throttle_options);
  if (FLAGS_vfs_direct_block_store) {
    DINGOFS_RETURN_NOT_OK(
        ValidateDirectBlockStore(blockaccess_options_.throttle_options));
  }

  int cleanup_threads = 0;
  DINGOFS_RETURN_NOT_OK(ResolveCleanupExecutorThreads(&cleanup_threads));

  // Arm teardown before creating any component: if Start() fails half-way, the
  // destructor's Stop() must still quiesce whatever came up.
  stopped_.store(false, std::memory_order_relaxed);

  LOG(INFO) << fmt::format("[vfs.hub] vfs hub starting, skip_mount({}).",
                           skip_mount);

  const uint64_t write_buffer_total_bytes =
      FLAGS_vfs_write_buffer_total_mb * 1024 * 1024;
  if (write_buffer_total_bytes % FLAGS_vfs_write_buffer_page_size != 0) {
    return Status::InvalidParam(fmt::format(
        "write buffer total size ({}) must be a multiple of page size ({})",
        write_buffer_total_bytes, FLAGS_vfs_write_buffer_page_size));
  }

  {
    compactor_ = std::make_unique<CompactorImpl>(this);
    DINGOFS_RETURN_NOT_OK(compactor_->Start());
  }

  // meta system
  {
    auto meta =
        BuildMetaSystem(vfs_conf_, client_id_, trace_manager_, *compactor_);
    if (meta == nullptr) {
      return Status::Internal("build meta system fail");
    }

    meta_wrapper_ = std::make_unique<MetaWrapper>(std::move(meta));
    DINGOFS_RETURN_NOT_OK(meta_wrapper_->Init(skip_mount));
  }

  // load fs info
  {
    auto span = trace_manager_.StartSpan("vfs::start");

    DINGOFS_RETURN_NOT_OK(
        meta_wrapper_->GetFsInfo(SpanScope::GetContext(span), &fs_info_));

    LOG(INFO) << fmt::format("[vfs.hub] vfs_fs_info: {}", FsInfo2Str(fs_info_));
    if (fs_info_.status != FsStatus::kNormal) {
      return Status::Internal(fmt::format("fs is unavailable, status({})",
                                          FsStatus2Str(fs_info_.status)));
    }

    if (fs_info_.block_size % FLAGS_vfs_write_buffer_page_size != 0) {
      return Status::InvalidParam(fmt::format(
          "filesystem block size ({}) must be a multiple of write buffer "
          "page size ({})",
          fs_info_.block_size, FLAGS_vfs_write_buffer_page_size));
    }

    const uint64_t max_chunk_pages =
        (static_cast<uint64_t>(fs_info_.chunk_size) +
         FLAGS_vfs_write_buffer_page_size - 1) /
        FLAGS_vfs_write_buffer_page_size;
    const uint64_t write_buffer_capacity_pages =
        write_buffer_total_bytes / FLAGS_vfs_write_buffer_page_size;
    if (max_chunk_pages > write_buffer_capacity_pages) {
      return Status::InvalidParam(fmt::format(
          "filesystem chunk size ({}) requires up to {} write buffer pages, "
          "exceeding write buffer capacity ({} pages, {} bytes)",
          fs_info_.chunk_size, max_chunk_pages, write_buffer_capacity_pages,
          write_buffer_total_bytes));
    }
  }

  // uid/gid mapper + passwd watcher
  {
    // salt = fs uuid; enabled comes from fs_info and is immutable after fs
    // creation, so there is no runtime toggle. Init() primes the snapshot and
    // starts the /etc passwd/group inotify watch.
    uid_gid_mapper_ = std::make_unique<UidGidMapper>(
        fs_info_.enable_uid_gid_map, fs_info_.uuid,
        std::make_unique<LibcPasswdSource>());
    uid_gid_mapper_->Init();
  }

  // block accesser
  {
    // 1) decide backend type from fs_info and set per-backend connection
    //    info FIRST. The backend-specific gflag-fill below depends on
    //    `type` being correct.
    if (fs_info_.storage_info.store_type == StoreType::kS3) {
      auto s3_info = fs_info_.storage_info.s3_info;
      blockaccess_options_.type = blockaccess::AccesserType::kS3;
      blockaccess_options_.s3_options.s3_info =
          blockaccess::S3Info{.ak = s3_info.ak,
                              .sk = s3_info.sk,
                              .endpoint = s3_info.endpoint,
                              .bucket_name = s3_info.bucket_name};
      blockaccess::FillAwsSdkConfigFromGFlags(
          &blockaccess_options_.s3_options.aws_sdk_config);
    } else if (fs_info_.storage_info.store_type == StoreType::kRados) {
      auto rados_info = fs_info_.storage_info.rados_info;
      blockaccess_options_.type = blockaccess::AccesserType::kRados;
      blockaccess_options_.rados_options =
          blockaccess::RadosOptions{.mon_host = rados_info.mon_host,
                                    .user_name = rados_info.user_name,
                                    .key = rados_info.key,
                                    .pool_name = rados_info.pool_name,
                                    .cluster_name = rados_info.cluster_name};
    } else if (fs_info_.storage_info.store_type == StoreType::kLocalFile) {
      blockaccess_options_.type = blockaccess::AccesserType::kLocalFile;
      blockaccess_options_.file_options = blockaccess::LocalFileOptions{
          .path = fs_info_.storage_info.file_info.path};
    } else if (fs_info_.storage_info.store_type == StoreType::kDaos) {
      const auto& d = fs_info_.storage_info.daos_info;
      blockaccess_options_.type = blockaccess::AccesserType::kDaos;
      auto& opts = blockaccess_options_.daos_options;
      opts.use_fs_layout = true;
      opts.verify_container_layout = true;
      opts.fs_id = fs_info_.id;
      opts.fs_name = fs_info_.name;
      opts.sys = d.sys_name;
      opts.pool = d.pool;
      opts.pool_uuid = d.pool_uuid;
      opts.container = d.container;
      opts.container_uuid = d.container_uuid;
      opts.exclusive_container = d.exclusive_container;
      opts.layout_version = d.layout_version;
      opts.otype = d.otype;
      opts.obj_shards = d.obj_shards;
      opts.dkey_buckets = d.dkey_buckets;
      opts.rp_oclass = d.rp_oclass;
      opts.ec_oclass = d.ec_oclass;
      opts.ec_cell_sz = d.ec_cell_sz;
      opts.full_stripe_bytes = d.full_stripe_bytes;
      opts.rd_fac = d.rd_fac;
      opts.rd_fac_set = d.rd_fac_set;
      opts.rd_lvl = d.rd_lvl;
      opts.csum = d.csum;
      opts.csum_chunk_size = d.csum_chunk_size;
      opts.csum_server_verify = d.csum_server_verify;
    } else {
      return Status::InvalidParam("unsupported store type");
    }

    block_accesser_ = blockaccess::NewPrefixBlockAccesser(fs_info_.name,
                                                          blockaccess_options_);
    DINGOFS_RETURN_NOT_OK(block_accesser_->Init());
  }

  int completion_shards = FLAGS_vfs_completion_lane_shards;
  if (completion_shards == 0) {
    completion_shards = std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
  }
  completion_lane_ = std::make_unique<CompletionLane>(completion_shards);
  blocking_lane_ =
      std::make_unique<BlockingLane>(FLAGS_vfs_blocking_lane_threads);
  completion_lane_->Start();
  blocking_lane_->Start();
  cleanup_executor_ = std::make_unique<CleanupExecutor>(cleanup_threads);
  cleanup_executor_->Start();

  // writer table — must start before handle_manager since NewHandle calls
  // GetWriterTable()->AcquireWriter for writable opens.
  {
    writer_table_ = std::make_unique<WriterTable>(this);
    CHECK(writer_table_ != nullptr) << "writer table is nullptr.";
    DINGOFS_RETURN_NOT_OK(writer_table_->Start());
  }

  // ReaderRegistry is a non-owning index. It must exist before handles can
  // register readers and outlive HandleManager teardown.
  reader_registry_ = std::make_unique<ReaderRegistry>();

  // handle manager
  {
    handle_manager_ = std::make_unique<HandleManager>(this);
    CHECK(handle_manager_ != nullptr) << "handle manager is nullptr.";
    DINGOFS_RETURN_NOT_OK(handle_manager_->Start());
  }

  // block store
  {
    if (FLAGS_vfs_direct_block_store) {
      block_store_ =
          std::make_unique<DirectBlockStore>(this, block_accesser_.get());
    } else if (FLAGS_vfs_use_fake_block_store) {
      block_store_ = std::make_unique<FakeBlockStore>(this, fs_info_.uuid);
    } else {
      block_store_ = NewBlockStore(this, fs_info_.uuid, fs_info_.id,
                                   static_cast<uint64_t>(fs_info_.block_size));
    }
    CHECK(block_store_ != nullptr) << "block store is nullptr.";
    DINGOFS_RETURN_NOT_OK(block_store_->Start());
    meta_wrapper_->SetBlockStore(block_store_.get());
  }

  {
    read_executor_ = std::make_unique<ExecutorImpl>(
        kReadExecutorName, FLAGS_vfs_read_executor_thread);
    if (!read_executor_->Start()) {
      return Status::Internal("read executor start fail");
    }
  }

  {
    read_cleanup_executor_ = std::make_unique<ExecutorImpl>(
        kReadCleanupExecutorName, FLAGS_vfs_read_cleanup_executor_thread);
    if (!read_cleanup_executor_->Start()) {
      return Status::Internal("read cleanup executor start fail");
    }
  }

  {
    write_background_executor_ = std::make_unique<ExecutorImpl>(
        kWriteBackgroundExecutorName,
        FLAGS_vfs_write_background_executor_thread);
    if (!write_background_executor_->Start()) {
      return Status::Internal("write background executor start fail");
    }
  }

  {
    flush_executor_ = std::make_unique<ExecutorImpl>(kFlushExecutorName,
                                                     FLAGS_vfs_flush_thread);
    if (!flush_executor_->Start()) {
      return Status::Internal("flush executor start fail");
    }
  }

  {
    cb_executor_ =
        std::make_unique<ExecutorImpl>(kCBExecutorName, FLAGS_vfs_cb_thread);
    if (!cb_executor_->Start()) {
      return Status::Internal("callback executor start fail");
    }
  }

  write_buffer_manager_ = std::make_unique<WriteMemPool>(
      write_buffer_total_bytes, FLAGS_vfs_write_buffer_page_size);
  write_pressure_controller_ = std::make_unique<WritePressureController>(
      writer_table_.get(), write_background_executor_.get());
  write_buffer_manager_->SetPressureObserver(write_pressure_controller_.get());

  // read mempool (the read-path buffer accountant; replaces ReadBufferManager)
  {
    int64_t total_bytes = FLAGS_vfs_read_buffer_total_mb * 1024 * 1024;
    if (total_bytes <= 0) {
      return Status::Internal("invalid vfs_read_buffer_total_mb");
    }

    read_mem_pool_ =
        std::make_unique<ReadMemPool>(static_cast<size_t>(total_bytes));
    if (!read_mem_pool_->Valid()) {
      return Status::Internal("read mem pool arena create failed");
    }
    read_mem_pool_vars_ =
        std::make_unique<ReadMemPoolVars>(read_mem_pool_.get(), "vfs");
  }

  // compaction mempool: a second ReadMemPool private to chunk compaction, so
  // background compaction never moves the foreground read pool's watermarks
  // or drains its caches.
  {
    int64_t total_bytes = FLAGS_vfs_compact_buffer_total_mb * 1024 * 1024;
    if (total_bytes <= 0) {
      return Status::Internal("invalid vfs_compact_buffer_total_mb");
    }

    compact_mem_pool_ =
        std::make_unique<ReadMemPool>(static_cast<size_t>(total_bytes));
    if (!compact_mem_pool_->Valid()) {
      return Status::Internal("compact mem pool arena create failed");
    }
    compact_mem_pool_vars_ = std::make_unique<ReadMemPoolVars>(
        compact_mem_pool_.get(), "vfs_compact");
  }

  // Only the cache-backed store registers these pools with the RDMA transport.
  if (!FLAGS_vfs_use_fake_block_store && !FLAGS_vfs_direct_block_store) {
    DINGOFS_RETURN_NOT_OK(blockcache::RegisterMemoryForRDMA(
        read_mem_pool_->BaseAddr(), read_mem_pool_->TotalSize()));
    DINGOFS_RETURN_NOT_OK(blockcache::RegisterMemoryForRDMA(
        write_buffer_manager_->BaseAddr(), write_buffer_manager_->TotalSize()));
    DINGOFS_RETURN_NOT_OK(blockcache::RegisterMemoryForRDMA(
        compact_mem_pool_->BaseAddr(), compact_mem_pool_->TotalSize()));
  }

  file_suffix_watcher_ =
      std::make_unique<FileSuffixWatcher>(FLAGS_vfs_data_writeback_suffix);

  // prefetch manager
  {
    if (block_store_->EnableCache()) {
      prefetch_manager_ = PrefetchManager::New(this);
      CHECK(prefetch_manager_ != nullptr) << "prefetch manager is nullptr.";
      DINGOFS_RETURN_NOT_OK(
          prefetch_manager_->Start(FLAGS_vfs_prefetch_threads));

    } else {
      LOG(INFO) << fmt::format(
          "[vfs.hub] block cache not enable, skip prefetch manager start.");
    }
  }

  // warmup manager
  {
    warmup_manager_ = WarmupManager::New(this);
    CHECK(warmup_manager_ != nullptr) << "warmup manager is nullptr.";
    DINGOFS_RETURN_NOT_OK(warmup_manager_->Start(FLAGS_vfs_warmup_threads));
    // Inject the manager into the meta system so directory-driven warmup
    // can fire from Open. Wired here (post-construction) to avoid a cyclic
    // dependency between MetaWrapper and WarmupManager during build.
    meta_wrapper_->SetWarmupManager(warmup_manager_.get());
  }

  // log clean manager
  {
    logclean_manager_ =
        std::make_unique<utils::LogCleanManager>(::FLAGS_log_dir);
    CHECK(logclean_manager_ != nullptr) << "log clean manager is nullptr.";
    DINGOFS_RETURN_NOT_OK(logclean_manager_->Start());
  }

  ExposeDingoVersion();

  started_.store(true, std::memory_order_relaxed);

  // Arm the unified periodic maintenance last. Its first tick is at least
  // one positive interval away, so by the time any maintenance callback
  // runs, every started_-gated accessor is available. A failure here fails
  // Start; the armed teardown gate rolls everything back via Stop().
  {
    maintenance_manager_ = std::make_unique<MaintenanceManager>();
    DINGOFS_RETURN_NOT_OK(maintenance_manager_->RegisterTask(
        "reader-shrink",
        std::make_shared<ReaderRegistryTask>(reader_registry_.get()),
        read_cleanup_executor_.get(), FLAGS_vfs_periodic_flush_interval_ms));
    DINGOFS_RETURN_NOT_OK(maintenance_manager_->RegisterTask(
        "writer-flush",
        std::make_shared<WriterTableTask>(writer_table_.get(),
                                          cleanup_executor_.get()),
        write_background_executor_.get(),
        FLAGS_vfs_periodic_flush_interval_ms));
    // Keep accessor readiness until Stop drains all previously started users,
    // including when maintenance startup fails.
    DINGOFS_RETURN_NOT_OK(maintenance_manager_->Start());
  }

  return Status::OK();
}

void VFSHubImpl::OnQuiescing() {
  if (read_mem_pool_) read_mem_pool_->DrainAsyncWaiters();
  if (write_buffer_manager_) write_buffer_manager_->Close();
}

Status VFSHubImpl::Stop(bool skip_unmount) {
  // Start arms this gate before creating components, including on partial
  // start.
  if (stopped_.exchange(true, std::memory_order_acq_rel)) return Status::OK();

  LOG(INFO) << fmt::format("[vfs.hub] stopping vfs hub, skip_unmount({}).",
                           skip_unmount);
  StopIngressAndMaintenance();
  Status stop_status = DrainWritersAndIoProducers(skip_unmount);
  StopStorageAndEventLanes();
  StopPostCommitAndMeta(skip_unmount);

  LOG(INFO) << fmt::format("[vfs.hub] stopped vfs hub, skip_unmount({}).",
                           skip_unmount);
  // Draining tasks may still need started_-gated accessors.
  started_.store(false, std::memory_order_relaxed);
  return stop_status;
}

void VFSHubImpl::StopIngressAndMaintenance() {
  if (uid_gid_mapper_) uid_gid_mapper_->StopWatching();
  if (write_buffer_manager_) {
    write_buffer_manager_->Close();
    write_buffer_manager_->SetPressureObserver(nullptr);
  }
  if (read_mem_pool_) read_mem_pool_->DrainAsyncWaiters();
  // Metadata background tasks can submit compactions.
  if (meta_wrapper_) meta_wrapper_->StopBackgroundTasks();
  if (compactor_) compactor_->Stop();

  // Only the lifecycle thread can wait here: both drains need write and
  // cleanup workers to finish releasing their writer holders.
  if (maintenance_manager_) maintenance_manager_->StopAndDrain();
  if (write_pressure_controller_) write_pressure_controller_->StopAndDrain();
}

Status VFSHubImpl::DrainWritersAndIoProducers(bool skip_unmount) {
  if (cleanup_executor_) cleanup_executor_->BeginShutdownCapture();
  Status handle_stop_status;
  if (handle_manager_) handle_stop_status = handle_manager_->Stop();
  if (skip_unmount && !handle_stop_status.ok()) {
    LOG(FATAL) << "Handover writer flush failed: "
               << handle_stop_status.ToString();
  }

  // Last-holder close can wait on flush, storage and callback workers.
  if (writer_table_) writer_table_->Stop();
  Status close_status;
  if (cleanup_executor_)
    close_status = cleanup_executor_->DrainAndStopIoPhase();
  if (skip_unmount && !close_status.ok()) {
    LOG(FATAL) << "Handover writer close failed: " << close_status.ToString();
  }
  if (blocking_lane_) blocking_lane_->DrainIoProducers();
  if (read_executor_) read_executor_->Stop();
  if (write_background_executor_) write_background_executor_->Stop();
  if (flush_executor_) flush_executor_->Stop();
  if (warmup_manager_) {
    if (meta_wrapper_) meta_wrapper_->SetWarmupManager(nullptr);
    CHECK(warmup_manager_->Stop().ok());
  }
  if (prefetch_manager_) prefetch_manager_->Stop();
  return handle_stop_status.ok() ? close_status : handle_stop_status;
}

void VFSHubImpl::StopStorageAndEventLanes() {
  // Storage shutdown delivers the last completions to the event lanes.
  OnQuiescing();
  if (block_store_) block_store_->Shutdown();
  if (block_accesser_) block_accesser_->Stop();
  if (completion_lane_) completion_lane_->Stop();
  if (cb_executor_) cb_executor_->Stop();
}

void VFSHubImpl::StopPostCommitAndMeta(bool skip_unmount) {
  // Post-commit work still needs metadata after storage completions drain.
  if (blocking_lane_) blocking_lane_->Stop();
  if (cleanup_executor_) cleanup_executor_->Stop();
  if (read_cleanup_executor_) read_cleanup_executor_->Stop();
  if (meta_wrapper_) meta_wrapper_->Stop(skip_unmount);
  if (logclean_manager_) logclean_manager_->Stop();
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
