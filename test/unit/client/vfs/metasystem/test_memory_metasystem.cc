// Copyright (c) 2026 dingodb.com, Inc.
// SPDX-License-Identifier: Apache-2.0

#include <absl/synchronization/barrier.h>
#include <fcntl.h>
#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "client/vfs/metasystem/memory/metasystem.h"
#include "common/meta.h"
#include "dingofs/error.pb.h"

namespace dingofs::client::vfs::memory {

class FileChunkMapTestPeer {
 public:
  static size_t ChunkCount(FileChunkMap& map, Ino ino) {
    auto& shard = map.GetShard(ino);
    std::lock_guard lock(shard.mu);
    return shard.chunk_map.at(ino).slices.size();
  }
};

namespace {

constexpr Ino kRoot = 1;

void ExpectMissing(const Status& status) {
  EXPECT_TRUE(status.IsNotFound()) << status.ToString();
  EXPECT_EQ(status.Errno(), pb::error::ENOT_FOUND);
  EXPECT_EQ(status.ToSysErrNo(), ENOENT);
}

TEST(MemoryMetaSystemTest, InstanceNamesAreIndependent) {
  MemoryMetaSystem a("fs_a"), b("fs_b");
  ASSERT_TRUE(a.Init(true).ok());
  ASSERT_TRUE(b.Init(true).ok());
  FsInfo first, second;
  ASSERT_TRUE(a.GetFsInfo(nullptr, &first).ok());
  ASSERT_TRUE(b.GetFsInfo(nullptr, &second).ok());
  EXPECT_EQ(first.name, "fs_a");
  EXPECT_EQ(second.name, "fs_b");
}

TEST(MemoryMetaSystemTest, MissingChunkReadDoesNotInsert) {
  FileChunkMap map;
  std::vector<Slice> slices{{1, 4, 0, 4, 0}};
  ASSERT_TRUE(map.Write(7, 0, slices).ok());
  ASSERT_TRUE(map.Read(7, 1, &slices).ok());
  EXPECT_TRUE(slices.empty());
  map.Truncate(7, 4097, 4096);
  EXPECT_EQ(FileChunkMapTestPeer::ChunkCount(map, 7), 1u);
  map.Truncate(8, 1, 4096);
  ExpectMissing(map.Read(8, 0, &slices));
  ASSERT_TRUE(map.Read(7, 0, &slices).ok());
  ASSERT_EQ(slices.size(), 1u);
  EXPECT_EQ(slices.front().id, 1u);
}

TEST(MemoryMetaSystemTest, RmDirRemovesOnlyTheNamedChildOfItsParent) {
  MemoryMetaSystem fs;
  ASSERT_TRUE(fs.Init(true).ok());
  Attr parent, first, second, attr;
  ASSERT_TRUE(fs.MkDir(nullptr, kRoot, "parent", 0, 0, 0700, &parent).ok());
  ASSERT_TRUE(fs.MkDir(nullptr, kRoot, "same", 0, 0, 0700, &first).ok());
  ASSERT_TRUE(fs.MkDir(nullptr, parent.ino, "same", 0, 0, 0700, &second).ok());
  const auto status = fs.RmDir(nullptr, kRoot, "parent");
  EXPECT_TRUE(status.IsNotEmpty());
  EXPECT_EQ(status.Errno(), pb::error::ENOT_EMPTY);
  EXPECT_EQ(status.ToSysErrNo(), ENOTEMPTY);
  EXPECT_TRUE(fs.Unlink(nullptr, kRoot, "same").IsNoPermitted());
  ASSERT_TRUE(fs.MkNod(nullptr, kRoot, "file", 0, 0, 0600, 0, &attr).ok());
  EXPECT_EQ(fs.RmDir(nullptr, kRoot, "file").ToSysErrNo(), ENOTDIR);
  EXPECT_TRUE(fs.Unlink(nullptr, kRoot, "file").ok());
  ASSERT_TRUE(fs.RmDir(nullptr, kRoot, "same").ok());
  ExpectMissing(fs.GetAttr(nullptr, first.ino, &attr));
  ExpectMissing(fs.RmDir(nullptr, kRoot, "same"));
  ASSERT_TRUE(fs.RmDir(nullptr, parent.ino, "same").ok());
  ExpectMissing(fs.GetAttr(nullptr, second.ino, &attr));
  EXPECT_TRUE(fs.RmDir(nullptr, kRoot, "parent").ok());
}

TEST(MemoryMetaSystemTest, ConcurrentUnlinksDropOnlyOneLink) {
  MemoryMetaSystem fs;
  ASSERT_TRUE(fs.Init(true).ok());
  Attr file, attr;
  ASSERT_TRUE(fs.MkNod(nullptr, kRoot, "file", 0, 0, 0600, 0, &file).ok());
  ASSERT_TRUE(fs.Link(nullptr, file.ino, kRoot, "alias", &attr).ok());

  absl::Barrier start(2);
  Status results[2];
  auto unlink = [&](int i) {
    start.Block();
    results[i] = fs.Unlink(nullptr, kRoot, "file");
  };
  std::thread other(unlink, 0);
  unlink(1);
  other.join();

  ASSERT_NE(results[0].ok(), results[1].ok());
  ExpectMissing(results[0].ok() ? results[1] : results[0]);
  ASSERT_TRUE(fs.Lookup(nullptr, kRoot, "alias", &attr).ok());
  EXPECT_EQ(attr.ino, file.ino);
  EXPECT_EQ(attr.nlink, 1u);
}

class MemoryMetaSystemFileTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(fs.Init(true).ok());
    Attr file;
    ASSERT_TRUE(fs.MkNod(nullptr, kRoot, "file", 0, 0, 0600, 0, &file).ok());
    ino = file.ino;
  }

