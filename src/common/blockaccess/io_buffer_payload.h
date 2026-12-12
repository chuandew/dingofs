// Copyright (c) 2026 dingodb.com, Inc. All Rights Reserved
// SPDX-License-Identifier: Apache-2.0

#ifndef DINGOFS_COMMON_BLOCKACCESS_IO_BUFFER_PAYLOAD_H_
#define DINGOFS_COMMON_BLOCKACCESS_IO_BUFFER_PAYLOAD_H_

#include "common/blockaccess/put_payload.h"
#include "common/io_buffer.h"

namespace dingofs::blockaccess {

inline PutPayload ToPutPayload(const IOBuffer& buffer) {
  // butil::IOBuf does not expose zero-length backing blocks, so every fetched
  // iovec satisfies PutPayload's non-empty segment invariant.
  auto iovs = buffer.Fetch();
  std::vector<PayloadSegment> segments;
  segments.reserve(iovs.size());
  for (const auto& iov : iovs) {
    segments.push_back({static_cast<const char*>(iov.iov_base), iov.iov_len});
  }
  return PutPayload::Build(std::move(segments));
}

}  // namespace dingofs::blockaccess

#endif  // DINGOFS_COMMON_BLOCKACCESS_IO_BUFFER_PAYLOAD_H_
