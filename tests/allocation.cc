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

  auto slot = bytes_mut::allocate(64);
  before = calls;
  {
    CHECK(slot.append(as_byte_span("abcd"sv)));
    auto *base = slot.view().data();
    for (int i = 0; i < 10000; ++i)
      slot = bytes_mut::from_raw(std::move(slot).into_raw());
    auto writer = std::move(slot).into_raw();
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
  CHECK(calls == before);

  buffer_chain chain;
  auto window = chain.prepare(10000);
  CHECK(window.size() >= 10000 && calls == before + 1);
  before = calls;
  for (int i = 0; i < 5000; ++i)
    CHECK(write_be<std::uint8_t>(chain, 1));
  chain.append(literal);
  for (int i = 0; i < 5000; ++i)
    CHECK(write_be<std::uint8_t>(chain, 2));
  CHECK(chain.segment_count() == 3 && calls == before);
  CHECK(chain.segments()[0].data() == window.data());
  CHECK(chain.segments()[2].data() == window.data() + 5000);

  buffer_chain many;
  CHECK(write_exact(many, as_byte_span("a"sv)));
  for (int i = 0; i < 3; ++i)
    many.append(literal);
  CHECK(many.segment_count() == 4);
#ifdef __cpp_exceptions
  fail_next = true;
  try {
    (void)many.prepare(1);
    CHECK(false);
  } catch (const std::bad_alloc &) {
    CHECK(many.segment_count() == 4 && many.size() == 10);
  }
#endif
  auto next = many.prepare(1);
  before = calls;
  next[0] = std::byte{7};
  CHECK(many.commit(1) && many.segment_count() == 5 && calls == before);
  CHECK(many.segments()[4].data() == many.segments()[0].data() + 1);

  buffer_chain prefix;
  prefix.append(literal);
  prefix.append(literal);
  buffer_chain dst;
  dst.append(literal);
  dst.append(literal);
  before = calls;
  dst.prepend(prefix);
  CHECK(dst.segment_count() == 4 && calls == before);
#ifdef __cpp_exceptions
  fail_next = true;
  try {
    dst.prepend(std::move(prefix));
    CHECK(false);
  } catch (const std::bad_alloc &) {
    CHECK(dst.segment_count() == 4 && dst.size() == 12);
    CHECK(prefix.segment_count() == 2 && prefix.size() == 6);
  }
#endif
  dst.prepend(std::move(prefix));
  CHECK(prefix.empty() && dst.segment_count() == 6);
  auto reserved = prefix.prepare(1).data();
  before = calls;
  prefix.append(std::move(dst));
  CHECK(dst.empty() && prefix.segment_count() == 6 && calls == before);
  CHECK(prefix.prepare(1).data() == reserved);

  buffer_chain reserved_chain;
  reserved_chain.reserve_segments(16);
  before = calls;
  for (int i = 0; i < 16; ++i)
    reserved_chain.append(literal);
  CHECK(calls == before);
  auto front = reserved_chain.split_to(4 * literal.size());
  reserved_chain.prepend(std::move(front));
  reserved_chain.pack(5);
  CHECK(calls == before && reserved_chain.segment_count() == 16);

  buffer_chain input(buffer_growth{4, 4});
  std::array<mutable_byte_span, 8> windows{};
  before = calls;
  CHECK(input.prepare_many(windows, 3) == 1 && calls == before + 1);
  CHECK(input.commit(0));
  for (int i = 0; i < 4; ++i)
    input.append(literal);
#ifdef __cpp_exceptions
  fail_next = true;
  try {
    (void)input.prepare_many(windows);
    CHECK(false);
  } catch (const std::bad_alloc &) {
    CHECK(input.size() == 12 && input.segment_count() == 4);
  }
#endif
  CHECK(input.prepare_many(windows) == windows.size());
  before = calls;
  CHECK(input.commit(0) && input.prepare_many(windows) == windows.size());
  for (auto part : windows)
    std::ranges::fill(part, std::byte{5});
  CHECK(input.commit(29) && calls == before);
  CHECK(input.segment_count() == 12 && input.size() == 41);
  CHECK(input.segments().back().size() == 1);

#ifdef __cpp_exceptions
  fail_next = true;
  try {
    reserved_chain.pack(6);
    CHECK(false);
  } catch (const std::bad_alloc &) {
    CHECK(reserved_chain.segment_count() == 16 && reserved_chain.size() == 48);
    for (auto &segment : reserved_chain.segments())
      CHECK(segment.data() == literal.data());
  }
  auto spare = many.writable_tail();
  fail_next = true;
  try {
    (void)many.prepare(spare.size() + 1);
    CHECK(false);
  } catch (const std::bad_alloc &) {
    CHECK(many.segment_count() == 5 && many.size() == 11);
    CHECK(many.writable_tail().data() == spare.data());
    CHECK(write_be<std::uint8_t>(many, 8));
  }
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