  void Resize(uint64_t length) {
    Attr in, out;
    in.length = length;
    ASSERT_TRUE(fs.SetAttr(nullptr, ino, kSetAttrSize, in, &out).ok());
    ASSERT_TRUE(fs.GetAttr(nullptr, ino, &out).ok());
    EXPECT_EQ(out.length, length);
  }

  std::vector<Slice> Read(uint64_t index = 0) {
    uint64_t version = 0;
    std::vector<Slice> slices;
    EXPECT_TRUE(fs.ReadSlice(nullptr, ino, index, 0, &slices, version).ok());
    return slices;
  }

  MemoryMetaSystem fs;
  Ino ino{};
  const Slice page{1, 4096, 0, 4096, 0};
};

TEST_F(MemoryMetaSystemFileTest, DirectoryCannotBeOpenedOrLinkedAsFile) {
  Attr dir, after;
  ASSERT_TRUE(fs.MkDir(nullptr, kRoot, "dir", 0, 0, 0700, &dir).ok());
  ASSERT_GT(dir.length, 0u);
  for (int flags : {O_RDONLY, O_RDWR | O_TRUNC}) {
    auto s = fs.Open(nullptr, dir.ino, flags, 1, nullptr);
    EXPECT_EQ(s, Status::IsDirectory("directory"));
    EXPECT_EQ(s.ToSysErrNo(), EISDIR);
  }
  EXPECT_EQ(fs.Link(nullptr, dir.ino, kRoot, "alias", &after).ToSysErrNo(),
            EISDIR);
  ASSERT_TRUE(fs.GetAttr(nullptr, dir.ino, &after).ok());
  EXPECT_EQ(after.length, dir.length);
  ASSERT_TRUE(fs.RmDir(nullptr, kRoot, "dir").ok());
  ExpectMissing(fs.GetAttr(nullptr, dir.ino, &after));
}

