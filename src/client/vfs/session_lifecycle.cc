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

#include "client/vfs/session_lifecycle.h"

#include <glog/logging.h>

namespace dingofs {
namespace client {

Status SessionLifecycle::BeginStart() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (state_ != State::kCreated) {
    return Status::InvalidParam("VFS can only be started once");
  }
  state_ = State::kStarting;
  return Status::OK();
}

void SessionLifecycle::PublishRunning() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state_ = State::kRunning;
    stop_status_ = Status::OK();
    operations_.OpenOnce();
  }
  cv_.notify_all();
}

void SessionLifecycle::PublishStartFailure(const Status& status) {
  FinishStop(status);
}

bool SessionLifecycle::RunIfRunning(const std::function<bool()>& fn) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_ == State::kRunning && fn();
}

Status SessionLifecycle::PauseAndDrainForHandover(
    std::chrono::steady_clock::time_point deadline) {
  std::unique_lock<std::mutex> lock(mutex_);
  auto stopping = [this] {
    return state_ != State::kRunning || handover_drain_cancelled_;
  };
  if (stopping()) return Status::Stop("session stopping");
  if (handover_admit_paused_) {
    return Status::InvalidParam("handover already draining");
  }
  handover_admit_paused_ = true;
  operations_.Pause();
  lock.unlock();

  // Close takes mutex_ then the tracker drain mutex. The drain predicate
  // already holds the latter, so it can only read the cancellation atomic.
  const bool drained = operations_.WaitForDrainUntil(deadline, [this] {
    return handover_stop_or_cancel_.load(std::memory_order_acquire);
  });

  lock.lock();
  if (stopping()) return Status::Stop("session stopping");
  if (!handover_admit_paused_) {
    return Status::Abort("handover drain resumed concurrently");
  }
  if (drained) return Status::OK();
  ResumeHandoverAdmitLocked();
  return Status::Timeout("handover drain timed out");
}

void SessionLifecycle::ResumeHandoverAdmitLocked() {
  if (!handover_admit_paused_) return;
  handover_admit_paused_ = false;
  operations_.Resume();
}

void SessionLifecycle::ResumeHandoverAdmit() {
  std::lock_guard<std::mutex> lock(mutex_);
  ResumeHandoverAdmitLocked();
}

void SessionLifecycle::CancelHandoverDrain() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    handover_drain_cancelled_ = true;
    handover_stop_or_cancel_.store(true, std::memory_order_release);
    ResumeHandoverAdmitLocked();
  }
  operations_.NotifyDrainWaiters();
}

SessionLifecycle::StopDecision SessionLifecycle::BeginStop(bool handover) {
  using Action = StopDecision::Action;
  std::unique_lock<std::mutex> lock(mutex_);
  while (state_ == State::kStarting) {
    if (cv_.wait_for(lock, std::chrono::seconds(30)) ==
        std::cv_status::timeout) {
      LOG(ERROR) << "VFS Stop still waiting for Start to finish";
    }
  }

  if (state_ == State::kCreated) {
    state_ = State::kStopped;
    stop_status_ = Status::OK();
    lock.unlock();
    cv_.notify_all();
    return {Action::kAlreadyStopped, Status::OK()};
  }
  if (state_ == State::kStopped) return {Action::kAlreadyStopped, stop_status_};
  if (state_ == State::kQuiescing) {
    const bool same_stop_mode = stop_handover_ == handover;
    cv_.wait(lock, [this] { return state_ == State::kStopped; });
    if (!same_stop_mode) {
      return {
          Action::kModeConflict,
          Status::InvalidParam(
              "concurrent VFS Stop requested with conflicting handover mode")};
    }
    return {Action::kAlreadyStopped, stop_status_};
  }

  CHECK(state_ == State::kRunning);
  handover_admit_paused_ = false;
  handover_stop_or_cancel_.store(true, std::memory_order_release);
  operations_.Close();
  state_ = State::kQuiescing;
  stop_handover_ = handover;
  lock.unlock();
  operations_.NotifyDrainWaiters();
  return {Action::kRunStop, Status::OK()};
}

void SessionLifecycle::WaitOperationDrain() { operations_.WaitForDrain(); }

void SessionLifecycle::FinishStop(const Status& final_status) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_status_ = final_status;
    state_ = State::kStopped;
  }
  cv_.notify_all();
}

}  // namespace client
}  // namespace dingofs
