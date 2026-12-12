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

#include "client/vfs/data/slice/block_data.h"

#include <absl/container/inlined_vector.h>
#include <butil/iobuf.h>
#include <butil/time.h>
#include <fmt/format.h>
#include <glog/logging.h>

#include <algorithm>
#include <cstdint>
#include <utility>

namespace dingofs {
namespace client {
namespace vfs {

namespace {
bool PageBeforeIndex(const PageData& page, uint32_t index) {
  return page.index < index;
}

}  // namespace

void BlockData::FreePageData() {
  absl::InlinedVector<char*, 64> pages;
  pages.reserve(pages_.size());
  for (const auto& page : pages_) {
    pages.push_back(CHECK_NOTNULL(page.page));
  }
  pages_.clear();
  write_buffer_manager_->Release(pages.data(), pages.size());
}

PageData* BlockData::FindPageData(uint32_t page_index) {
  return const_cast<PageData*>(std::as_const(*this).FindPageData(page_index));
}

const PageData* BlockData::FindPageData(uint32_t page_index) const {
  if (pages_.empty() || page_index > pages_.back().index) return nullptr;
  if (page_index == pages_.back().index) return &pages_.back();
  auto it = std::lower_bound(pages_.begin(), pages_.end(), page_index,
                             PageBeforeIndex);
  return it->index == page_index ? &*it : nullptr;
}

void BlockData::InsertPageData(PageData&& page) {
  if (pages_.empty() || page.index > pages_.back().index) {
    pages_.push_back(std::move(page));
    return;
  }
  auto it = std::lower_bound(pages_.begin(), pages_.end(), page.index,
                             PageBeforeIndex);
  CHECK_NE(it->index, page.index);
  pages_.insert(it, std::move(page));
}

size_t BlockData::CountMissingPages(int32_t size, int32_t block_offset) const {
  CHECK_GT(size, 0);
  CHECK_GE(block_offset, 0);
  CHECK_LE(block_offset + size, context_.block_size);

  CHECK(block_offset == (block_offset_ + len_) ||
        (block_offset + size) == block_offset_)
      << fmt::format(
             "{} Reserve Illegal block_offset: {}, size: {}, block_data: {}",
             UUID(), block_offset, size, ToString());

  const int32_t page_size = context_.page_size;
  const uint32_t first = block_offset / page_size;
  const uint32_t last = (block_offset + size - 1) / page_size;
  size_t missing = 0;
  for (uint32_t index = first; index <= last; ++index) {
    if (!FindPageData(index)) ++missing;
  }
  return missing;
}

void BlockData::AttachPages(int32_t size, int32_t block_offset,
                            char* const* pages, size_t count) {
  CHECK_GT(size, 0);
  CHECK_GE(block_offset, 0);
  CHECK_LE(block_offset + size, context_.block_size);
  const int32_t page_size = context_.page_size;
  const uint32_t first = block_offset / page_size;
  const uint32_t last = (block_offset + size - 1) / page_size;
  size_t attached = 0;
  for (uint32_t index = first; index <= last; ++index) {
    if (FindPageData(index)) continue;
    CHECK_LT(attached, count);
    InsertPageData(PageData(vfs_hub_, index, page_size, pages[attached++],
                            index == first ? block_offset % page_size : 0));
  }
  CHECK_EQ(attached, count);
}

Status BlockData::ReservePages(int32_t size, int32_t block_offset,
                               WriteCredit* credit) {
  CHECK_NOTNULL(credit);
  const size_t missing = CountMissingPages(size, block_offset);
  if (missing == 0) {
    DCHECK(credit->Empty() || write_buffer_manager_->Owns(*credit));
    return Status::OK();
  }
  absl::InlinedVector<char*, 64> allocated(missing);
  DINGOFS_RETURN_NOT_OK(
      write_buffer_manager_->Allocate(credit, allocated.data(), missing));
  AttachPages(size, block_offset, allocated.data(), missing);
  return Status::OK();
}

void BlockData::ApplyWrite(ContextSPtr ctx, const char* buf, int32_t size,
                           int32_t block_offset) {
  auto span = vfs_hub_->GetTraceManager()->StartChildSpanFromContext(
      "BlockData::ApplyWrite", ctx);

  CHECK_GT(size, 0);
  CHECK_GE(block_offset, 0);
  CHECK_LE(block_offset + size, context_.block_size);

  CHECK(block_offset == (block_offset_ + len_) ||
        (block_offset + size) == block_offset_)
      << fmt::format(
             "{} Apply Illegal block_offset: {}, size: {}, block_data: {}",
             UUID(), block_offset, size, ToString());

  int32_t page_size = context_.page_size;
  uint32_t page_index = block_offset / page_size;
  int32_t page_offset = block_offset % page_size;
  const char* buf_pos = buf;
  int32_t remain_len = size;

  auto page_ctx = SpanScope::GetContext(span, ctx);
  // Every page was reserved already -- FindPageData must hit. No allocation.
  while (remain_len > 0) {
    int32_t write_size = std::min(remain_len, page_size - page_offset);
    PageData* page_data = FindPageData(page_index);
    CHECK_NOTNULL(page_data);

    page_data->Write(page_ctx, buf_pos, write_size, page_offset);

    remain_len -= write_size;
    buf_pos += write_size;
    page_offset = 0;
    ++page_index;
  }

  int32_t old_len = len_;
  int32_t old_block_offset = block_offset_;
  block_offset_ = std::min(block_offset_, block_offset);
  len_ += size;

  VLOG(6) << fmt::format(
      "{} ApplyWrite old_block_offset: {}, old_len: {}, updated: {}", UUID(),
      old_block_offset, old_len, ToString());
}

static void NoopDeleter(void* data) {}

IOBuffer BlockData::ToIOBuffer() const {
  butil::IOBuf iobuf;

  int32_t remain_len = len_;

  for (const auto& page_data : pages_) {
    CHECK_NOTNULL(page_data.page);

    int32_t data_size = page_data.data_len;
    char* data_ptr = page_data.page + page_data.data_offset;

    iobuf.append_user_data(data_ptr, data_size, NoopDeleter);

    remain_len -= data_size;

    VLOG(12) << fmt::format("{} Add page_data: {}, data_ptr: {} to IOBuffer",
                            UUID(), page_data.ToString(),
                            Helper::Char2Addr(data_ptr));
  }

  CHECK_EQ(remain_len, 0) << "BlockData::Flush Remaining len is not zero: "
                          << remain_len << ", block_data: " << ToString();

  VLOG(6) << fmt::format("{} Finish ToIOBuffer", UUID(), ToString());

  return IOBuffer(iobuf);
}

}  // namespace vfs
}  // namespace client
}  // namespace dingofs
