module;
#include <limits.h>
#include <sys/uio.h>

export module mbytes.posix;

import std;
export import mbytes;

namespace mbytes {
export struct iov_batch {
  std::size_t count;
  std::size_t size;
};

// POSIX reuses the writable iovec type for writev. These spans are send-only.
export template <forward_byte_cursor C>
[[nodiscard]] iov_batch
fill_iov(C input, std::span<iovec> out) noexcept(noexcept(input.chunk()) &&
                                                 noexcept(input.advance(0))) {
  iov_batch result{};
  while (result.count < out.size() && !input.chunk().empty()) {
    auto part = input.chunk();
    if (part.size() > std::numeric_limits<std::size_t>::max() - result.size)
      break;
    out[result.count++] = {const_cast<std::byte *>(part.data()), part.size()};
    result.size += part.size();
    if (result.count < out.size())
      (void)input.advance(part.size());
  }
  return result;
}

// Project the chain's writable windows directly into the caller's array.
export [[nodiscard]] inline iov_batch
prepare_iov(buffer_chain &chain, std::span<iovec> out,
            std::size_t maximum = SSIZE_MAX) {
#ifdef IOV_MAX
  out = out.first(std::min<std::size_t>(out.size(), IOV_MAX));
#endif
  iov_batch batch{};
  batch.count =
      chain.prepare_many(out.size(), std::min<std::size_t>(maximum, SSIZE_MAX),
                         [&](std::size_t i, mutable_byte_span space) noexcept {
                           out[i] = {space.data(), space.size()};
                           batch.size += space.size();
                         });
  return batch;
}
} // namespace mbytes
