module;
#include <cstddef>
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
[[nodiscard]] iov_batch fill_iov(cursor input, std::span<iovec> out) noexcept {
  iov_batch result{};
  while (result.count < out.size() && input.remaining()) {
    auto part = input.chunk();
    out[result.count++] = {const_cast<std::byte *>(part.data()), part.size()};
    result.size += part.size();
    (void)input.advance(part.size());
  }
  return result;
}
} // namespace mbytes
