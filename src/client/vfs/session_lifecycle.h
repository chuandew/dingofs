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

#ifndef DINGOFS_CLIENT_VFS_SESSION_LIFECYCLE_H_
#define DINGOFS_CLIENT_VFS_SESSION_LIFECYCLE_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>

#include "client/vfs/operation_tracker.h"
#include "common/status.h"

namespace dingofs {
namespace client {

class SessionLifecycle {
 public:
  Status BeginStart();
  void PublishRunning();
  void PublishStartFailure(const Status& status);

  std::optional<OperationTracker::Lease> TryEnter() {
    return operations_.TryEnter();
  }
  bool RunIfRunning(const std::function<bool()>& fn) const;

  Status PauseAndDrainForHandover(
      std::chrono::steady_clock::time_point deadline);
  void ResumeHandoverAdmit();
  void CancelHandoverDrain();

  struct StopDecision {
    enum class Action : uint8_t { kRunStop, kAlreadyStopped, kModeConflict };
    Action action;
    Status status;
  };

  StopDecision BeginStop(bool handover);
  void WaitOperationDrain();
  void FinishStop(const Status& final_status);

 private:
  friend class SessionLifecycleTestPeer;
  enum class State : uint8_t {
    kCreated,
    kStarting,
    kRunning,
    kQuiescing,
    kStopped,
  };

  void ResumeHandoverAdmitLocked();

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  State state_{State::kCreated};
  OperationTracker operations_;
  bool handover_admit_paused_{false};
  bool handover_drain_cancelled_{false};
  static_assert(std::atomic<bool>::is_always_lock_free);
  std::atomic<bool> handover_stop_or_cancel_{false};
  Status stop_status_;
  bool stop_handover_{false};
};

}  // namespace client
}  // namespace dingofs

#endif  // DINGOFS_CLIENT_VFS_SESSION_LIFECYCLE_H_