TEST_F(MemoryMetaSystemFileTest, LinkAndSymlinkPreserveExistingEntries) {
  Attr attr;
  ASSERT_TRUE(fs.Link(nullptr, ino, kRoot, "alias", &attr).ok());
  EXPECT_EQ(attr.nlink, 2u);
  EXPECT_TRUE(fs.Link(nullptr, ino, kRoot, "alias", &attr).IsExist());
  EXPECT_TRUE(fs.Symlink(nullptr, kRoot, "alias", 0, 0, "file", &attr)
                  .IsExist());
  ASSERT_TRUE(fs.Lookup(nullptr, kRoot, "alias", &attr).ok());
  EXPECT_EQ(attr.ino, ino);
  EXPECT_EQ(attr.nlink, 2u);
  ASSERT_TRUE(fs.Symlink(nullptr, kRoot, "sym", 0, 0, "file", &attr).ok());
  EXPECT_TRUE(fs.Link(nullptr, attr.ino, kRoot, "other", &attr).IsInternal());
  ExpectMissing(fs.Link(nullptr, ino, 999, "alias", &attr));
  ExpectMissing(fs.Symlink(nullptr, 999, "sym", 0, 0, "file", &attr));
}

TEST_F(MemoryMetaSystemFileTest, LinkRacingUnlinkNeverLeavesDanglingName) {
  absl::Barrier start(2);
  std::thread unlink([&] {
    start.Block();
    EXPECT_TRUE(fs.Unlink(nullptr, kRoot, "file").ok());
  });
  Attr attr;
  start.Block();
  auto s = fs.Link(nullptr, ino, kRoot, "alias", &attr);
  unlink.join();
  if (s.ok()) {
    EXPECT_EQ(attr.nlink, 2u);
    ASSERT_TRUE(fs.Lookup(nullptr, kRoot, "alias", &attr).ok());
    EXPECT_EQ(attr.ino, ino);
    EXPECT_EQ(attr.nlink, 1u);
  } else {
    ExpectMissing(s);
    // Lookup alone would also miss a dangling dentry.
    ASSERT_TRUE(fs.MkNod(nullptr, kRoot, "alias", 0, 0, 0600, 0, &attr).ok());
  }
}

TEST_F(MemoryMetaSystemFileTest, CreateRacingUnlinkPinsInodeUntilClose) {
  absl::Barrier start(2);
  Status removed;
  std::thread unlink([&] {
    start.Block();
    removed = fs.Unlink(nullptr, kRoot, "new");
  });
  Attr file, attr;
  start.Block();
  auto s = fs.Create(nullptr, kRoot, "new", 0, 0, 0600, O_CREAT | O_RDWR,
                     &file, 1);
  unlink.join();
  ASSERT_TRUE(s.ok()) << s.ToString();
  if (removed.IsNotFound()) removed = fs.Unlink(nullptr, kRoot, "new");
  ASSERT_TRUE(removed.ok());
  ASSERT_TRUE(fs.GetAttr(nullptr, file.ino, &attr).ok());
  EXPECT_EQ(attr.nlink, 0u);
  ASSERT_TRUE(fs.Close(nullptr, file.ino, 1).ok());
  ExpectMissing(fs.GetAttr(nullptr, file.ino, &attr));
}

TEST_F(MemoryMetaSystemFileTest, DuplicateCreatePreservesDataUnlessTruncated) {
  ASSERT_TRUE(fs.WriteSlice(nullptr, ino, 0, 0, {page}).ok());
  Attr attr;
  auto create = [&](int flags) {
    return fs.Create(nullptr, kRoot, "file", 0, 0, 0600,
                     O_CREAT | O_RDWR | flags, &attr, 1);
  };
  auto exclusive = create(O_EXCL | O_TRUNC);
  ASSERT_TRUE(exclusive.IsExist());
  EXPECT_EQ(exclusive.Errno(), pb::error::EEXISTED);
  EXPECT_TRUE(create(0).IsExist());
  EXPECT_TRUE(create(O_TRUNC).IsExist());
  ASSERT_TRUE(fs.Lookup(nullptr, kRoot, "file", &attr).ok());
  EXPECT_EQ(attr.ino, ino);
  EXPECT_EQ(attr.length, 4096u);
  const auto slices = Read();
  ASSERT_EQ(slices.size(), 1u);
  EXPECT_EQ(slices[0].id, page.id);
  ASSERT_TRUE(fs.Open(nullptr, ino, O_RDWR | O_TRUNC, 1, nullptr).ok());
  ASSERT_TRUE(fs.GetAttr(nullptr, ino, &attr).ok());
  EXPECT_EQ(attr.ino, ino);
  EXPECT_EQ(attr.length, 0u);
  EXPECT_TRUE(Read().empty());
  EXPECT_TRUE(fs.Close(nullptr, ino, 1).ok());
}

