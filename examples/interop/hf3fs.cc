#include <common/utils/DownwardBytes.h>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <jemalloc/jemalloc.h>
#include <string_view>
#include <utility>

import mbytes;

// 3FS owns the full allocation. Its data() points into the used suffix.
struct arena_allocator {
  static constexpr std::size_t kDefaultSize = 1024;
  static inline unsigned arena;
  static inline unsigned releases = 0;
  static std::uint8_t *allocate(std::size_t n) {
    auto *p = mallocx(n, MALLOCX_ARENA(arena) | MALLOCX_TCACHE_NONE);
    if (!p)
      std::abort();
    return static_cast<std::uint8_t *>(p);
  }
  static void deallocate(std::uint8_t *p, std::size_t n) noexcept {
    sdallocx(p, n, MALLOCX_TCACHE_NONE);
    ++releases;
  }
};

bool roundtrip() {
  hf3fs::DownwardBytes<arena_allocator> message;
  constexpr std::string_view payload = "payload", header = "XX";
  message.append(payload.data(), payload.size());
  message.append(header.data(), header.size());
  auto *start = message.data();
  auto packet =
      mbytes::bytes::from_owner(std::move(message), [](const auto &owner) {
        return mbytes::as_byte_span(std::string_view(owner));
      });
  auto body = packet.slice(header.size(), payload.size());
  packet = {};
  return !arena_allocator::releases &&
         body.data() == reinterpret_cast<std::byte *>(start + header.size()) &&
         mbytes::compare(mbytes::make_cursor(body),
                         mbytes::make_cursor(payload)) == 0;
}

int main() {
  std::size_t size = sizeof arena_allocator::arena;
  if (mallctl("arenas.create", &arena_allocator::arena, &size, nullptr, 0))
    return 1;
  const bool ok = roundtrip();
  char key[64];
  std::snprintf(key, sizeof key, "arena.%u.destroy", arena_allocator::arena);
  if (mallctl(key, nullptr, nullptr, nullptr, 0))
    return 1;
  return ok && arena_allocator::releases == 1 ? 0 : 1;
}
