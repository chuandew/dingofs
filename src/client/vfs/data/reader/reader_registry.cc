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

#include "client/vfs/data/reader/reader_registry.h"

#include <glog/logging.h>

#include <iterator>
#include <vector>

#include "client/vfs/data/reader/file_reader.h"

namespace dingofs {
namespace client {
namespace vfs {

void ReaderRegistry::Register(FileReader* reader) {
  CHECK_NOTNULL(reader);
  const Ino ino = reader->GetIno();
  auto& shard = ShardFor(ino);
  std::lock_guard<std::mutex> lock(shard.mutex);
  CHECK(shard.readers[ino].insert(reader).second)
      << "FileReader registered more than once, ino: " << ino;
}

void ReaderRegistry::Unregister(FileReader* reader) {
  CHECK_NOTNULL(reader);
  const Ino ino = reader->GetIno();
  auto& shard = ShardFor(ino);
  std::lock_guard<std::mutex> lock(shard.mutex);
  auto it = shard.readers.find(ino);
  CHECK(it != shard.readers.end())
      << "FileReader inode is not registered: " << ino;
  CHECK_EQ(it->second.erase(reader), 1)
      << "FileReader is not registered for inode: " << ino;
  if (it->second.empty()) {
    shard.readers.erase(it);
  }
}

void ReaderRegistry::InvalidateByIno(Ino ino, int64_t offset, int64_t size) {
  FileReader* inline_readers[8];
  size_t inline_count = 0;
  std::vector<FileReader*> overflow_readers;
  {
    auto& shard = ShardFor(ino);
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.readers.find(ino);
    if (it == shard.readers.end()) return;
    for (auto* reader : it->second) {
      // Unregister takes this lock before the owning handle drops its ref.
      if (!reader->HasEverRead()) continue;
      if (inline_count < std::size(inline_readers)) {
        inline_readers[inline_count++] = reader;
      } else {
        overflow_readers.push_back(reader);
      }
      reader->AcquireRef();
    }
  }

  auto invalidate = [&](FileReader* reader) {
    reader->Invalidate(offset, size);
    reader->ReleaseRef();
  };
  for (size_t i = 0; i < inline_count; ++i) invalidate(inline_readers[i]);
  for (auto* reader : overflow_readers) invalidate(reader);
}

size_t ReaderRegistry::Size() const {
  size_t size = 0;
  for (const auto& shard : shards_) {
    std::lock_guard<std::mutex> lock(shard.mutex);
    for (const auto& entry : shard.readers) size += entry.second.size();
  }
  return size;
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
