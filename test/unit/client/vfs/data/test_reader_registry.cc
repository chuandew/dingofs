// Copyright (c) 2026 dingodb.com, Inc.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <future>
#include <thread>
#include <vector>

#include "client/vfs/data/reader/file_reader.h"
#include "client/vfs/data/reader/reader_registry.h"
#include "test/unit/client/vfs/test_base.h"

namespace dingofs::client::vfs {

class ReaderRegistryTest : public test::VFSTestBase {
 protected:
  void SetUp() override {
    ON_CALL(*mock_hub_, GetTraceManager())
        .WillByDefault(testing::Return(&trace_));
    EXPECT_CALL(*mock_meta_system_, GetAttr)
        .WillRepeatedly([](auto, auto, Attr* attr) {
          attr->length = 0;
          return Status::OK();
        });
  }

  void ReadAtEof(FileReader* reader) {
    DataBuffer out;
    std::promise<Status> result;
    reader->ReadAsync(ctx_, &out, 1, 0, nullptr, [&](Status s, uint64_t n) {
      EXPECT_EQ(0u, n);
      result.set_value(s);
    });
    EXPECT_TRUE(result.get_future().get().ok());
  }

  uint64_t Epoch(FileReader* reader) {
    std::lock_guard<std::mutex> lock(reader->mutex_);
    return reader->invalidate_epoch_;
  }

  TraceManager trace_;
};

TEST_F(ReaderRegistryTest, InvalidateSkipsUnreadAndPinsOverflowReaders) {
  constexpr Ino kIno = 42;
  std::vector<FileReader*> readers;
  for (int fh = 0; fh < 12; ++fh) {
    auto* reader = new FileReader(mock_hub_, fh, kIno);
    reader->AcquireRef();
    reader_registry_->Register(reader);
    readers.push_back(reader);
    EXPECT_FALSE(reader->HasEverRead());
  }
  reader_registry_->InvalidateByIno(kIno, 0, 1);
  for (auto* reader : readers) EXPECT_EQ(0u, Epoch(reader));

  // Keep one write-only handle beside more active readers than fit inline.
  for (size_t i = 1; i < readers.size(); ++i) ReadAtEof(readers[i]);
  reader_registry_->InvalidateByIno(kIno, 0, 1);
  for (size_t i = 0; i < readers.size(); ++i) {
    auto* reader = readers[i];
    EXPECT_EQ(i != 0, reader->HasEverRead());
    EXPECT_EQ(i == 0 ? 0u : 1u, Epoch(reader));
    reader_registry_->Unregister(reader);
    reader->Close();
    reader->ReleaseRef();
  }
}

TEST_F(ReaderRegistryTest, InvalidationRacesReaderLifetimesAcrossAllShards) {
  constexpr int kInodes = 128;
  std::atomic<bool> done{false};
  std::thread invalidator([&] {
    while (!done.load()) {
      for (int i = 0; i < kInodes; ++i)
        reader_registry_->InvalidateByIno(1000 + i, 0, 1);
    }
  });
  std::vector<std::thread> workers;
  for (int id = 0; id < 4; ++id) {
    workers.emplace_back([&, id] {
      for (int i = id; i < kInodes; i += 4) {
        auto* reader = new FileReader(mock_hub_, i, 1000 + i);
        reader->AcquireRef();
        reader_registry_->Register(reader);
        ReadAtEof(reader);
        reader_registry_->InvalidateByIno(reader->GetIno(), 0, 1);
        EXPECT_GE(Epoch(reader), 1u);
        reader_registry_->Unregister(reader);
        reader->Close();
        reader->ReleaseRef();
      }
    });
  }
  for (auto& worker : workers) worker.join();
  done.store(true);
  invalidator.join();
  EXPECT_EQ(0u, reader_registry_->Size());
}

}  // namespace dingofs::client::vfs
