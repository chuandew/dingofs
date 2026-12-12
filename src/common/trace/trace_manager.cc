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

#include "common/trace/trace_manager.h"

#include <glog/logging.h>

#include <utility>

#include "common/opentrace/tracer.h"
#include "common/sync_point.h"
#include "common/version.h"
#include "gflags/gflags.h"

namespace dingofs {

DEFINE_string(trace_service_name, "dingofs", "service name");

DEFINE_string(otlp_export_endpoint, "172.30.14.125:4317", "otlp export addrs");

DEFINE_uint32(trace_export_thread_num, 2, "otlp export thread num");

DEFINE_bool(enable_trace, false, "whether to enable trace");

TraceManager::TraceManager()
    : tracer_(OpenTeleMetryTracer(
          FLAGS_trace_service_name, FLAGS_otlp_export_endpoint,
          FLAGS_trace_export_thread_num, dingofs::GetGitCommitHash(),
          dingofs::GetGitVersion())) {
  TEST_SYNC_POINT("TraceManager::TraceManager:after_config_capture");
}

TraceManager::TraceManager(TraceManager&& other) noexcept
    : tracer_([&other] {
        CHECK(!other.IsStarted())
            << "cannot move-construct from a started TraceManager";
        return std::move(other.tracer_);
      }()) {}

TraceManager& TraceManager::operator=(TraceManager&& other) noexcept {
  if (this == &other) return *this;
  CHECK(!other.IsStarted()) << "cannot move-assign from a started TraceManager";
  Stop();
  tracer_ = std::move(other.tracer_);
  started_.store(false, std::memory_order_release);
  return *this;
}

bool TraceManager::Init() {
  if (IsStarted()) return true;
  if (!tracer_.Init()) return false;
  started_.store(true, std::memory_order_release);
  return true;
}

void TraceManager::Stop() {
  if (!started_.exchange(false, std::memory_order_acq_rel)) return;
  tracer_.Stop();
}

}  // namespace dingofs
