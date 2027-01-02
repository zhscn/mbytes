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

// One outstanding read owns the advertised windows until commit or cancel.
// The caller keeps the iovec array alive through I/O completion.
export class iov_receiver {
  std::deque<bytes_mut> blocks_;
  buffer_chain ready_;
  std::size_t block_size_;
  std::pmr::memory_resource *resource_ = nullptr;
  std::size_t pending_ = 0;

public:
  explicit iov_receiver(std::size_t block_size = 16 * 1024)
      : block_size_(block_size) {}
  explicit iov_receiver(std::pmr::memory_resource &resource,
                        std::size_t block_size = 16 * 1024)
      : ready_(resource), block_size_(block_size), resource_(&resource) {}
  iov_receiver(const iov_receiver &) = delete;
  iov_receiver &operator=(const iov_receiver &) = delete;

  [[nodiscard]] iov_batch prepare(std::span<iovec> out,
                                  std::size_t maximum = SSIZE_MAX) & {
    if (pending_ || !block_size_)
      return {};
#ifdef IOV_MAX
    out = out.first(std::min<std::size_t>(out.size(), IOV_MAX));
#endif
    maximum = std::min<std::size_t>(maximum, SSIZE_MAX);
    iov_batch batch{};
    while (batch.count < out.size() && batch.size < maximum) {
      if (batch.count == blocks_.size())
        blocks_.push_back(resource_
                              ? bytes_mut::allocate(block_size_, *resource_)
                              : bytes_mut::allocate(block_size_));
      auto space = blocks_[batch.count].writable_tail();
      auto n = std::min(space.size(), maximum - batch.size);
      out[batch.count++] = {space.data(), n};
      batch.size += n;
    }
    // Reserve every possible descriptor before the kernel consumes input.
    ready_.reserve_segments(batch.count);
    pending_ = batch.size;
    return batch;
  }

  void cancel() noexcept { pending_ = 0; }

  [[nodiscard]] std::optional<buffer_chain> commit(std::size_t n) & noexcept {
    if (!pending_ || n > pending_)
      return std::nullopt;
    pending_ = 0;
    while (n) {
      auto &block = blocks_.front();
      auto used = std::min(n, block.capacity());
      (void)block.commit(used);
      auto suffix = block.split_off(used);
      ready_.append(std::move(block).freeze());
      if (suffix.capacity())
        block = std::move(suffix);
      else
        blocks_.pop_front();
      n -= used;
    }
    return std::move(ready_);
  }
};
} // namespace mbytes
