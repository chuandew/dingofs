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

#ifndef DINGOFS_CLIENT_DATA_BUFFER_H_
#define DINGOFS_CLIENT_DATA_BUFFER_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace dingofs {

// Opaque internal buffer type. Not for use by external consumers.
class IOBuffer;

namespace client {

/* Structure for scatter/gather I/O. */
struct IOVec {
  void* iov_base;   /* Pointer to data.  */
  uint64_t iov_len; /* Length of data.  */
};

// DataBuffer is the zero-copy read buffer passed to DingofsClient::Read().
// After Read() returns, use GatherIOVecs() or CopyTo() to access the data.
class DataBuffer {
 public:
  DataBuffer();

  ~DataBuffer();

  // Internal use only: returns the underlying IOBuffer for zero-copy writes.
  IOBuffer* RawIOBuffer();

  // Returns scatter/gather I/O vector. DataBuffer must remain alive while
  // using the returned iovecs.
  std::vector<IOVec> GatherIOVecs() const;

  // Copies up to dst_cap bytes into dst and returns the number copied.
  size_t CopyTo(void* dst, size_t dst_cap) const;

  std::string Describe() const;

 private:
  IOBuffer* io_buffer_;
};

}  // namespace client
}  // namespace dingofs

#endif  // DINGOFS_CLIENT_DATA_BUFFER_H_
