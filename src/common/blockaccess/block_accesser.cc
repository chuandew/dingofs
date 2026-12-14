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

#include "common/blockaccess/block_accesser.h"

#include <bthread/sys_futex.h>

#include <algorithm>
#include <climits>
#include <memory>
#include <utility>

#include "common/blockaccess/block_access_log.h"
#include "common/blockaccess/daos/daos_accesser.h"
#include "common/blockaccess/fake/fake_accesser.h"
#include "common/blockaccess/fake/fake_poller_accesser.h"
#include "common/blockaccess/files/file_accesser.h"
#include "common/blockaccess/rados/rados_accesser.h"
#include "common/blockaccess/s3/s3_accesser.h"
#include "common/metrics/blockaccess/block_accesser.h"
#include "common/metrics/metric_guard.h"
#include "common/status.h"
#include "utils/dingo_define.h"
#include "utils/scoped_cleanup.h"

namespace dingofs {
namespace blockaccess {

using metrics::MetricGuard;
using metrics::blockaccess::BlockMetric;

static auto& g_block_metric = BlockMetric::GetInstance();

static bvar::Adder<uint64_t> block_put_async_num("block_put_async_num");
static bvar::Adder<uint64_t> block_put_sync_num("block_put_sync_num");
static bvar::Adder<uint64_t> block_get_async_num("block_get_async_num");
static bvar::Adder<uint64_t> block_get_sync_num("block_get_sync_num");
static bvar::Adder<uint64_t> block_delete_async_num("block_delete_async_num");
static bvar::Adder<uint64_t> block_batch_delete_async_num(
    "block_batch_delete_async_num");

using dingofs::utils::kMB;

static const char* PrettyBool(bool b) { return b ? "true" : "false"; }

static size_t LogArgument(const std::list<std::string>& keys) {
  return keys.size();
}

static std::string LogArgument(const std::string& key) {
  return BAIDU_UNLIKELY(FLAGS_block_access_logging) ? key : std::string();
}

// A completion returns credits without acquiring a submitter's mutex. The
// generation closes the race between observing insufficient credit and sleep.
void BlockAccesserImpl::AsyncRequestInflightBytesThrottle::OnStart(
    uint64_t len) {
  for (;;) {
    int generation = generation_.load();
    auto used = inflight_bytes_.load();
    // An oversized request can make progress alone.
    if (used &&
        len > max_inflight_bytes_ - std::min(used, max_inflight_bytes_)) {
      bthread::futex_wait_private(&generation_, generation, nullptr);
    } else if (inflight_bytes_.compare_exchange_weak(used, used + len)) {
      return;
    }
  }
}

void BlockAccesserImpl::AsyncRequestInflightBytesThrottle::OnComplete(
    uint64_t len) {
  inflight_bytes_.fetch_sub(len);
  generation_.fetch_add(1);
  bthread::futex_wake_private(&generation_, INT_MAX);
}

bool BlockAccesserImpl::IsNonBlockingAsync() const {
  return options_.type == AccesserType::kDaos && !FLAGS_use_fake_block_access &&
         !FLAGS_use_fake_poller_accesser && FLAGS_daos_inline_submit &&
         !options_.throttle_options.HasRateLimit() &&
         options_.throttle_options.maxAsyncRequestInflightBytes == 0;
}

Status BlockAccesserImpl::Init() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  if (data_accesser_) return Status::OK();
  if (FLAGS_use_fake_poller_accesser) {
    data_accesser_ = std::make_unique<FakePollerAccesser>(
        FLAGS_fake_poller_threads, FLAGS_fake_poller_latency_us);
    container_name_ = "fake_poller";
  } else if (FLAGS_use_fake_block_access) {
    data_accesser_ = std::make_unique<FakeAccesser>();
    container_name_ = "fake_block";
    LOG(WARNING) << "use fake block accesser";
  } else {
    if (options_.type == AccesserType::kS3) {
      data_accesser_ = std::make_unique<S3Accesser>(options_.s3_options);
      container_name_ = options_.s3_options.s3_info.bucket_name;
    } else if (options_.type == AccesserType::kRados) {
      data_accesser_ = std::make_unique<RadosAccesser>(options_.rados_options);
      container_name_ = options_.rados_options.pool_name;
    } else if (options_.type == AccesserType::kLocalFile) {
      data_accesser_ =
          std::make_unique<FileAccesser>(options_.file_options.path);
      container_name_ = options_.file_options.path;
    } else if (options_.type == AccesserType::kDaos) {
      data_accesser_ = std::make_unique<DaosAccesser>(options_.daos_options);
      container_name_ = options_.daos_options.EffectivePool() + "/" +
                        options_.daos_options.EffectiveContainer();
    } else {
      return Status::InvalidParam("unsupported accesser type");
    }
  }