TEST_F(MemoryMetaSystemFileTest, UnlinkedFileLivesThroughLastClose) {
  ASSERT_TRUE(fs.Open(nullptr, ino, O_RDWR, 1, nullptr).ok());
  ASSERT_TRUE(fs.Open(nullptr, ino, O_RDWR, 2, nullptr).ok());
  ASSERT_TRUE(fs.Write(nullptr, ino, "abc", 0, 3, 1).ok());
  ASSERT_TRUE(fs.Unlink(nullptr, kRoot, "file").ok());
  Attr attr;
  ExpectMissing(fs.Lookup(nullptr, kRoot, "file", &attr));
  ASSERT_TRUE(fs.GetAttr(nullptr, ino, &attr).ok());
  EXPECT_EQ(attr.nlink, 0u);
  EXPECT_EQ(attr.length, 3u);
  ASSERT_TRUE(fs.Close(nullptr, ino, 1).ok());
  ASSERT_TRUE(fs.WriteSlice(nullptr, ino, 0, 2, {page}).ok());
  ASSERT_EQ(Read().size(), 1u);
  ASSERT_TRUE(fs.Close(nullptr, ino, 2).ok());
  ExpectMissing(fs.GetAttr(nullptr, ino, &attr));
  std::vector<Slice> slices;
  uint64_t version = 0;
  ExpectMissing(fs.ReadSlice(nullptr, ino, 0, 2, &slices, version));
}

TEST_F(MemoryMetaSystemFileTest, UnlinkRacingLastCloseReclaimsInodeAndChunks) {
  ASSERT_TRUE(fs.Open(nullptr, ino, O_RDWR, 1, nullptr).ok());
  ASSERT_TRUE(fs.WriteSlice(nullptr, ino, 0, 1, {page}).ok());
  absl::Barrier start(2);
  std::thread close([&] {
    start.Block();
    EXPECT_TRUE(fs.Close(nullptr, ino, 1).ok());
  });
  start.Block();
  EXPECT_TRUE(fs.Unlink(nullptr, kRoot, "file").ok());
  close.join();
  Attr attr;
  ExpectMissing(fs.GetAttr(nullptr, ino, &attr));
  std::vector<Slice> slices;
  uint64_t version = 0;
  ExpectMissing(fs.ReadSlice(nullptr, ino, 0, 1, &slices, version));
}

TEST_F(MemoryMetaSystemFileTest, DuplicateDirectoryAndRemoveXattr) {
  Attr dir, attr;
  ASSERT_TRUE(fs.MkDir(nullptr, kRoot, "dir", 0, 0, 0700, &dir).ok());
  EXPECT_TRUE(fs.MkDir(nullptr, kRoot, "dir", 0, 0, 0700, &attr).IsExist());
  EXPECT_TRUE(fs.MkDir(nullptr, kRoot, "file", 0, 0, 0700, &attr).IsExist());
  ASSERT_TRUE(fs.Lookup(nullptr, kRoot, "dir", &attr).ok());
  EXPECT_EQ(attr.ino, dir.ino);
  std::string value;
  ASSERT_TRUE(fs.SetXattr(nullptr, ino, "user.key", "abc", 0).ok());
  ASSERT_TRUE(fs.GetXattr(nullptr, ino, "user.key", &value).ok());
  EXPECT_EQ(value, "abc");
  ASSERT_TRUE(fs.RemoveXattr(nullptr, ino, "user.key").ok());
  value.clear();
  ASSERT_TRUE(fs.GetXattr(nullptr, ino, "user.key", &value).ok());
  EXPECT_TRUE(value.empty());
}

