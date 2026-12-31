module;
#include <cstddef>
#include <limits>
#include <span>
#include <sys/uio.h>

export module mbytes.posix;
export import mbytes;

export namespace mbytes {
struct iov_batch {
  std::size_t count;
  std::size_t size;
};

// POSIX reuses the writable iovec type for writev. These spans are send-only.
template <forward_byte_cursor C>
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
} // namespace mbytes
