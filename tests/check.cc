#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

import mbytes;

namespace {
using namespace mbytes;
using std::byte;

#define CHECK(e)                                                               \
  do {                                                                         \
    if (!(e)) {                                                                \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #e);             \
      std::abort();                                                            \
    }                                                                          \
  } while (false)

static_assert(!std::is_copy_constructible_v<bytes_mut>);
static_assert(std::is_nothrow_move_constructible_v<bytes_mut>);
static_assert(std::is_nothrow_copy_constructible_v<bytes>);
static_assert(!std::is_constructible_v<cursor, bytes &&>);
static_assert(!std::is_constructible_v<cursor, buffer_chain &&>);

template <class T>
concept temporary_view = requires { T{}.view(); };
static_assert(!temporary_view<bytes> && !temporary_view<bytes_mut>);

template <class T>
concept owner = requires(T value) { bytes::from_owner(std::move(value)); };
static_assert(!owner<std::span<const byte>>);
static_assert(!owner<std::string_view>);

std::span<const byte> raw(std::string_view s) {
  return std::as_bytes(std::span{s});
}

void sharing() {
  std::vector<byte> data(1024, byte{42});
  auto *address = data.data();
  auto all = bytes::from_owner(std::move(data));
  CHECK(all.data() == address);
  auto tiny = all.slice(128, 1);
  CHECK(tiny.data() == address + 128);
  auto left = all.split_to(128);
  CHECK(left.size() == 128 && all.data() == tiny.data());
  CHECK(all.slice(all.size(), 0).empty());
  auto copy = bytes::copy(tiny.view());
  CHECK(copy.data() != tiny.data() && copy.view()[0] == byte{42});
  all.remove_prefix(all.size());
  CHECK(all.empty() && !all.data());
  auto moved = std::move(left);
  CHECK(left.empty() && moved.size() == 128);
  auto whole = moved.split_to(moved.size());
  CHECK(moved.empty() && whole.data() == address);

  int releases = 0;
  std::array<byte, 64> external{};
  auto b = bytes::adopt(
      external, [&releases, token = std::make_unique<int>(1)]() noexcept {
        releases += *token;
      });
  auto empty = b.slice(0, 0);
  auto s = b.slice(2, 1);
  b = {};
  CHECK(!releases && s.data() == external.data() + 2);
  s = {};
  CHECK(releases == 1 && empty.empty());
  auto zero = bytes::adopt({}, [&]() noexcept { ++releases; });
  CHECK(zero.empty() && releases == 2);
}

void split_writes() {
  auto buf = bytes_mut::allocate(16);
  CHECK(!buf.commit(17));
  CHECK(buf.empty() && buf.writable_tail().size() == 16);
  auto *base = buf.writable_tail().data();
  auto back = buf.split_off(8);
  CHECK(buf.capacity() == 8 && back.capacity() == 8);
  CHECK(back.empty() && back.writable_tail().data() == base + 8);
  CHECK(!buf.append(raw("123456789")));
  CHECK(buf.append(raw("123456")));
  auto mid = buf.split_off(4);
  CHECK(buf.size() == 4 && mid.size() == 2 && mid.capacity() == 4);
  auto h = buf.split_to(2);
  CHECK(h.capacity() == 2 && h.writable_tail().empty());
  CHECK(buf.view().data() == base + 2 && buf.capacity() == 2);
  h.view()[0] = byte{42};
  auto frozen = std::move(h).freeze();
  CHECK(h.empty() && h.capacity() == 0 && frozen.data() == base);
  buf.view()[0] = byte{7};
  CHECK(frozen.view()[0] == byte{42});
  back.writable_tail().front() = byte{8};
  CHECK(back.commit(1) && !back.commit(8));
  CHECK(back.size() == 1 && back.view()[0] == byte{8});
  auto full = back.split_to(1);
  CHECK(full.capacity() == 1 && back.capacity() == 7 && back.empty());
  CHECK(back.split_to(0).empty());
  auto transferred = back.split_off(0);
  CHECK(back.capacity() == 0 && transferred.capacity() == 7);
  CHECK(transferred.split_off(7).capacity() == 0);
  CHECK(std::move(transferred).freeze().empty());
  CHECK(transferred.capacity() == 0);
}

void chains() {
  auto input = bytes::copy(raw("0123456789abcdef"));
  for (std::size_t width = 1; width <= input.size(); ++width) {
    for (std::size_t split = 0; split <= input.size(); ++split) {
      buffer_chain parts;
      for (std::size_t i = width; i < input.size(); i += width)
        parts.append(input.slice(i, std::min(width, input.size() - i)));
      parts.prepend(input.slice(0, width));
      parts.append({});
      CHECK(parts.segment_count() == (input.size() + width - 1) / width);
      auto a = parts.split_to(split);
      CHECK(a.size() == split && parts.size() == input.size() - split);
      if (split)
        CHECK(a.segments().front().data() == input.data());
      if (!parts.empty())
        CHECK(parts.segments().front().data() == input.data() + split);
      auto prefix = a.coalesce();
      CHECK(std::ranges::equal(prefix.view(), input.view().first(split)));
      if (a.segment_count() == 1)
        CHECK(prefix.data() == input.data());
      buffer_chain moved;
      moved = std::move(parts);
      CHECK(parts.empty() && parts.segments().empty());
      parts.append(input);
      CHECK(parts.size() == input.size());
      auto suffix = moved.coalesce();
      CHECK(std::ranges::equal(suffix.view(), input.view().subspan(split)));
    }
  }
}

void parsing() {
  std::array<unsigned char, 8> data{0x80, 2, 3, 4, 5, 6, 7, 0xff};
  auto owner = bytes::copy(std::as_bytes(std::span{data}));
  buffer_chain chain;
  for (std::size_t i = 0; i < data.size(); ++i)
    chain.append(owner.slice(i, 1));
  cursor reader(chain);
  CHECK(reader.read_be<std::uint64_t>() == 0x80020304050607ffULL);
  CHECK(!reader.remaining() && reader.chunk().empty() && reader.advance(0));
  CHECK(!reader.read_be<std::uint8_t>());
  reader = cursor(chain);
  CHECK(reader.read_le<std::uint32_t>() == 0x04030280u);
  CHECK(!reader.read_be<std::uint64_t>() && !reader.advance(5));
  std::array<byte, 5> dest{};
  CHECK(!reader.read_exact(dest) && reader.remaining() == 4 &&
        dest[0] == byte{});
  CHECK(reader.read_exact(std::span{dest}.first(3)));
  CHECK(dest[0] == byte{5} && dest[2] == byte{7});
  CHECK(reader.read_le<std::uint8_t>() == 255);
  CHECK(cursor(owner).read_le<std::uint64_t>() == 0xff07060504030280ULL);
}

void concurrent_receives() {
  buffer_pool pool(1, 128);
  auto first = pool.try_acquire();
  auto second = first->split_off(64);
  std::thread completion([part = std::move(second)]() mutable {
    CHECK(part.append(raw("second")));
    auto done = std::move(part).freeze();
    CHECK(std::ranges::equal(done.view(), raw("second")));
  });
  CHECK(first->append(raw("first")));
  auto held = std::move(*first).freeze();
  completion.join();
  CHECK(!pool.try_acquire() && std::ranges::equal(held.view(), raw("first")));
  held = {};
  CHECK(pool.available() == 1);
}

void in_flight() {
  buffer_pool pool(2, 4096);
  auto receive = pool.try_acquire();
  auto reserved = pool.try_acquire();
  CHECK(receive && reserved && !pool.try_acquire());
  auto address = receive->writable_tail().data();
  CHECK(receive->append(raw("headerpayload")));
  auto prefix = std::move(receive->split_to(6)).freeze();
  auto payload = std::move(*receive).freeze();
  CHECK(payload.data() == address + 6);

  struct send {
    bytes input;
    bool waiting = true;
  };
  std::optional<send> first{send{payload}}, second{send{payload}};
  payload = {};
  first->waiting = false;
  second.reset();
  CHECK(!pool.try_acquire());
  prefix = {};
  CHECK(!pool.try_acquire() && !first->waiting);
  CHECK(std::ranges::equal(first->input.view(), raw("payload")));
  std::thread completion(
      [pending = std::move(first)]() mutable { pending.reset(); });
  completion.join();
  auto reused = pool.try_acquire();
  CHECK(reused && reused->empty() && reused->writable_tail().data() == address);
  reserved.reset();
  CHECK(pool.available() == 1);
  auto survivor = []() {
    buffer_pool local(1, 8);
    auto slot = local.try_acquire();
    CHECK(slot->append(raw("survive")));
    return std::move(*slot).freeze();
  }();
  CHECK(std::ranges::equal(survivor.view(), raw("survive")));
}

#ifdef __cpp_exceptions
template <class F> void invalid(F f) {
  try {
    f();
  } catch (const std::out_of_range &) {
    return;
  }
  CHECK(false);
}
void bounds() {
  const auto huge = std::numeric_limits<std::size_t>::max();
  auto b = bytes::copy(raw("abcd"));
  invalid([&] { (void)b.slice(2, huge); });
  invalid([&] { (void)b.slice(huge, 0); });
  invalid([&] { b.remove_prefix(5); });
  auto writable = bytes_mut::allocate(8);
  invalid([&] { (void)writable.split_to(1); });
  invalid([&] { (void)writable.split_off(9); });
  buffer_chain chain;
  chain.append(b);
  invalid([&] { (void)chain.split_to(5); });
  CHECK(chain.size() == 4 && b.size() == 4 && writable.capacity() == 8);
  invalid([&] { buffer_pool pool(huge, 2); });
  invalid([] { buffer_pool pool(0, 16); });
}
#endif
} // namespace
int main() {
  sharing();
  split_writes();
  chains();
  parsing();
  concurrent_receives();
  in_flight();
#ifdef __cpp_exceptions
  bounds();
#endif
}
