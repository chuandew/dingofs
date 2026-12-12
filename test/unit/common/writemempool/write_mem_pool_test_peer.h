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

#ifndef DINGOFS_TEST_UNIT_COMMON_WRITEMEMPOOL_WRITE_MEM_POOL_TEST_PEER_H_
#define DINGOFS_TEST_UNIT_COMMON_WRITEMEMPOOL_WRITE_MEM_POOL_TEST_PEER_H_

#include <glog/logging.h>

#include "common/writemempool/write_mem_pool.h"

namespace dingofs {

class WriteMemPoolTestPeer {
 public:
  static size_t FreePhysicalPages(const WriteMemPool* pool) {
    return pool->page_pool_->TEST_FreePages();
  }

  static char* RemovePhysicalPage(WriteMemPool* pool) {
    char* page = nullptr;
    CHECK_EQ(pool->page_pool_->RequireBatch(&page, 1), 1);
    return page;
  }

  static void ReturnPhysicalPage(WriteMemPool* pool, char* page) {
    pool->page_pool_->ReleaseBatch(&page, 1);
  }
};

}  // namespace dingofs

#endif  // DINGOFS_TEST_UNIT_COMMON_WRITEMEMPOOL_WRITE_MEM_POOL_TEST_PEER_H_