TEST(MemoryMetaSystemTest, DirectoryCookiesResumeAtNextSnapshotEntry) {
  MemoryMetaSystem fs;
  ASSERT_TRUE(fs.Init(true).ok());
  Attr attr;
  for (int i = 0; i < 300; ++i) {
    ASSERT_TRUE(
        fs.MkNod(nullptr, kRoot, std::to_string(i), 0, 0, 0600, 0, &attr).ok());
  }
  bool cache = false;
  ASSERT_TRUE(fs.OpenDir(nullptr, kRoot, 1, cache).ok());
  ASSERT_TRUE(fs.MkNod(nullptr, kRoot, "later", 0, 0, 0600, 0, &attr).ok());
  std::set<std::string> seen;
  uint64_t offset = 0;
  for (unsigned expected : {128u, 256u, 300u, 300u}) {
    uint32_t count = 0;
    auto visit = [&](const DirEntry& entry, uint64_t next) {
      EXPECT_EQ(next, offset + 1);
      offset = next;
      EXPECT_TRUE(seen.insert(entry.name).second);
      return offset % 128 != 0;
    };
    ASSERT_TRUE(
        fs.ReadDir(nullptr, kRoot, 1, offset, false, visit, count).ok());
    EXPECT_EQ(offset, expected);
    EXPECT_EQ(seen.size(), expected);
  }
  uint32_t count = 0;
  ASSERT_TRUE(fs.ReadDir(
                    nullptr, kRoot, 1, 0, false,
                    [](const DirEntry&, uint64_t next) {
                      EXPECT_EQ(next, 1u);
                      return false;
                    },
                    count)
                  .ok());
  EXPECT_TRUE(fs.ReleaseDir(nullptr, kRoot, 1).ok());
}

TEST(MemoryMetaSystemTest, RepeatedReadDirPreservesDirectoryLinks) {
  MemoryMetaSystem fs;
  ASSERT_TRUE(fs.Init(true).ok());
  Attr dir, file, attr;
  ASSERT_TRUE(fs.MkDir(nullptr, kRoot, "dir", 0, 0, 0700, &dir).ok());
  ASSERT_TRUE(fs.MkNod(nullptr, dir.ino, "file", 0, 0, 0600, 0, &file).ok());
  bool cache = false;
  ExpectMissing(fs.OpenDir(nullptr, file.ino, 0, cache));
  for (uint64_t fh = 1; fh <= 50; ++fh) {
    ASSERT_TRUE(fs.OpenDir(nullptr, dir.ino, fh, cache).ok());
    uint32_t count = 0;
    auto visit = [&](const DirEntry& entry, uint64_t) {
      EXPECT_EQ(entry.name, "file");
      EXPECT_EQ(entry.ino, file.ino);
      EXPECT_EQ(entry.attr.ino, file.ino);
      return true;
    };
    ASSERT_TRUE(fs.ReadDir(nullptr, dir.ino, fh, 0, true, visit, count).ok());
    EXPECT_EQ(count, 1u);
    ASSERT_TRUE(fs.ReleaseDir(nullptr, dir.ino, fh).ok());
    ASSERT_TRUE(fs.GetAttr(nullptr, dir.ino, &attr).ok());
    EXPECT_EQ(attr.nlink, 2u);
  }
}

TEST_F(MemoryMetaSystemFileTest, AppendSeesLogicalEofBeforeSliceFlush) {
  bool keep_cache = false;
  ASSERT_TRUE(fs.Open(nullptr, ino, O_WRONLY | O_APPEND, 1, &keep_cache).ok());
  Attr attr;
  for (uint64_t offset : {0u, 3u}) {
    ASSERT_TRUE(fs.GetAttr(nullptr, ino, &attr).ok());
    ASSERT_EQ(attr.length, offset);
    ASSERT_TRUE(fs.Write(nullptr, ino, "abc", attr.length, 3, 1).ok());
  }
  ASSERT_TRUE(fs.Write(nullptr, ino, "x", 0, 1, 1).ok());
  ASSERT_TRUE(fs.GetAttr(nullptr, ino, &attr).ok());
  EXPECT_EQ(attr.length, 6u);
  EXPECT_TRUE(Read().empty());
  EXPECT_TRUE(fs.Close(nullptr, ino, 1).ok());
  ExpectMissing(fs.Write(nullptr, ino + 1, "x", 0, 1, 1));
}

