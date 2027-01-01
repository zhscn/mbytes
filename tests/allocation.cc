#include <mbytes/ffi.h>

import std;
import mbytes;

namespace {
using namespace mbytes;
using namespace std::literals;

#define CHECK(e)                                                               \
  do {                                                                         \
    if (!(e)) {                                                                \
      std::cerr << __FILE__ << ':' << __LINE__ << ": " #e "\n";                \
      std::abort();                                                            \
    }                                                                          \
  } while (false)

// Keep the global allocation hooks in this test executable.
thread_local std::size_t calls;
#ifdef __cpp_exceptions
thread_local bool fail_next;
#endif

void *allocate(std::size_t n, std::size_t alignment = 1) {
  ++calls;
#ifdef __cpp_exceptions
  if (std::exchange(fail_next, false))
    throw std::bad_alloc{};
#endif
  if (!n)
    n = 1;
  void *p = nullptr;
  if (alignment <= alignof(std::max_align_t)) {
    p = std::malloc(n);
  } else if (n <= std::numeric_limits<std::size_t>::max() - (alignment - 1)) {
    p = std::aligned_alloc(alignment, n + (-n % alignment));
  }
  if (p)
    return p;
#ifdef __cpp_exceptions
  throw std::bad_alloc{};
#else
  std::abort();
#endif
}
} // namespace

void *operator new(std::size_t n) { return allocate(n); }
void *operator new[](std::size_t n) { return allocate(n); }
void *operator new(std::size_t n, std::align_val_t a) {
  return allocate(n, static_cast<std::size_t>(a));
}
void *operator new[](std::size_t n, std::align_val_t a) {
  return allocate(n, static_cast<std::size_t>(a));
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
void operator delete(void *p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void *p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void *p, std::size_t, std::align_val_t) noexcept {
  std::free(p);
}
void operator delete[](void *p, std::size_t, std::align_val_t) noexcept {
  std::free(p);
}

int main() {
  auto before = calls;
  auto storage = bytes_mut::allocate(4096);
  CHECK(calls == before + 1);
  before = calls;
  CHECK(storage.append(as_byte_span("abc"sv)));
  auto left = std::move(storage.split_to(1)).freeze();
  auto right = std::move(storage).freeze();
  CHECK(left.try_extend(right));
  auto part = left.slice(1, 2);
  auto copy = part;
  auto literal = bytes::from_static("abc"sv);
  auto suffix = literal.slice(1, 2);
  CHECK(compare(make_cursor(copy), make_cursor(suffix)) == 0);
  CHECK(calls == before);

  alignas(64) std::array<std::byte, 1024> arena;
  std::pmr::monotonic_buffer_resource resource(
      arena.data(), arena.size(), std::pmr::null_memory_resource());
  before = calls;
  {
    auto writable = bytes_mut::allocate(512, resource, 64);
    CHECK(writable.capacity() == 512);
  }
  CHECK(calls == before);

  buffer_pool pool(2, 64);
  before = calls;
  {
    auto slot = pool.try_acquire();
    CHECK(slot && slot->append(as_byte_span("abcd"sv)));
    auto *base = slot->view().data();
    for (int i = 0; i < 10000; ++i)
      *slot = bytes_mut::from_raw(std::move(*slot).into_raw());
    auto writer = std::move(*slot).into_raw();
    auto token = mbytes_mut_raw_freeze(&writer);
    auto *owner = token.owner;
    for (int i = 0; i < 10000; ++i) {
      auto data = bytes::from_raw(mbytes_raw_clone(&token));
      mbytes_raw_drop(&token);
      CHECK(data.data() == base && data.size() == 4);
      token = std::move(data).into_raw();
      CHECK(token.owner == owner);
    }
    mbytes_raw_drop(&token);
  }
  CHECK(pool.available() == 2 && calls == before);
  for (int i = 0; i < 10000; ++i) {
    auto slot = pool.try_acquire();
    CHECK(slot && slot->append(as_byte_span("abcd"sv)));
    auto data = std::move(*slot).freeze();
    auto hold = data.slice(1, 2);
    data = {};
    CHECK(pool.available() == 1 && hold.size() == 2);
  }
  CHECK(pool.available() == 2 && calls == before);

#ifdef __cpp_exceptions
  unsigned releases = 0;
  fail_next = true;
  try {
    (void)bytes_mut::adopt(arena, [&]() noexcept { ++releases; });
    CHECK(false);
  } catch (const std::bad_alloc &) {
    CHECK(releases == 1);
  }
#endif
}
