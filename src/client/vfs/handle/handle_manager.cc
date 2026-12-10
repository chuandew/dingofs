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

#include "client/vfs/handle/handle_manager.h"

#include <butil/compiler_specific.h>
#include <fcntl.h>
#include <glog/logging.h>

#include <cstdint>
#include <sstream>
#include <utility>
#include <vector>

#include "client/vfs/data/reader/file_reader.h"
#include "client/vfs/data/reader/reader_registry.h"
#include "client/vfs/data/writer/file_writer.h"
#include "client/vfs/data/writer_table.h"
#include "client/vfs/hub/vfs_hub.h"
#include "client/vfs/vfs_fh.h"
#include "common/const.h"
#include "fmt/format.h"

namespace dingofs {
namespace client {
namespace vfs {

std::string Handle::ToString() const {
  std::ostringstream oss;
  oss << "Handle{ino: " << ino << ", fh: " << fh << ", flags: " << std::oct
      << flags << ", has_reader: " << (resources.reader ? "true" : "false")
      << ", has_writer: " << (resources.writer ? "true" : "false") << "}";
  return oss.str();
}

HandleManager::~HandleManager() {
  Status s = Stop();
  if (!s.ok()) {
    LOG(ERROR) << fmt::format("HandleManager destructor flush failed: {}",
                              s.ToString());
  }
  std::vector<Handle*> handles;
  for (auto& shard : shards_) {
    std::lock_guard<std::mutex> lock(shard.mutex);
    for (auto& [fh, handle] : shard.handles) {
      handles.push_back(handle);
    }
    shard.handles.clear();
  }

  for (auto* handle : handles) {
    ReleaseRefHandle(handle);
  }
}

HandleGuard::~HandleGuard() { Reset(); }

HandleGuard::HandleGuard(HandleGuard&& other) noexcept
    : manager_(std::exchange(other.manager_, nullptr)),
      handle_(std::exchange(other.handle_, nullptr)) {}

HandleGuard& HandleGuard::operator=(HandleGuard&& other) noexcept {
  if (this != &other) {
    Reset();
    manager_ = std::exchange(other.manager_, nullptr);
    handle_ = std::exchange(other.handle_, nullptr);
  }
  return *this;
}

void HandleGuard::Reset() {
  if (manager_ != nullptr && handle_ != nullptr) {
    manager_->ReleaseGuard(handle_);
    manager_ = nullptr;
    handle_ = nullptr;
  }
}

void HandleManager::AcquireRefHandle(Handle* h) {
  int64_t origin = h->refs.fetch_add(1);
  VLOG(12) << fmt::format("handle-{} AcquireRef origin refs: {}", h->fh,
                          origin);
  CHECK_GE(origin, 0);
}

void HandleManager::ReleaseRefHandle(Handle* h) {
  const uint64_t fh = h->fh;  // Dropping our ref may allow immediate deletion.
  int64_t origin = h->refs.fetch_sub(1, std::memory_order_seq_cst);
  VLOG(12) << fmt::format("handle-{} ReleaseRef origin refs: {}", fh, origin);
  CHECK_GT(origin, 0);
  if (origin == 1) {
    DestroyHandle(h);
  }
  // Paired with Stop publishing stopping_ before inspecting refs.
  if (BAIDU_UNLIKELY(stopping_.load(std::memory_order_seq_cst))) {
    auto& shard = ShardFor(fh);
    std::lock_guard<std::mutex> lock(shard.mutex);
    shard.cv.notify_all();
  }
}

void HandleManager::DestroyHandle(Handle* h) {
  HandleResources resources;
  {
    std::lock_guard<std::mutex> lock(ShardFor(h->fh).mutex);
    resources = DetachHandleResourcesLocked(h);
  }
  ReleaseHandleResources(resources);
  delete h;
}

void HandleManager::ReleaseGuard(Handle* h) { ReleaseRefHandle(h); }

HandleResources HandleManager::DetachHandleResourcesLocked(Handle* h) {
  return std::exchange(h->resources, {});
}

void HandleManager::ReleaseHandleResources(HandleResources resources) {
  if (resources.reader != nullptr) {
    vfs_hub_->GetReaderRegistry()->Unregister(resources.reader);
    resources.reader->Close();
    resources.reader->ReleaseRef();
  }

  if (resources.writer != nullptr) {
    vfs_hub_->GetWriterTable()->ReleaseWriter(resources.writer);
  }
}

Status HandleManager::Start() { return Status::OK(); }

Status HandleManager::Stop() {
  std::vector<HandleResources> resources_to_release;
  std::vector<Handle*> stop_refs;
  std::lock_guard<std::mutex> stop_lock(stop_mutex_);
  if (stopping_.load(std::memory_order_acquire)) {
    LOG(INFO) << "HandleManager already stopped";
    return Status::OK();
  }
  stopping_.store(true, std::memory_order_seq_cst);
  for (auto& shard : shards_) {
    std::unique_lock<std::mutex> lock(shard.mutex);
    shard.stopped = true;
    shard.cv.wait(lock, [&] {
      for (auto& [fh, handle] : shard.handles) {
        if (handle->refs.load(std::memory_order_seq_cst) != 1) {
          return false;
        }
      }
      return true;
    });

    for (auto& [fh, handle] : shard.handles) {
      if (handle->ino == kStatsIno) {
        continue;
      }
      AcquireRefHandle(handle);
      stop_refs.push_back(handle);

      auto resources = DetachHandleResourcesLocked(handle);
      if (resources.reader != nullptr || resources.writer != nullptr) {
        resources_to_release.push_back(resources);
      }
    }
  }

  // resources_to_release owns the detached writer holders, so every writer is
  // still present in WriterTable here. Flush while metadata, BlockStore, and
  // writer executors are alive, before the loop below can drop the last holder
  // and close the writer. FlushAll deliberately visits every writer and returns
  // the first error without stopping early.
  Status flush_status = vfs_hub_->GetWriterTable()->FlushAll();

  // Release resources outside shard locks: dropping the last writer holder may
  // block while FileWriter::Close() waits for already in-flight tasks and then
  // destroys nested writer resources.
  for (auto& resources : resources_to_release) {
    ReleaseHandleResources(resources);
  }

  for (auto* handle : stop_refs) {
    ReleaseRefHandle(handle);
  }

  return flush_status;
}

Handle* HandleManager::NewHandle(uint64_t fh, Ino ino, int flags) {
  auto* handle = new Handle();
  handle->fh = fh;
  handle->ino = ino;
  handle->flags = flags;

  // Reader is always per-fh.
  handle->resources.reader = new FileReader(vfs_hub_, fh, ino);
  handle->resources.reader->AcquireRef();
  CHECK(handle->resources.reader->Open().ok())
      << "FileReader::Open is currently infallible";
  // Writer only for writable opens. Borrowed from WriterTable.
  if ((flags & O_ACCMODE) != O_RDONLY) {
    handle->resources.writer = vfs_hub_->GetWriterTable()->AcquireWriter(ino);
    if (handle->resources.writer == nullptr) {
      LOG(ERROR) << fmt::format(
          "NewHandle: AcquireWriter failed, fh={}, ino={}", fh, ino);
      handle->resources.reader->Close();
      handle->resources.reader->ReleaseRef();
      delete handle;
      return nullptr;
    }
  }

  // Publish the reader in the per-inode index only after all Handle resources
  // have been acquired successfully. AddHandle failure is cleaned up through
  // DestroyHandle, which unregisters it via ReleaseHandleResources.
  vfs_hub_->GetReaderRegistry()->Register(handle->resources.reader);

  if (!AddHandle(handle)) {
    DestroyHandle(handle);
    return nullptr;
  }
  return handle;
}

bool HandleManager::AddHandle(Handle* handle) {
  auto& shard = ShardFor(handle->fh);
  std::lock_guard<std::mutex> lock(shard.mutex);
  if (shard.stopped || stopping_.load(std::memory_order_relaxed)) {
    LOG(WARNING) << "AddHandle rejected because HandleManager is stopped, fh: "
                 << handle->fh;
    return false;
  }

  AcquireRefHandle(handle);
  shard.handles[handle->fh] = handle;

  total_count_ << 1;
  return true;
}

void HandleManager::ReleaseHandler(uint64_t fh) {
  Handle* h = nullptr;
  {
    auto& shard = ShardFor(fh);
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto iter = shard.handles.find(fh);
    if (iter == shard.handles.end()) {
      VLOG(1) << "ReleaseHandler ignored, fh not found: " << fh;
      return;
    }
    h = iter->second;
    shard.handles.erase(iter);
  }
  // Drop the AddHandle-time ref. DestroyHandle (called when refs→0) does
  // reader Close + writer return + delete; running it outside the table
  // mutex avoids deadlocks against WriterTable / FileWriter cleanup.
  ReleaseRefHandle(h);
}

HandleGuard HandleManager::FindHandlerGuard(uint64_t fh) {
  auto& shard = ShardFor(fh);
  std::lock_guard<std::mutex> lock(shard.mutex);
  if (shard.stopped || stopping_.load(std::memory_order_relaxed)) {
    return {};
  }

  auto it = shard.handles.find(fh);
  if (it == shard.handles.end()) {
    return {};
  }

  AcquireRefHandle(it->second);
  return HandleGuard(this, it->second);
}

HandleGuard HandleManager::FindHandlerForRelease(uint64_t fh) {
  auto& shard = ShardFor(fh);
  std::lock_guard<std::mutex> lock(shard.mutex);
  auto it = shard.handles.find(fh);
  if (it == shard.handles.end()) {
    return {};
  }

  AcquireRefHandle(it->second);
  return HandleGuard(this, it->second);
}

void HandleManager::FlushByInoAsync(Ino ino, StatusCallback cb) {
  auto* writer = vfs_hub_->GetWriterTable()->PeekWriter(ino);
  if (!writer) return cb(Status::OK());
  auto finish = [hub = vfs_hub_, writer, cb = std::move(cb)](Status s) {
    if (s.ok()) s = writer->GetStatus();
    hub->GetWriterTable()->ReleaseWriter(writer);
    cb(std::move(s));
  };
  if (writer->TryFastCleanCheck()) return finish(Status::OK());
  writer->AsyncFlush(std::move(finish), FLAGS_vfs_inline_submit
                                            ? ExecHint::kInlineSubmit
                                            : ExecHint::kBackground);
}

Status HandleManager::FlushByIno(Ino ino) {
  // O(1) hash lookup via WriterTable.
  auto* writer = vfs_hub_->GetWriterTable()->PeekWriter(ino);
  if (writer == nullptr) {
    return Status::OK();  // no writer for this ino → nothing to flush
  }
  Status s = writer->Flush();
  vfs_hub_->GetWriterTable()->ReleaseWriter(writer);
  if (!s.ok()) {
    LOG(WARNING) << fmt::format("FlushByIno failed, ino: {}, status: {}", ino,
                                s.ToString());
  }
  return s;
}

void HandleManager::Summary(Json::Value& value) {
  size_t count = 0;
  for (const auto& shard : shards_) {
    std::lock_guard<std::mutex> lock(shard.mutex);
    count += shard.handles.size();
  }
  value["name"] = "handler";
  value["count"] = count;
  value["total_count"] = total_count_.get_value();
}

bool HandleManager::Dump(Json::Value& value) {
  Json::Value handlers = Json::arrayValue;
  for (const auto& shard : shards_) {
    std::lock_guard<std::mutex> lock(shard.mutex);
    for (const auto& [fh, handle] : shard.handles) {
      Json::Value item;
      item["ino"] = handle->ino;
      item["fh"] = fh;
      item["flags"] = handle->flags;
      handlers.append(item);
    }
  }
  LOG(INFO) << "dumped " << handlers.size() << " handlers";
  value["handlers"] = std::move(handlers);
  return true;
}

bool HandleManager::Load(const Json::Value& value) {
  const Json::Value& handlers = value["handlers"];
  if (!handlers.isArray()) {
    LOG(ERROR) << "handlers is not an array.";
    return false;
  }
  if (handlers.empty()) {
    LOG(INFO) << "no handlers to load";
    return true;
  }

  size_t loaded = 0;
  uint64_t max_fh = 0;
  for (const auto& handler : handlers) {
    Ino ino = handler["ino"].asUInt64();
    uint64_t fh = handler["fh"].asUInt64();
    uint flags = handler["flags"].asUInt();

    auto* h = NewHandle(fh, ino, flags);
    if (h == nullptr) {
      LOG(ERROR) << fmt::format("Load: NewHandle failed for fh={}, ino={}", fh,
                                ino);
      continue;
    }
    ++loaded;
    max_fh = std::max(max_fh, fh);
  }

  vfs::FhGenerator::UpdateNextFh(max_fh + 1);

  LOG(INFO) << "loaded " << loaded
            << " handlers, next fh is:" << vfs::FhGenerator::GetNextFh();

  return true;
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
