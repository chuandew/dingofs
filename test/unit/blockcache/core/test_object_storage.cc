// Copyright (c) 2026 dingodb.com, Inc.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include "common/blockaccess/accesser_common.h"

namespace dingofs::blockcache::internal {

// Exercise the completion transform without starting a reactor.
Status ObjectCompletionStatus(const blockaccess::GetObjectAsyncContext& ctx);

TEST(ObjectStorageTest, ValidatesSuccessfulReadLength) {
  blockaccess::GetObjectAsyncContext ctx("test-key");
  ctx.len = 4;
  ctx.actual_len = 3;
  ctx.status = Status::OK();
  const auto status = ObjectCompletionStatus(ctx);
  EXPECT_TRUE(status.IsIoError()) << status.ToString();
  EXPECT_NE(
      status.ToString().find("short read key=test-key, expected=4, actual=3"),
      std::string::npos);

  ctx.actual_len = ctx.len + 1;
  EXPECT_TRUE(ObjectCompletionStatus(ctx).IsIoError());
  ctx.actual_len = ctx.len;
  EXPECT_TRUE(ObjectCompletionStatus(ctx).ok());
  ctx.actual_len = 0;
  ctx.status = Status::NotFound("missing");
  EXPECT_TRUE(ObjectCompletionStatus(ctx).IsNotFound());
}

}  // namespace dingofs::blockcache::internal