  if (!data_accesser_->Init()) {
    data_accesser_->Stop();
    data_accesser_.reset();
    return Status::Internal("init data accesser fail");
  }

  domain_ = data_accesser_->GetCallbackDomain();
  if (options_.throttle_options.HasRateLimit()) {
    utils::ReadWriteThrottleParams params;
    params.iopsTotal.limit = options_.throttle_options.iopsTotalLimit;
    params.iopsRead.limit = options_.throttle_options.iopsReadLimit;
    params.iopsWrite.limit = options_.throttle_options.iopsWriteLimit;
    params.bpsTotal.limit = options_.throttle_options.bpsTotalMB * kMB;
    params.bpsRead.limit = options_.throttle_options.bpsReadMB * kMB;
    params.bpsWrite.limit = options_.throttle_options.bpsWriteMB * kMB;

    throttle_ = std::make_unique<utils::Throttle>();
    throttle_->UpdateThrottleParams(params);
  }
  if (options_.throttle_options.maxAsyncRequestInflightBytes > 0) {
    inflight_bytes_throttle_ =
        std::make_unique<AsyncRequestInflightBytesThrottle>(
            options_.throttle_options.maxAsyncRequestInflightBytes);
  }

  calls_.Open();
  return Status::OK();
}

Status BlockAccesserImpl::Stop() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  calls_.CloseAndWait();
  if (data_accesser_ != nullptr) {
    data_accesser_->Stop();
    data_accesser_.reset();
  }

  return Status::OK();
}

template <typename Context>
static void WrapCompletionFast(const std::shared_ptr<Context>& ctx,
                               bvar::Adder<uint64_t>& counter) {
  counter << 1;
  auto wrap = [&counter](auto origin) {
    return [&counter, origin = std::move(origin)](auto completed) mutable {
      counter << -1;
      // Restoring cb destroys this wrapper. Keep the target on the stack.
      auto callback = std::move(origin);
      completed->cb = callback;
      callback(completed);
    };
  };
  // A function pointer and the counter fit inline in std::function.
  using Callback = void (*)(const std::shared_ptr<Context>&);
  if (auto* callback = ctx->cb.template target<Callback>()) {
    ctx->cb = wrap(*callback);
  } else {
    ctx->cb = wrap(std::move(ctx->cb));
  }
}

// Legacy workers may outlive submission (including detached file I/O). Keep
// their backend alive through completion. Poller backends drain in Stop().
template <typename Context, typename Subject, typename Record>
void BlockAccesserImpl::WrapCompletion(const std::shared_ptr<Context>& ctx,
                                       bvar::Adder<uint64_t>& counter,
                                       const Subject& subject, Record record,
                                       size_t bytes) {
  const bool poller_sensitive =
      GetCallbackDomain() == CallbackDomain::kPollerSensitive;
  if (poller_sensitive && !(bytes && inflight_bytes_throttle_)) {
    WrapCompletionFast(ctx, counter);
    return;
  }
  counter << 1;
  if (!poller_sensitive) calls_.Retain();
  ctx->cb = [this, poller_sensitive, &counter, record,
             log_arg = LogArgument(subject),
             start_us = butil::cpuwide_time_us(), bytes,
             origin = std::move(ctx->cb)](auto completed) mutable {
    if (!poller_sensitive) record(*completed, log_arg, start_us);
    counter << -1;
    if (bytes && inflight_bytes_throttle_) {
      inflight_bytes_throttle_->OnComplete(bytes);
    }
    auto* ticket = poller_sensitive ? nullptr : &calls_;
    // Restoring the context destroys this wrapper. Use a local callback so
    // the caller can immediately resubmit the same context.
    auto callback = std::move(origin);
    completed->cb = callback;
    SCOPED_CLEANUP({
      if (ticket) ticket->Leave();
    });
    callback(completed);
  };
}