TEST_F(MemoryMetaSystemFileTest, SetModeReturnsLiveLength) {
  ASSERT_TRUE(fs.WriteSlice(nullptr, ino, 0, 0, {page}).ok());
  Attr mode, out;
  mode.mode = 0644;
  ASSERT_TRUE(fs.SetAttr(nullptr, ino, kSetAttrMode, mode, &out).ok());
  EXPECT_EQ(out.mode, mode.mode);
  EXPECT_EQ(out.length, 4096u);
}

TEST_F(MemoryMetaSystemFileTest, FallocateUpdatesTimesAndRejectsOverflow) {
  Resize(4096);
  Attr old, out;
  old.mtime = old.ctime = 1;
  for (int mode : {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                   FALLOC_FL_ZERO_RANGE}) {
    ASSERT_TRUE(fs.SetAttr(nullptr, ino, kSetAttrMtime | kSetAttrCtime, old,
                           &out).ok());
    ASSERT_TRUE(fs.Fallocate(nullptr, ino, mode, 1, 512).ok());
    ASSERT_TRUE(fs.GetAttr(nullptr, ino, &out).ok());
    EXPECT_EQ(out.length, 4096u);
    EXPECT_GT(out.mtime, old.mtime);
    EXPECT_GT(out.ctime, old.ctime);
  }
  EXPECT_TRUE(fs.Fallocate(nullptr, ino, 0, UINT64_MAX, 2).IsInvalidParam());
  ASSERT_TRUE(fs.GetAttr(nullptr, ino, &out).ok());
  EXPECT_EQ(out.length, 4096u);
}

TEST_F(MemoryMetaSystemFileTest, TruncateMasksOldTailAndDropsLaterChunks) {
  ASSERT_TRUE(fs.WriteSlice(nullptr, ino, 0, 0, {page}).ok());
  ASSERT_TRUE(fs.WriteSlice(nullptr, ino, 1, 0, {page}).ok());
  const uint64_t chunk_size = fs.GetFsInfo().chunk_size();
  Resize(123);
  Resize(chunk_size + 4096);
  auto slices = Read();
  ASSERT_EQ(slices.size(), 2u);
  EXPECT_EQ(slices.front().id, page.id);
  EXPECT_EQ(slices.back().id, 0u);
  EXPECT_EQ(slices.back().pos, 123);
  EXPECT_EQ(slices.back().End(), chunk_size);
  EXPECT_TRUE(Read(1).empty());

  Resize(0);
  Resize(4096);
  EXPECT_TRUE(Read().empty());
}

TEST_F(MemoryMetaSystemFileTest, OpenTruncClearsLengthAndSlices) {
  ASSERT_TRUE(fs.WriteSlice(nullptr, ino, 0, 0, {page}).ok());
  bool keep_cache = false;
  ASSERT_TRUE(fs.Open(nullptr, ino, O_TRUNC | O_WRONLY, 1, &keep_cache).ok());
  Attr attr;
  ASSERT_TRUE(fs.GetAttr(nullptr, ino, &attr).ok());
  EXPECT_EQ(attr.length, 0u);
  EXPECT_TRUE(Read().empty());
  EXPECT_TRUE(fs.Close(nullptr, ino, 1).ok());
}

