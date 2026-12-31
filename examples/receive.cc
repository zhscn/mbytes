#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory_resource>
#include <span>
#include <utility>

import mbytes;

int main() {
  // Keep the backing store and its resource alive through both completions.
  alignas(64) std::array<std::byte, 4096> storage;
  std::pmr::monotonic_buffer_resource arena(storage.data(), storage.size(),
                                            std::pmr::null_memory_resource());
  auto slab = mbytes::bytes_mut::allocate(storage.size(), arena, 64);
  mbytes::buffer_pool pool(std::move(slab), 4096);
  auto slot = pool.try_acquire();
  if (!slot)
    return 1;

  // Simulate a receive completion with a two-byte big-endian length.
  constexpr std::array<unsigned char, 5> packet{0, 3, 'a', 'b', 'c'};
  if (!slot->append(std::as_bytes(std::span{packet})))
    return 1;
  auto message = std::move(*slot).freeze();
  auto length = mbytes::cursor(message).read_be<std::uint16_t>();
  if (!length || *length != message.size() - 2)
    return 1;
  message.remove_prefix(2);

  // Each posted send retains its own reference until local completion.
  auto first = message;
  auto second = std::move(message);
  first = {};
  if (pool.available() != 0)
    return 1;
  std::printf("payload: %zu bytes, free slots: %zu\n", second.size(),
              pool.available());
  second = {};
  std::printf("after both completions: %zu free slot\n", pool.available());
  return pool.available() == 1 ? 0 : 1;
}
