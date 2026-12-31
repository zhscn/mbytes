module;
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

module mbytes;

namespace mbytes {
struct buffer_pool::state {
  bytes_mut slab;
  std::vector<std::byte *> free;
  std::size_t slot_size;
  std::mutex mutex;

  state(bytes_mut storage, std::size_t size)
      : slab(std::move(storage)), slot_size(size) {
    if (!size || !slab.empty() || !slab.capacity() || slab.capacity() % size)
      detail::range_error();
    auto count = slab.capacity() / size;
    auto *base = slab.writable_tail().data();
    free.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
      free.push_back(base + i * size);
  }
};

namespace {
bytes_mut make_slab(std::size_t count, std::size_t size) {
  if (!size || !count || count > std::numeric_limits<std::size_t>::max() / size)
    detail::range_error();
  return bytes_mut::allocate(count * size);
}
} // namespace

buffer_pool::buffer_pool(std::size_t slots, std::size_t slot_size)
    : buffer_pool(make_slab(slots, slot_size), slot_size) {}

buffer_pool::buffer_pool(bytes_mut slab, std::size_t slot_size)
    : state_(std::make_shared<state>(std::move(slab), slot_size)) {}

std::size_t buffer_pool::available() const {
  if (!state_)
    return 0;
  std::lock_guard guard(state_->mutex);
  return state_->free.size();
}

std::optional<bytes_mut> buffer_pool::try_acquire() const {
  if (!state_)
    return std::nullopt;
  std::byte *slot;
  {
    std::lock_guard guard(state_->mutex);
    if (state_->free.empty())
      return std::nullopt;
    slot = state_->free.back();
    state_->free.pop_back();
  }
  // Construct outside the lock. A failed control-block allocation also calls
  // the deleter.
  return bytes_mut::adopt({slot, state_->slot_size},
                          [pool = state_, slot]() noexcept {
                            std::lock_guard guard(pool->mutex);
                            pool->free.push_back(slot);
                          });
}
} // namespace mbytes