bool BlockAccesserImpl::ContainerExist() {
  if (!calls_.TryEnter()) return false;
  SCOPED_CLEANUP({ calls_.Leave(); });

  bool ok = false;
  BlockAccessLogGuard log(butil::cpuwide_time_us(), [&]() {
    return fmt::format("container_exist ({}) : {}", container_name_,
                       PrettyBool(ok));
  });

  ok = data_accesser_->ContainerExist();

  return ok;
}

Status BlockAccesserImpl::Put(const std::string& key,
                              const PutPayload& payload) {
  if (!calls_.TryEnter()) return Status::Stop("block accesser stopped");
  SCOPED_CLEANUP({ calls_.Leave(); });

  const size_t length = payload.Size();
  Status s;
  {
    BlockAccessLogGuard log(butil::cpuwide_time_us(), [&]() {
      return fmt::format("put_block ({}, {}) : {}", key, length,
                         PrettyBool(s.ok()));
    });
    // write block metrics
    MetricGuard<Status> guard(&s, &g_block_metric.write_block, length,
                              butil::cpuwide_time_us());

    block_put_sync_num << 1;

    auto dec = MakeScopedCleanup([&]() { block_put_sync_num << -1; });

    if (throttle_) {
      throttle_->Add(false, length);
    }

    s = data_accesser_->Put(key, payload);
  }
  return s;
}

static void RecordAsyncPut(PutObjectAsyncContext& ctx, const std::string& key,
                           int64_t start_us) {
  BlockAccessLogGuard log(start_us, [&] {
    return fmt::format("async_put_block ({}, {}) : {}", key, ctx.payload.Size(),
                       ctx.status.ToString());
  });
  MetricGuard<Status> guard(&ctx.status, &g_block_metric.write_block,
                            ctx.payload.Size(), start_us);
}

void BlockAccesserImpl::AsyncPut(
    const std::string& key, std::shared_ptr<PutObjectAsyncContext> context) {
  if (!calls_.TryEnter()) {
    context->status = Status::Stop("block accesser stopped");
    context->cb(context);
    return;
  }
  SCOPED_CLEANUP({ calls_.Leave(); });

  WrapCompletion(context, block_put_async_num, key, RecordAsyncPut,
                 context->payload.Size());

  if (throttle_) {
    throttle_->Add(false, context->payload.Size());
  }

  if (inflight_bytes_throttle_)
    inflight_bytes_throttle_->OnStart(context->payload.Size());

  data_accesser_->AsyncPut(key, context);
}

Status BlockAccesserImpl::Get(const std::string& key, std::string* data) {
  if (!calls_.TryEnter()) return Status::Stop("block accesser stopped");
  SCOPED_CLEANUP({ calls_.Leave(); });

  Status s;
  {
    BlockAccessLogGuard log(butil::cpuwide_time_us(), [&]() {
      return fmt::format("get_block ({}) : {}", key, PrettyBool(s.ok()));
    });
    const auto start_us = butil::cpuwide_time_us();

    block_get_sync_num << 1;
    auto dec = MakeScopedCleanup([&]() { block_get_sync_num << -1; });

    if (throttle_) {
      throttle_->Add(true, 1);
    }

    s = data_accesser_->Get(key, data);
    MetricGuard<Status> guard(&s, &g_block_metric.read_block, data->size(),
                              start_us);
  }
  return s;
}

static void RecordAsyncGet(GetObjectAsyncContext& ctx, const std::string& key,
                           int64_t start_us) {
  BlockAccessLogGuard log(start_us, [&] {
    return fmt::format("async_get_block ({}, {}, {}) : {}", key, ctx.offset,
                       ctx.len, ctx.status.ToString());
  });
  MetricGuard<Status> guard(&ctx.status, &g_block_metric.read_block, ctx.len,
                            start_us);
}

void BlockAccesserImpl::AsyncGet(
    const std::string& key, std::shared_ptr<GetObjectAsyncContext> context) {
  if (!calls_.TryEnter()) {
    context->status = Status::Stop("block accesser stopped");
    context->cb(context);
    return;
  }
  SCOPED_CLEANUP({ calls_.Leave(); });

  WrapCompletion(context, block_get_async_num, key, RecordAsyncGet,
                 context->len);

  if (throttle_) {
    throttle_->Add(true, context->len);
  }

  if (inflight_bytes_throttle_) inflight_bytes_throttle_->OnStart(context->len);

  data_accesser_->AsyncGet(key, context);
}

