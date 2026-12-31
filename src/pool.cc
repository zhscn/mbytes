module;
#include <atomic>
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>

module mbytes;

namespace mbytes {
struct buffer_pool::state final : detail::control_block {
  struct slot final : detail::control_block {
    detail::owner_ref pool;
    slot *next = nullptr;
    slot() noexcept : control_block(recycle, 0) {}
  };

  bytes_mut slab;
  std::size_t slot_size;
  std::unique_ptr<slot[]> slots;
  slot *head = nullptr;
  std::size_t free;
  std::mutex mutex;

  state(bytes_mut storage, std::size_t size)
      : control_block(
            [](control_block *p) noexcept { delete static_cast<state *>(p); }),
        slab(std::move(storage)), slot_size(size) {
    if (!size || !slab.empty() || !slab.capacity() || slab.capacity() % size)
      detail::range_error();
    free = slab.capacity() / size;
    slots = std::make_unique<slot[]>(free);
    for (std::size_t i = 0; i < free; ++i) {
      slots[i].next = head;
      head = &slots[i];
    }
  }

  static void recycle(control_block *p) noexcept {
    auto *entry = static_cast<slot *>(p);
    // Release the pool pin after unlocking. It can own the last reference
    // to the slab, the mutex and the slot itself.
    auto pin = std::move(entry->pool);
    auto *pool = static_cast<state *>(pin.get());
    std::lock_guard guard(pool->mutex);
    entry->next = pool->head;
    pool->head = entry;
    ++pool->free;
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
    : state_(new state(std::move(slab), slot_size)) {}

std::size_t buffer_pool::available() const {
  auto *pool = static_cast<state *>(state_.get());
  if (!pool)
    return 0;
  std::lock_guard guard(pool->mutex);
  return pool->free;
}

std::optional<bytes_mut> buffer_pool::try_acquire() const {
  auto *pool = static_cast<state *>(state_.get());
  if (!pool)
    return std::nullopt;
  std::lock_guard guard(pool->mutex);
  auto *entry = pool->head;
  if (!entry)
    return std::nullopt;
  pool->head = entry->next;
  --pool->free;
  entry->pool = state_;
  entry->refs.store(1, std::memory_order_relaxed);
  auto index = static_cast<std::size_t>(entry - pool->slots.get());
  auto space = pool->slab.writable_tail().subspan(index * pool->slot_size,
                                                  pool->slot_size);
  return bytes_mut(space, 0, detail::owner_ref(entry));
}
} // namespace mbytes
