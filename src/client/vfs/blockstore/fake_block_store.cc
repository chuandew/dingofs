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

#include "client/vfs/blockstore/fake_block_store.h"

#include <google/protobuf/descriptor.pb.h>

#include "client/common/const.h"
#include "client/vfs/hub/vfs_hub.h"

namespace dingofs {
namespace client {
namespace vfs {

FakeBlockStore::FakeBlockStore(VFSHub* hub, std::string uuid)
    : hub_(hub), uuid_(std::move(uuid)) {}

Status FakeBlockStore::Start() {
  if (started_) {
    return Status::OK();
  }

  started_.store(true);
  return Status::OK();
}

void FakeBlockStore::Shutdown() {
  if (!started_) {
    return;
  }

  started_.store(false);
}

void FakeBlockStore::RangeAsync(ContextSPtr ctx, RangeReq req,
                                StatusCallback callback) {
  auto span = hub_->GetTraceManager()->StartChildSpanFromContext(
      "FakeBlockStore::RangeAsync", ctx);
  // Fault writable backing for fake reads just as a storage read would.
  constexpr size_t kHugePageStride = 2ULL * 1024 * 1024;
  if (req.dst.base != nullptr) {
    for (size_t off = 0; off < req.dst.len; off += kHugePageStride) {
      req.dst.data()[off] = 0;
    }
  }
  SpanScope::End(span);
  callback(Status::OK());
}

void FakeBlockStore::PutAsync(ContextSPtr ctx, PutReq req,
                              StatusCallback callback) {
  (void)req;
  auto span = hub_->GetTraceManager()->StartChildSpanFromContext(
      "FakeBlockStore::PutAsync", ctx);
  SpanScope::End(span);
  callback(Status::OK());
}

void FakeBlockStore::PrefetchAsync(ContextSPtr ctx, PrefetchReq req,
                                   StatusCallback callback) {
  (void)req;

  auto span = hub_->GetTraceManager()->StartChildSpanFromContext(
      "FakeBlockStore::PrefetchAsync", ctx);
  SpanScope::End(span);
  callback(Status::OK());
}

void FakeBlockStore::DeleteAsync(ContextSPtr ctx, DeleteReq req,
                                   StatusCallback callback) {
  (void)req;

  auto span = hub_->GetTraceManager()->StartChildSpanFromContext(
      "FakeBlockStore::DeleteAsync", ctx);
  SpanScope::End(span);
  callback(Status::OK());
}

// utility
bool FakeBlockStore::EnableCache() const { return false; }

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