Status BlockAccesserImpl::Range(const std::string& key, off_t offset,
                                size_t length, char* buffer) {
  if (!calls_.TryEnter()) return Status::Stop("block accesser stopped");
  SCOPED_CLEANUP({ calls_.Leave(); });

  Status s;
  {
    BlockAccessLogGuard log(butil::cpuwide_time_us(), [&]() {
      return fmt::format("range_block ({}, {}, {}) : {}", key, offset, length,
                         PrettyBool(s.ok()));
    });
    // read s3 metrics
    MetricGuard<Status> guard(&s, &g_block_metric.read_block, length,
                              butil::cpuwide_time_us());

    block_get_sync_num << 1;
    auto dec = MakeScopedCleanup([&]() { block_get_sync_num << -1; });

    if (throttle_) {
      throttle_->Add(true, length);
    }

    s = data_accesser_->Range(key, offset, length, buffer);
  }
  return s;
}

bool BlockAccesserImpl::BlockExist(const std::string& key) {
  if (!calls_.TryEnter()) return false;
  SCOPED_CLEANUP({ calls_.Leave(); });

  bool ok = false;
  BlockAccessLogGuard log(butil::cpuwide_time_us(), [&]() {
    return fmt::format("block_exist ({}) : {}", key, PrettyBool(ok));
  });

  return (ok = data_accesser_->BlockExist(key));
}

Status BlockAccesserImpl::Delete(const std::string& key) {
  if (!calls_.TryEnter()) return Status::Stop("block accesser stopped");
  SCOPED_CLEANUP({ calls_.Leave(); });

  Status s;
  {
    BlockAccessLogGuard log(butil::cpuwide_time_us(), [&]() {
      return fmt::format("delete_block ({}) : {}", key, PrettyBool(s.ok()));
    });

    s = data_accesser_->Delete(key);
    if (!s.ok() && options_.type != AccesserType::kDaos &&
        !data_accesser_->BlockExist(key)) {
      s = Status::OK();
    }
  }
  return s;
}

static void RecordAsyncDelete(DeleteObjectAsyncContext& ctx,
                              const std::string& key, int64_t start_us) {
  BlockAccessLogGuard log(start_us, [&] {
    return fmt::format("async_delete_block ({}) : {}", key,
                       ctx.status.ToString());
  });
}

void BlockAccesserImpl::AsyncDelete(
    const std::string& key, std::shared_ptr<DeleteObjectAsyncContext> context) {
  if (!calls_.TryEnter()) {
    context->status = Status::Stop("block accesser stopped");
    context->cb(context);
    return;
  }
  SCOPED_CLEANUP({ calls_.Leave(); });

  WrapCompletion(context, block_delete_async_num, key, RecordAsyncDelete);

  data_accesser_->AsyncDelete(key, context);
}

Status BlockAccesserImpl::BatchDelete(const std::list<std::string>& keys) {
  if (!calls_.TryEnter()) return Status::Stop("block accesser stopped");
  SCOPED_CLEANUP({ calls_.Leave(); });

  Status s;
  {
    BlockAccessLogGuard log(butil::cpuwide_time_us(), [&]() {
      return fmt::format("delete_objects ({}) : {}", keys.size(),
                         PrettyBool(s.ok()));
    });

    s = data_accesser_->BatchDelete(keys);
  }
  return s;
}

static void RecordAsyncBatchDelete(BatchDeleteObjectAsyncContext& ctx,
                                   size_t count, int64_t start_us) {
  BlockAccessLogGuard log(start_us, [&] {
    return fmt::format("async_delete_objects ({}) : {}", count,
                       ctx.status.ToString());
  });
}

void BlockAccesserImpl::AsyncBatchDelete(
    const std::list<std::string>& keys,
    std::shared_ptr<BatchDeleteObjectAsyncContext> context) {
  if (!calls_.TryEnter()) {
    context->status = Status::Stop("block accesser stopped");
    context->cb(context);
    return;
  }
  SCOPED_CLEANUP({ calls_.Leave(); });

  WrapCompletion(context, block_batch_delete_async_num, keys,
                 RecordAsyncBatchDelete);

  data_accesser_->AsyncBatchDelete(keys, context);
}

}  // namespace blockaccess
}  // namespace dingofs