TEST_F(MemoryMetaSystemFileTest, AllocationPreservesDataUnlessZeroing) {
  uint64_t version = 0;
  std::vector<Slice> missing;
  ExpectMissing(fs.ReadSlice(nullptr, ino + 1, 0, 0, &missing, version));
  ASSERT_TRUE(fs.Fallocate(nullptr, ino, 0, 0, 4096).ok());
  EXPECT_TRUE(Read().empty());
  ASSERT_TRUE(fs.WriteSlice(nullptr, ino, 0, 0, {page}).ok());
  ASSERT_TRUE(fs.Fallocate(nullptr, ino, 0, 32, 1024).ok());
  ASSERT_TRUE(fs.Fallocate(nullptr, ino, FALLOC_FL_KEEP_SIZE, 0, 8192).ok());
  Attr attr;
  ASSERT_TRUE(fs.GetAttr(nullptr, ino, &attr).ok());
  EXPECT_EQ(attr.length, 4096u);
  auto slices = Read();
  ASSERT_EQ(slices.size(), 1u);
  EXPECT_EQ(slices.front().id, page.id);

  ASSERT_TRUE(fs.Fallocate(nullptr, ino,
                           FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 256, 512)
                  .ok());
  ASSERT_TRUE(fs.Fallocate(nullptr, ino, FALLOC_FL_ZERO_RANGE, 2048, 32).ok());
  slices = Read();
  ASSERT_EQ(slices.size(), 3u);
  EXPECT_EQ(slices[1].id, 0u);
  EXPECT_EQ(slices[1].pos, 256);
  EXPECT_EQ(slices[1].len, 512);
  EXPECT_EQ(slices[2].id, 0u);
  EXPECT_EQ(slices[2].pos, 2048);
  EXPECT_EQ(slices[2].len, 32);
}

TEST_F(MemoryMetaSystemFileTest, InPlaceWriteUpdatesBothTimestamps) {
  ASSERT_TRUE(fs.WriteSlice(nullptr, ino, 0, 0, {page}).ok());
  Attr old, attr;
  old.mtime = old.ctime = 1;
  ASSERT_TRUE(
      fs.SetAttr(nullptr, ino, kSetAttrMtime | kSetAttrCtime, old, &attr).ok());
  ASSERT_TRUE(fs.WriteSlice(nullptr, ino, 0, 0, {page}).ok());
  ASSERT_TRUE(fs.GetAttr(nullptr, ino, &attr).ok());
  EXPECT_EQ(attr.length, 4096u);
  EXPECT_GT(attr.mtime, old.mtime);
  EXPECT_GT(attr.ctime, old.ctime);
  EXPECT_EQ(attr.mtime, attr.ctime);
}

TEST(MemoryMetaSystemTest, ConcurrentChunkWritesPreserveLengthAndSlices) {
  MemoryMetaSystem fs;
  ASSERT_TRUE(fs.Init(true).ok());
  Attr file;
  ASSERT_TRUE(fs.MkNod(nullptr, kRoot, "file", 0, 0, 0600, 0, &file).ok());
  const uint64_t chunk_size = fs.GetFsInfo().chunk_size();
  constexpr int kChunks = 8;
  constexpr int kSlices = 16;
  absl::Barrier start(kChunks);
  std::vector<std::thread> writers;
  for (int chunk = 0; chunk < kChunks; ++chunk) {
    writers.emplace_back([&, chunk] {
      start.Block();
      for (int i = 0; i < kSlices; ++i) {
        const int len = chunk + 1;
        Slice slice{static_cast<uint64_t>(chunk * kSlices + i + 1), len, 0, len,
                    i * len};
        ASSERT_TRUE(fs.WriteSlice(nullptr, file.ino, chunk, 0, {slice}).ok());
      }
    });
  }
  for (auto& writer : writers) writer.join();

  const uint64_t end = (kChunks - 1) * chunk_size + kSlices * kChunks;
  Attr attr;
  ASSERT_TRUE(fs.GetAttr(nullptr, file.ino, &attr).ok());
  EXPECT_EQ(attr.length, end);
  ASSERT_TRUE(fs.TryGetAttrLocal(nullptr, file.ino, &attr));
  EXPECT_EQ(attr.length, end);
  for (int chunk = 0; chunk < kChunks; ++chunk) {
    std::vector<Slice> slices;
    uint64_t version = 0;
    ASSERT_TRUE(
        fs.ReadSlice(nullptr, file.ino, chunk, 0, &slices, version).ok());
    ASSERT_EQ(slices.size(), kSlices);
    for (int i = 0; i < kSlices; ++i) {
      EXPECT_EQ(slices[i].id, chunk * kSlices + i + 1);
      EXPECT_EQ(slices[i].pos, i * (chunk + 1));
      EXPECT_EQ(slices[i].len, chunk + 1);
    }
  }
}

