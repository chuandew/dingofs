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

#include "common/status.h"

#include <cstdio>
#include <iterator>
#include <string>
#include <string_view>

#include "absl/base/optimization.h"
#include "fmt/core.h"
#include "fmt/format.h"

namespace dingofs {

Status::Status(Code code, int32_t p_errno, const StringSlice& msg,
               const StringSlice& msg2) {
  if (code == kOk && p_errno == kNone && msg.empty() && msg2.empty()) return;

  state_ = std::make_unique<State>(State{code, p_errno, {}});
  auto& message = state_->msg;
  message.reserve(msg.size() + (msg2.empty() ? 0 : 2 + msg2.size()));
  if (!msg.empty()) message.append(msg.data(), msg.size());
  if (!msg2.empty()) {
    message.append(": ");
    message.append(msg2.data(), msg2.size());
  }
}

std::string Status::ToString() const {
  if (ABSL_PREDICT_TRUE(state_ == nullptr)) return "OK";

  // Indexed by Code; must stay in the same order as the enum.
  static constexpr std::string_view kCodeNames[] = {
      "OK",           "Internal",        "Unknown",
      "Exist",        "NotExist",        "NoSpace",
      "BadFd",        "InvalidParam",    "NoPermission",
      "NotEmpty",     "NoFlush",         "NotSupport",
      "NameTooLong",  "MountPointExist", "MountFailed",
      "OutOfRange",   "NoData",          "IoError",
      "Stale",        "NoSys",           "NoPermitted",
      "NetError",     "NotFound",        "NotDirectory",
      "FileTooLarge", "EndOfFile",       "Abort",
      "CacheDown",    "CacheUnhealthy",  "CacheFull",
      "Stop",         "NotFit",          "Timeout",
      "OutOfMemory",  "Deleted",         "IsDirectory",
  };
  static_assert(std::size(kCodeNames) == kIsDirectory + 1,
                "kCodeNames must cover every Code value");

  const size_t index = static_cast<size_t>(state_->code);
  std::string unknown_name;  // backing storage when code is out of range
  std::string_view type;
  if (ABSL_PREDICT_TRUE(index < std::size(kCodeNames))) {
    type = kCodeNames[index];
  } else {
    unknown_name = std::to_string(index);
    type = unknown_name;
  }

  const bool has_errno = (state_->err != kNone);
  const bool has_msg = !state_->msg.empty();

  // fmt::format_int converts on the stack, avoiding the heap-allocated
  // temporary that fmt::format would produce.
  fmt::format_int errno_str(state_->err);

  // Exact size up front: at most one allocation on every path.
  std::string result;
  result.reserve(type.size() + (has_errno ? 10 + errno_str.size() : 0) +
                 (has_msg ? 2 + state_->msg.size() : 0));
  result.append(type);
  if (has_errno) {
    result.append(" (errno:");
    result.append(errno_str.data(), errno_str.size());
    result.append(") ");
  }

  if (has_msg) {
    result.append(": ");
    result.append(state_->msg);
  }

  return result;
}

}  // namespace dingofs
