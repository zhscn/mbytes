#include <algorithm>
#include <array>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

import mbytes;

namespace {
using namespace mbytes;
using namespace std::literals;
using std::byte;

#define CHECK(e)                                                               \
  do {                                                                         \
    if (!(e)) {                                                                \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #e);             \
      std::abort();                                                            \
    }                                                                          \
  } while (false)

template <class T>
concept can_borrow = requires(T &&t) { make_cursor(std::forward<T>(t)); };
template <class T>
concept can_project = requires(T &&t) { from_chunks(std::forward<T>(t)); };
static_assert(can_borrow<std::string &> && can_borrow<std::string_view>);
static_assert(!can_borrow<std::string> && !can_borrow<bytes> &&
              !can_borrow<bytes_mut> && !can_borrow<buffer_chain>);
static_assert(!can_borrow<std::vector<int> &>);
static_assert(!can_project<std::vector<byte_span>> &&
              can_project<std::span<const byte_span>>);
static_assert(forward_byte_cursor<cursor> && sized_byte_cursor<cursor>);
static_assert(byte_cursor<reader_ref> && !forward_byte_cursor<reader_ref>);
static_assert(!std::constructible_from<reader_ref, cursor &&>);
static_assert(!std::constructible_from<cursor, std::vector<byte> &&>);
static_assert(byte_sink<bytes_mut> && !byte_sink<bytes>);

void splits() {
  auto data = as_byte_span("abcdefghij"sv);
  // Each bit places a break between adjacent bytes. Empty descriptors can
  // appear at the start, end and between any two fragments.
  for (unsigned mask = 0; mask < (1u << (data.size() - 1)); ++mask) {
    std::vector<byte_span> parts{{}};
    std::size_t first = 0;
    for (std::size_t end = 1; end <= data.size(); ++end) {
      if (end == data.size() || (mask & (1u << (end - 1)))) {
        parts.push_back(data.subspan(first, end - first));
        parts.push_back({});
        first = end;
      }
    }
    auto start = from_chunks(parts);
    static_assert(forward_byte_cursor<decltype(start)> &&
                  !sized_byte_cursor<decltype(start)>);
    auto view = chunks(start);
    static_assert(std::ranges::view<decltype(view)> &&
                  std::ranges::input_range<decltype(view)>);
    CHECK(std::ranges::distance(view) == std::ptrdiff_t(parts.size() / 2));
    CHECK(compare(start, make_cursor(data)) == 0);
    for (std::size_t offset = 0; offset <= data.size(); ++offset) {
      auto mark = start;
      CHECK(mark.advance(offset));
      auto left = data.subspan(offset);
      for (std::size_t n = 0; n <= left.size() + 1; ++n) {
        auto c = mark;
        std::array<byte, 11> out{};
        auto dst = std::span{out}.first(n);
        reader_ref ref(c);
        auto ok = read_exact(ref, dst);
        auto tail = mark;
        auto prefix = take_prefix(tail, n);
        CHECK(bool(prefix) == ok);
        if (n > left.size()) {
          CHECK(!ok && compare(c, mark) == 0 && compare(tail, mark) == 0);
          CHECK(std::ranges::all_of(out, [](auto b) { return b == byte{}; }));
          continue;
        }
        CHECK(ok && std::ranges::equal(dst, left.first(n)));
        CHECK(compare(tail, c) == 0 &&
              compare(c, make_cursor(left.subspan(n))) == 0);
        std::size_t used = 0;
        for (auto part : prefix->chunks()) {
          CHECK(!part.empty() && part.data() == left.data() + used);
          used += part.size();
        }
        CHECK(used == n && !prefix->advance(n + 1) && prefix->remaining() == n);
        CHECK(prefix->advance(n) && prefix->chunk().empty());
      }
    }
  }
}

std::uint16_t read_header(reader_ref c) {
  CHECK(!read_le<std::uint64_t>(c));
  auto n = read_be<std::uint16_t>(c);
  CHECK(n);
  return *n;
}

void projection() {
  struct fragment {
    std::string_view payload;
  };
  std::array<fragment, 5> parts{
      {{"\0"sv}, {""sv}, {"\3a"sv}, {"bcD"sv}, {"E"sv}}};
  unsigned visits = 0;
  auto project = [count = &visits](fragment f) {
    ++*count;
    return as_byte_span(f.payload);
  };
  auto c = from_chunks(parts, std::ref(project));
  CHECK(visits == 1);
  auto n = read_header(reader_ref(c));
  CHECK(n == 3);
  auto payload = take_prefix(c, n);
  CHECK(payload && compare(*payload, make_cursor("abc"sv)) == 0);
  auto rest = for_each_chunk_while(
      *payload, [](byte_span part) { return part.front() == byte{'a'}; });
  CHECK(rest.remaining() == 2 && payload->remaining() == 3);
  CHECK(compare(rest, make_cursor("bc"sv)) == 0);
  auto lengths = payload->chunks() | std::views::transform([](byte_span part) {
                   return part.size();
                 });
  CHECK(std::ranges::equal(lengths, std::array<std::size_t, 2>{1, 2}));
  CHECK(read_le<std::uint16_t>(c) == 0x4544 && c.chunk().empty());
  CHECK(!c.advance(std::numeric_limits<std::size_t>::max()));
  std::array<byte_span, 3> empty{};
  auto end = from_chunks(empty);
  CHECK(end.chunk().empty() && end.advance(0) && !end.advance(1));
  CHECK(std::ranges::distance(chunks(end)) == 0);
  CHECK(compare(make_cursor("a"sv), make_cursor("aa"sv)) < 0);
  CHECK(compare(make_cursor("\xff"sv), make_cursor("\x7f"sv)) > 0);
}

void sinks() {
  std::array parts{"ab"sv, ""sv, "cdef"sv};
  auto c = from_chunks(parts);
  auto out = bytes_mut::allocate(3);
  CHECK(copy_to(c, out) == 3 && copy_to(c, out) == 0);
  CHECK(compare(make_cursor(out), make_cursor("abc"sv)) == 0);
  CHECK(compare(c, make_cursor("def"sv)) == 0);

  struct small_sink {
    std::array<byte, 4> buf{};
    std::size_t used = 0;
    mutable_byte_span writable_tail() {
      return mutable_byte_span{buf}.subspan(used, 1);
    }
    bool commit(std::size_t n) {
      if (used == 2)
        return false;
      used += n;
      return true;
    }
  } sink;
  reader_ref reader(c);
  CHECK(copy_to(reader, sink) == 2 && sink.used == 2);
  CHECK(sink.buf[0] == byte{'d'} && sink.buf[1] == byte{'e'});
  CHECK(compare(c, make_cursor("f"sv)) == 0);
  CHECK(reader.advance(1) && reader.chunk().empty());
}
} // namespace

int main() {
  splits();
  projection();
  sinks();
}
