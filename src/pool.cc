module;
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

module mbytes;

namespace mbytes {
struct buffer_pool::state {
  std::unique_ptr<std::byte[]> slab;
  std::vector<std::byte *> free;
  std::size_t slot_size;
  std::mutex mutex;

  state(std::size_t count, std::size_t size) : slot_size(size) {
    if (!size || !count ||
        count > std::numeric_limits<std::size_t>::max() / size)
      detail::range_error();
    slab = std::make_unique_for_overwrite<std::byte[]>(count * size);
    free.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
      free.push_back(slab.get() + i * size);
  }
};

buffer_pool::buffer_pool(std::size_t slots, std::size_t slot_size)
    : state_(std::make_shared<state>(slots, slot_size)) {}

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
