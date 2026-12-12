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

#ifndef DINGOFS_SRC_METRICS_METRIC_GUARD_H_
#define DINGOFS_SRC_METRICS_METRIC_GUARD_H_

#include <bvar/bvar.h>
#include <glog/logging.h>

#include <cstdint>
#include <initializer_list>

#include "common/metrics/metric.h"
#include "common/status.h"
#include "utils/timeutility.h"

namespace dingofs {
namespace metrics {

using ::dingofs::utils::TimeUtility;

template <typename T>
struct MetricGuard {
  explicit MetricGuard(T* rc, InterfaceMetric* metric, size_t count,
                       uint64_t start)
      : rc_(rc), metric_(metric), count_(count), start_(start) {}
  ~MetricGuard() {
    if (IsOk()) {
      metric_->bps.count << count_;
      metric_->qps.count << 1;
      auto duration = butil::cpuwide_time_us() - start_;
      metric_->latency << duration;
      metric_->latTotal << duration;
    } else {
      metric_->eps.count << 1;
    }
  }

 private:
  bool IsOk() const {
    if constexpr (std::is_same_v<T, Status>) {
      return rc_->ok();
    } else if constexpr (std::is_same_v<T, int>) {
      return *rc_ == 0;
    }
    return false;
  }
  T* rc_;
  InterfaceMetric* metric_;
  size_t count_;
  uint64_t start_;
};

// metric guard for one or more metrics collection
struct MetricListGuard {
  explicit MetricListGuard(bool* rc,
                           std::initializer_list<InterfaceMetric*> metrics,
                           uint64_t start)
      : rc_(rc), start_(start) {
    CHECK_LE(metrics.size(), kMaxMetrics);
    for (auto* metric : metrics) {
      if (metric) metrics_[count_++] = metric;
    }
  }

  ~MetricListGuard() {
    if (count_ == 0) return;
    const uint64_t duration = *rc_ ? butil::cpuwide_time_us() - start_ : 0;
    for (uint8_t i = 0; i < count_; ++i) {
      auto* metric = metrics_[i];
      if (*rc_) {
        metric->qps.count << 1;
        metric->latency << duration;
        metric->latTotal << duration;
      } else {
        metric->eps.count << 1;
      }
    }
  }

  static constexpr size_t kMaxMetrics = 4;
  bool* rc_;
  InterfaceMetric* metrics_[kMaxMetrics]{};
  uint8_t count_{0};
  uint64_t start_;
};

struct VFSRWMetricGuard {
  explicit VFSRWMetricGuard(Status* s, InterfaceMetric* metric, size_t* count,
                            bool enable = true)
      : s_(s),
        metric_(metric),
        count_(count),
        start_(enable ? butil::cpuwide_time_us() : 0),
        enable_(enable) {}

  ~VFSRWMetricGuard() {
    if (!enable_) {
      return;
    }
    if (s_->ok()) {
      metric_->bps.count << *count_;
      metric_->qps.count << 1;
      auto duration = butil::cpuwide_time_us() - start_;
      metric_->latency << duration;
      metric_->latTotal << duration;
    } else {
      metric_->eps.count << 1;
    }
  }

  Status* s_;
  InterfaceMetric* metric_;
  size_t* count_;
  uint64_t start_;
  bool enable_;
};

struct ClientOpMetricGuard {
  explicit ClientOpMetricGuard(
      std::initializer_list<metrics::OpMetric*> metric_list, bool enable = true)
      : enable_(enable) {
    if (!enable_) {
      return;
    }
    CHECK_LE(metric_list.size(), kMaxMetrics);
    start_ = butil::cpuwide_time_us();
    for (auto* metric : metric_list) {
      if (!metric) continue;
      metrics_[count_++] = metric;
      metric->inflightOpNum << 1;
    }
  }

  ~ClientOpMetricGuard() {
    if (!enable_ || count_ == 0) {
      return;
    }
    const uint64_t duration = op_ok_ ? butil::cpuwide_time_us() - start_ : 0;
    for (uint8_t i = 0; i < count_; ++i) {
      auto* metric = metrics_[i];
      metric->inflightOpNum << -1;
      if (op_ok_) {
        metric->qpsTotal << 1;
        metric->latency << duration;
        metric->latTotal << duration;
      } else {
        metric->ecount << 1;
      }
    }
  }

  void FailOp() { op_ok_ = false; }

  bool op_ok_{true};
  static constexpr size_t kMaxMetrics = 4;
  metrics::OpMetric* metrics_[kMaxMetrics]{};
  uint8_t count_{0};
  uint64_t start_{0};
  bool enable_;
};

struct LatencyGuard {
  bvar::LatencyRecorder* latencyRec;
  uint64_t startTimeUs;

  explicit LatencyGuard(bvar::LatencyRecorder* latency) {
    latencyRec = latency;
    startTimeUs = TimeUtility::GetTimeofDayUs();
  }

  ~LatencyGuard() {
    *latencyRec << (TimeUtility::GetTimeofDayUs() - startTimeUs);
  }
};

}  // namespace metrics
}  // namespace dingofs

#endif  // DINGOFS_SRC_METRICS_METRIC_GUARD_H_
