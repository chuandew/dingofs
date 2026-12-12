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

#include "common/writemempool/write_credit.h"

#include <utility>

#include "common/writemempool/write_mem_pool.h"

namespace dingofs {

WriteCredit::~WriteCredit() { Reset(); }

WriteCredit::WriteCredit(WriteCredit&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr)),
      count_(std::exchange(other.count_, 0)) {}

WriteCredit& WriteCredit::operator=(WriteCredit&& other) noexcept {
  if (this == &other) return *this;
  Reset();
  pool_ = std::exchange(other.pool_, nullptr);
  count_ = std::exchange(other.count_, 0);
  return *this;
}

void WriteCredit::Reset() {
  auto* pool = std::exchange(pool_, nullptr);
  const size_t n = std::exchange(count_, 0);
  if (pool != nullptr && n > 0) pool->ReleaseCredits(n);
}

}  // namespace dingofs
