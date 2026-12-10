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

#include "client/vfs/data/writer_table.h"

#include <fmt/format.h>
#include <glog/logging.h>

#include <utility>
#include <vector>

#include "client/vfs/common/cleanup_executor.h"
#include "client/vfs/data/writer/file_writer.h"
#include "client/vfs/hub/vfs_hub.h"

namespace dingofs {
namespace client {
namespace vfs {

WriterTable::WriterTable(VFSHub* hub) : vfs_hub_(hub) {}

WriterTable::~WriterTable() {
  // Defensive: caller should Stop() explicitly. If not, mark stopped now.
  Stop();
}

Status WriterTable::Start() {
  if (stopped_.load(std::memory_order_acquire)) {
    return Status::Internal("WriterTable already stopped");
  }
  LOG(INFO) << "WriterTable started";
  return Status::OK();
}

void WriterTable::Stop() {
  std::lock_guard<std::mutex> stop_lock(stop_mutex_);
  if (stopped_.load(std::memory_order_acquire)) return;
  stopped_.store(true, std::memory_order_release);
  for (auto& shard : shards_) {
    std::lock_guard<std::mutex> lock(shard.mutex);
    shard.stopped = true;
  }
  LOG(INFO) << "WriterTable stopped";
}

Status WriterTable::FlushAll() {
  // Snapshot live writers and pin each entry with a transient holder. A plain
  // FileWriter ref would prevent UAF but would still allow the last external
  // holder to erase the entry and Close() the writer before Flush() starts.
  std::vector<FileWriter*> snap;
  for (auto& shard : shards_) {
    std::lock_guard<std::mutex> lock(shard.mutex);
    for (auto& [ino, e] : shard.writers) {
      e.writer->AcquireRef();
      ++e.holders;
      snap.push_back(e.writer);
    }
  }

  Status final_status;
  for (auto* w : snap) {
    Status s = w->Flush();
    if (!s.ok() && final_status.ok()) {
      final_status = s;
      LOG(WARNING) << fmt::format("FlushAll: writer flush failed: {}",
                                  s.ToString());
    }
    // Drop the transient holder. If all external holders were concurrently
    // released, this is now the last holder and performs Close after Flush.
    ReleaseWriter(w);
  }
  return final_status;
}

size_t WriterTable::Size() const {
  size_t size = 0;
  for (const auto& shard : shards_) {
    std::lock_guard<std::mutex> lock(shard.mutex);
    size += shard.writers.size();
  }
  return size;
}

FileWriter* WriterTable::AcquireWriter(uint64_t ino) {
  auto& shard = ShardFor(ino);
  std::lock_guard<std::mutex> lock(shard.mutex);
  if (shard.stopped) {
    LOG(WARNING) << "AcquireWriter on stopped WriterTable, ino=" << ino;
    return nullptr;
  }

  auto it = shard.writers.find(ino);
  if (it != shard.writers.end()) {
    it->second.writer->AcquireRef();
    it->second.holders++;
    return it->second.writer;
  }

  // First-time create.
  auto* w = new FileWriter(vfs_hub_, ino);
  w->AcquireRef();   // ref balance for the AcquireWriter caller
  Status s = w->Open();
  if (!s.ok()) {
    LOG(ERROR) << fmt::format("AcquireWriter Open failed, ino={}, status={}",
                              ino, s.ToString());
    // refs=1; ReleaseRef triggers delete-this.
    w->ReleaseRef();
    return nullptr;
  }
  shard.writers.emplace(ino, Entry{w, /*holders*/ 1});
  return w;
}

FileWriter* WriterTable::PeekWriter(uint64_t ino) {
  auto& shard = ShardFor(ino);
  std::lock_guard<std::mutex> lock(shard.mutex);
  if (shard.stopped) return nullptr;
  auto it = shard.writers.find(ino);
  if (it == shard.writers.end()) return nullptr;
  it->second.writer->AcquireRef();
  it->second.holders++;
  return it->second.writer;
}

void WriterTable::ReleaseWriter(FileWriter* writer) {
  if (writer == nullptr) return;

  uint64_t ino = writer->Ino();
  bool need_close = false;
  bool is_stopped;
  {
    auto& shard = ShardFor(ino);
    std::lock_guard<std::mutex> lock(shard.mutex);
    is_stopped = shard.stopped;
    auto it = shard.writers.find(ino);
    if (it == shard.writers.end()) {
      // Defensive: shouldn't happen if Acquire/Release are balanced. Still
      // call ReleaseRef below so the writer doesn't leak.
      LOG(WARNING) << "ReleaseWriter: ino " << ino << " not in table";
    } else {
      CHECK_EQ(it->second.writer, writer)
          << "ReleaseWriter: pointer mismatch for ino=" << ino;
      it->second.holders--;
      CHECK_GE(it->second.holders, 0);
      if (it->second.holders == 0) {
        shard.writers.erase(it);
        need_close = true;
      }
    }
  }

  if (!need_close) {
    writer->ReleaseRef();
    return;
  }

  auto close = [writer] {
    Status status = writer->Close();
    writer->ReleaseRef();
    return status;
  };
  auto* cleanup =
      !is_stopped && vfs_hub_ ? vfs_hub_->GetCleanupExecutor() : nullptr;
  if (cleanup && !cleanup->IsOnCleanupExecutor() && cleanup->PostClose(close)) {
    return;
  }
  close();
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