TEST(MemoryMetaSystemTest, ConcurrentWriteGetAttrAndUnlinkAcrossInodes) {
  MemoryMetaSystem fs;
  ASSERT_TRUE(fs.Init(true).ok());
  // Both the surviving and unlinked sets have more inodes than inode shards.
  std::array<Ino, 160> inos;
  for (size_t i = 0; i < inos.size(); ++i) {
    Attr attr;
    ASSERT_TRUE(
        fs.MkNod(nullptr, kRoot, std::to_string(i), 0, 0, 0600, 0, &attr).ok());
    inos[i] = attr.ino;
  }

  absl::Barrier start(3);
  std::thread writer([&] {
    start.Block();
    for (size_t i = 0; i < inos.size(); ++i) {
      const Ino ino = inos[i];
      const int len = static_cast<int>(ino);
      auto status = fs.WriteSlice(nullptr, ino, 0, 0, {{ino, len, 0, len, 0}});
      if (!status.ok()) {
        EXPECT_EQ(i % 2, 1u);
        ExpectMissing(status);
      }
    }
  });
  std::thread reader([&] {
    start.Block();
    for (size_t i = 0; i < inos.size(); ++i) {
      Ino ino = inos[i];
      Attr attr;
      auto lookup = fs.Lookup(nullptr, kRoot, std::to_string(i), &attr);
      if (!lookup.ok()) {
        EXPECT_EQ(i % 2, 1u);
        ExpectMissing(lookup);
      }
      auto status = fs.GetAttr(nullptr, ino, &attr);
      if (!lookup.ok()) ExpectMissing(status);
      if (status.ok()) {
        EXPECT_EQ(attr.ino, ino);
        EXPECT_TRUE(attr.length == 0 || attr.length == ino);
      } else {
        EXPECT_EQ(i % 2, 1u);
        ExpectMissing(status);
      }
      Attr local;
      if (fs.TryGetAttrLocal(nullptr, ino, &local)) {
        EXPECT_TRUE(status.ok());
        EXPECT_EQ(local.ino, ino);
        EXPECT_TRUE(local.length == 0 || local.length == ino);
        if (status.ok()) EXPECT_GE(local.length, attr.length);
      } else {
        EXPECT_EQ(i % 2, 1u);
      }
    }
  });
  start.Block();
  for (size_t end = inos.size(); end > 0; end -= 2) {
    EXPECT_TRUE(fs.Unlink(nullptr, kRoot, std::to_string(end - 1)).ok());
  }
  writer.join();
  reader.join();

  for (size_t i = 0; i < inos.size(); ++i) {
    Attr attr;
    Ino ino = inos[i];
    if (i % 2 == 1) {
      ExpectMissing(fs.GetAttr(nullptr, ino, &attr));
      EXPECT_FALSE(fs.TryGetAttrLocal(nullptr, ino, &attr));
      ExpectMissing(fs.Lookup(nullptr, kRoot, std::to_string(i), &attr));
      ExpectMissing(fs.Unlink(nullptr, kRoot, std::to_string(i)));
      ExpectMissing(fs.Open(nullptr, ino, 0, 0, nullptr));
      continue;
    }
    ASSERT_TRUE(fs.Lookup(nullptr, kRoot, std::to_string(i), &attr).ok());
    EXPECT_EQ(attr.ino, ino);
    EXPECT_EQ(attr.length, ino);
    ASSERT_TRUE(fs.TryGetAttrLocal(nullptr, ino, &attr));
    EXPECT_EQ(attr.length, ino);
    std::vector<Slice> slices;
    uint64_t version = 0;
    ASSERT_TRUE(fs.ReadSlice(nullptr, ino, 0, 0, &slices, version).ok());
    ASSERT_EQ(slices.size(), 1u);
    EXPECT_EQ(slices.front().id, ino);
    EXPECT_EQ(slices.front().len, ino);
  }
}

}  // namespace
}  // namespace dingofs::client::vfs::memory
