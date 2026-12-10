// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#include <fcntl.h>
#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <mutex>

#include "brpc/server.h"
#include "client/vfs/common/blocking_lane.h"
#include "client/vfs/metasystem/mds/metasystem.h"
#include "test/unit/client/vfs/mock/mock_compactor.h"

namespace dingofs::client::vfs::meta {
DECLARE_uint32(vfs_meta_worker_num);
DECLARE_uint32(vfs_meta_worker_max_pending_num);

namespace {
class ReleaseService : public pb::mds::MDSService {
 public:
  void GetMDSList(google::protobuf::RpcController* controller,
                  const pb::mds::GetMDSListRequest*,
                  pb::mds::GetMDSListResponse* response,
                  google::protobuf::Closure* done) override {
    auto* entry = response->add_mdses();
    entry->set_id(1);
    entry->mutable_location()->set_host("127.0.0.1");
    entry->mutable_location()->set_port(
        static_cast<brpc::Controller*>(controller)->local_side().port);
    entry->set_state(pb::mds::MDS_State_NORMAL);
    done->Run();
  }

  void Release(google::protobuf::RpcController*,
               const pb::mds::ReleaseRequest* req, pb::mds::ReleaseResponse*,
               google::protobuf::Closure* done) override {
    EXPECT_EQ(req->ino(), 42u);
    {
      std::lock_guard<std::mutex> lock(mu);
      sessions.push_back(req->session_id());
    }
    // Keeping the first RPC outstanding pins the only hash worker.
    if (req->session_id() == "first")
      first_reply.set_value(done);
    else {
      if (req->session_id() == "second") second_seen.set_value();
      done->Run();
    }
  }

  std::vector<std::string> Sessions() {
    std::lock_guard<std::mutex> lock(mu);
    return sessions;
  }

  std::promise<void> second_seen;
  std::promise<google::protobuf::Closure*> first_reply;

 private:
  std::mutex mu;
  std::vector<std::string> sessions;
};
}  // namespace

class MDSAsyncCloseTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(server_.AddService(&service_, brpc::SERVER_DOESNT_OWN_SERVICE),
              0);
    ASSERT_EQ(server_.Start("127.0.0.1:0", nullptr), 0);
    mds::FsInfoEntry info;
    info.set_fs_id(1);
    info.set_chunk_size(65536);
    info.mutable_partition_policy()->set_type(pb::mds::MONOLITHIC_PARTITION);
    info.mutable_partition_policy()->mutable_mono()->set_mds_id(1);
    FLAGS_vfs_meta_worker_num = 1;
    FLAGS_vfs_meta_worker_max_pending_num = 1;
    meta_ = MDSMetaSystem::New(info, ClientId{}, RPC(server_.listen_address()),
                               trace_, compactor_);
    ASSERT_TRUE(meta_->mds_client_.Init());
    ASSERT_TRUE(meta_->executor_.Init());
    meta_->file_session_map_.Put(42, 1, "first", O_RDONLY);
    meta_->file_session_map_.Put(42, 2, "second", O_RDWR);
    meta_->file_session_map_.Put(42, 3, "handoff", O_WRONLY);
  }

  void Drain() {
    meta_->executor_.Stop();
    server_.Stop(0);
    server_.Join();
  }

  gflags::FlagSaver flags_;
  ReleaseService service_;
  brpc::Server server_;
  TraceManager trace_;
  vfs::test::MockCompactor compactor_;
  MDSMetaSystemUPtr meta_;
};

TEST_F(MDSAsyncCloseTest, FullQueuePreservesSessionThroughHandoff) {
  using namespace std::chrono_literals;
  auto ctx = std::make_shared<Context>("close");
  Status s;
  EXPECT_TRUE(meta_->TryFlushLocal(ctx, 42, 1, &s));
  EXPECT_TRUE(s.ok());
  EXPECT_FALSE(meta_->TryFlushLocal(ctx, 42, 2, &s));
  BlockingLane lane(1);
  lane.Start();
  std::promise<void> resume_lane;
  ASSERT_TRUE(lane.PostPostCommit(
      [resume = resume_lane.get_future().share()] { resume.wait(); }));
  ASSERT_TRUE(meta_->Close(ctx, 42, 1).ok());
  auto first = service_.first_reply.get_future();
  ASSERT_EQ(first.wait_for(5s), std::future_status::ready);
  auto* reply = first.get();
  // One running + one queued exceeds the executor's max_pending of one.
  EXPECT_TRUE(meta_->Close(ctx, 42, 2).ok());
  auto handoff = std::async(std::launch::async, [&] {
    return meta_->TryAsyncClose(ctx, 42, 3, &lane);
  });
  EXPECT_EQ(handoff.wait_for(2s), std::future_status::ready);
  reply->Run();
  EXPECT_EQ(service_.second_seen.get_future().wait_for(5s),
            std::future_status::ready);
  EXPECT_THAT(service_.Sessions(), testing::ElementsAre("first", "second"));
  // The original fh has already been erased. A second close cannot recover its
  // session.
  resume_lane.set_value();
  EXPECT_TRUE(handoff.get().ok());
  EXPECT_TRUE(meta_->Close(ctx, 42, 3).ok());
  lane.Stop();
  Drain();
  EXPECT_THAT(service_.Sessions(),
              testing::ElementsAre("first", "second", "handoff"));
}
}  // namespace dingofs::client::vfs::meta
