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

#ifndef DINGOFS_SRC_CLIENT_FUSE_UPGRADE_HANDOVER_CONTROLLER_H_
#define DINGOFS_SRC_CLIENT_FUSE_UPGRADE_HANDOVER_CONTROLLER_H_

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "client/fuse/upgrade/exit_arbiter.h"
#include "client/fuse/upgrade/handover_peer.h"
#include "client/fuse/upgrade/handover_session.h"
#include "client/fuse/upgrade/state_store.h"
#include "common/status.h"

namespace dingofs {
namespace client {
namespace fuse {

struct HandoverOptions {
  using StatfsWakeupFn =
      std::function<void(const std::string&, const std::atomic<bool>&)>;

  std::string mountpoint;
  uint32_t drain_timeout_ms{0};
  uint32_t statfs_interval_ms{0};
  StatfsWakeupFn statfs_wakeup_fn;
};

class HandoverController {
 public:
  using HandoverCheckpoint = std::function<Status()>;

  HandoverController(HandoverOptions options, HandoverPeer* peer,
                     HandoverSession* session);
  ~HandoverController();

  HandoverController(const HandoverController&) = delete;
  HandoverController& operator=(const HandoverController&) = delete;

  void Start();

  void Stop();

  using PreDrainFn =
      std::function<Status(std::chrono::steady_clock::time_point)>;
  using SimpleFn = std::function<void()>;
  using SupportsCheckpointFn = std::function<bool()>;
  void SetDrainHooks(PreDrainFn pre_drain, SimpleFn abort_drain,
                     SimpleFn cancel_drain = {});
  void SetSupportsCheckpoint(SupportsCheckpointFn fn);
  void SetExitArbiter(ExitArbiter* arbiter);

  void SetCheckpoint(HandoverCheckpoint checkpoint);

  bool RequestHandover();

 private:
  class HandoverRequestEvent;

  bool WaitForRequest();

  void Run();

  Status DrainSessionForHandover(const PreDrainFn& pre_drain);

  void AbortHandover(const Status& status, FuseUpgradeState prior,
                     const SimpleFn& abort_drain);

  void CommitHandover();

  HandoverOptions options_;
  HandoverPeer* peer_{nullptr};
  HandoverSession* session_{nullptr};

  std::mutex checkpoint_mutex_;
  PreDrainFn pre_drain_;
  SimpleFn abort_drain_;
  SimpleFn cancel_drain_;
  SupportsCheckpointFn supports_checkpoint_;
  ExitArbiter* exit_arbiter_{nullptr};
  HandoverCheckpoint checkpoint_;

  std::unique_ptr<HandoverRequestEvent> request_event_;
  std::thread thread_;
  std::atomic<bool> shutdown_{false};
  std::atomic<bool> started_{false};
};

}  // namespace fuse
}  // namespace client
}  // namespace dingofs

#endif  // DINGOFS_SRC_CLIENT_FUSE_UPGRADE_HANDOVER_CONTROLLER_H_
