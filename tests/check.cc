#include <mbytes/ffi.h>

import std;
import mbytes;

namespace {
using namespace mbytes;
using std::byte;

#define CHECK(e)                                                               \
  do {                                                                         \
    if (!(e)) {                                                                \
      std::cerr << __FILE__ << ':' << __LINE__ << ": " #e "\n";                \
      std::abort();                                                            \
    }                                                                          \
  } while (false)

static_assert(!std::is_copy_constructible_v<bytes_mut>);
static_assert(std::is_nothrow_move_constructible_v<bytes_mut>);
static_assert(std::is_nothrow_copy_constructible_v<bytes>);
static_assert(std::is_same_v<bytes::raw_type, mbytes_raw>);
static_assert(std::is_same_v<bytes_mut::raw_type, mbytes_mut_raw>);
static_assert(std::is_trivially_copyable_v<mbytes_raw>);
static_assert(std::is_trivially_copyable_v<mbytes_mut_raw>);
static_assert(sizeof(bytes) == sizeof(mbytes_raw));
static_assert(sizeof(bytes_mut) == sizeof(mbytes_mut_raw));
static_assert(!std::is_constructible_v<cursor, bytes &&>);
static_assert(!std::is_constructible_v<cursor, buffer_chain &&>);

template <class T>
concept temporary_view = requires { T{}.view(); };
static_assert(!temporary_view<bytes> && !temporary_view<bytes_mut>);

template <class T>
concept owner = requires(T value) { bytes::from_owner(std::move(value)); };
static_assert(!owner<std::span<const byte>>);
static_assert(!owner<std::string_view>);

template <class T, class F>
concept can_retain = requires(T value, F project) {
  bytes::from_owner(std::move(value), project);
};
using page = std::array<byte, 8>;
static_assert(!can_retain<byte *, byte_span (*)(byte *)>);
static_assert(!can_retain<byte_span, byte_span (*)(byte_span)>);
static_assert(!can_retain<page, std::vector<byte> (*)(page &)>);

std::span<const byte> raw(std::string_view s) {
  return std::as_bytes(std::span{s});
}

void static_data() {
  using namespace std::literals;
  static constexpr std::array data{byte{1}, byte{2}, byte{3}, byte{4}};
  auto all = bytes::from_static(data);
  CHECK(all.data() == data.data() && all.size() == 4);
  auto prefix = all.split_to(2);
  CHECK(prefix.data() == data.data() && all.data() == data.data() + 2);
  CHECK(!prefix.try_extend(all));
  auto copy = prefix;
  prefix = {};
  CHECK(copy.view().back() == byte{2});
  auto word = bytes::from_static("literal"sv);
  CHECK(std::ranges::equal(word.view(), raw("literal")));
  CHECK(bytes::from_static(""sv).empty());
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

void raw_sharing() {
  using namespace std::literals;
  auto literal = bytes::from_static("abc"sv).into_raw();
  CHECK(!literal.owner && literal.size == 3);
  auto text = bytes::from_raw(mbytes_raw_clone(&literal));
  mbytes_raw_drop(&literal);
  CHECK(!literal.data && !literal.size && !literal.owner);
  CHECK(std::ranges::equal(text.view(), raw("abc")));

  int releases = 0;
  auto data = bytes::adopt(raw("abcd"), [&]() noexcept { ++releases; });
  auto head = data.split_to(1);
  auto token = std::move(data).into_raw();
  CHECK(!data.data() && data.empty() && token.size == 3 && token.owner);
  auto tail = mbytes_raw_clone(&token);
  ++tail.data;
  --tail.size;
  token.size = 1;
  auto middle = bytes::from_raw(std::move(token));
  CHECK(!token.data && !token.size && !token.owner);
  CHECK(head.try_extend(middle));
  CHECK(head.try_extend(bytes::from_raw(std::move(tail))));
  CHECK(std::ranges::equal(head.view(), raw("abcd")));
  middle = {};
  auto empty = std::move(head).into_raw();
  empty.size = 0;
  CHECK(!mbytes_raw_clone(&empty).owner && !releases);
  CHECK(bytes::from_raw(std::move(empty)).empty() && releases == 1);
  mbytes_raw_drop(&empty);
  CHECK(releases == 1);
}

void raw_writer() {
  page storage{};
  int releases = 0;
  auto acquire = [&] {
    return bytes_mut::adopt(storage, [&]() noexcept { ++releases; });
  };
  auto slot = acquire();
  auto base = slot.writable_tail().data();
  auto writer = std::move(slot).into_raw();
  CHECK(!slot.capacity() && !writer.size && writer.capacity == 8);
  writer.data[writer.size++] = 'a';
  auto restored = bytes_mut::from_raw(std::move(writer));
  CHECK(!writer.owner && !writer.data && !writer.size && !writer.capacity);
  CHECK(restored.view().data() == base && restored.size() == 1);
  CHECK(restored.append(raw("bcd")));
  auto other = restored.split_off(3);
  auto left = std::move(restored).into_raw();
  auto right = std::move(other).into_raw();
  CHECK(left.size == 3 && left.capacity == 3);
  CHECK(right.size == 1 && right.capacity == 5);
  right.data[right.size++] = 'e';
  auto frozen = mbytes_mut_raw_freeze(&right);
  CHECK(!right.owner && !right.data && !right.capacity && !right.size);
  auto all = bytes::from_raw(mbytes_mut_raw_freeze(&left));
  CHECK(all.try_extend(bytes::from_raw(mbytes_raw_clone(&frozen))));
  CHECK(all.data() == base && std::ranges::equal(all.view(), raw("abcde")));
  all = {};
  CHECK(!releases);
  std::thread worker([token = std::exchange(frozen, {})]() mutable {
    mbytes_raw_drop(&token);
    CHECK(!token.owner && !token.size && !token.data);
  });
  worker.join();
  CHECK(releases == 1);

  auto fresh = bytes_mut::from_raw(acquire().into_raw());
  CHECK(fresh.empty() && fresh.capacity() == 8 && releases == 1);
  auto unused = std::move(fresh).into_raw();
  CHECK(!mbytes_mut_raw_freeze(&unused).owner && releases == 2);
  auto abandoned = acquire().into_raw();
  mbytes_mut_raw_drop(&abandoned);
  CHECK(!abandoned.owner && !abandoned.capacity && releases == 3);
}

void projections() {
  auto fixed = bytes::from_owner(std::array{'a', 'b'});
  CHECK(std::ranges::equal(fixed.view(), raw("ab")));
  struct lease {
    std::unique_ptr<int> handle;
    std::array<byte, 8> payload{};
  };
  auto owned = bytes::from_owner(lease{std::make_unique<int>(3)}, [](lease &x) {
    x.payload[2] = byte(*x.handle);
    return std::span{x.payload}.subspan<2, 3>();
  });
  CHECK(owned.size() == 3 && owned.view().front() == byte{3});
  auto slot =
      bytes_mut::from_owner(lease{std::make_unique<int>(1)}, [](lease &x) {
        return mutable_byte_span{x.payload}.subspan(*x.handle, 4);
      });
  CHECK(slot.empty() && slot.capacity() == 4);
  auto *base = slot.writable_tail().data();
  CHECK(slot.append(raw("abcd")));
  auto head = std::move(slot.split_to(2)).freeze();
  auto tail = std::move(slot).freeze();
  CHECK(head.try_extend(tail) && head.data() == base);
  CHECK(std::ranges::equal(head.view(), raw("abcd")));
  CHECK(std::ranges::equal(tail.view(), raw("cd")));
  std::weak_ptr<int> weak;
  auto token = std::make_shared<int>(1);
  weak = token;
  auto empty =
      bytes::from_owner(std::move(token), [](auto &) { return byte_span{}; });
  CHECK(empty.empty() && weak.expired());
}

void leased_slab() {
  std::weak_ptr<page> lifetime;
  bytes payload;
  {
    auto owner = std::make_shared<page>();
    lifetime = owner;
    auto slab = bytes_mut::from_owner(std::move(owner), [](auto &p) {
      return std::span{*p}.template last<4>();
    });
    CHECK(slab.append(raw("abcd")));
    payload = std::move(slab).freeze().slice(1, 2);
  }
  CHECK(!lifetime.expired() && std::ranges::equal(payload.view(), raw("bc")));
  payload = {};
  CHECK(lifetime.expired());
}

void adjacent() {
  auto all = bytes::copy(raw("abcde"));
  auto part = all.slice(1, 2);
  CHECK(!part.try_extend({}) && !part.try_extend(part));
  CHECK(!part.try_extend(all.slice(4, 1)) && !part.try_extend(all.slice(0, 1)));
  CHECK(part.size() == 2 && part.try_extend(all.slice(3, 2)));
  all = {};
  CHECK(std::ranges::equal(part.view(), raw("bcde")));

  std::array<byte, 8> storage{};
  auto left = bytes::adopt(std::span{storage}.first(4), []() noexcept {});
  auto right = bytes::adopt(std::span{storage}.last(4), []() noexcept {});
  CHECK(!left.try_extend(right) && left.size() == 4);
  buffer_chain chain;
  chain.append(left);
  chain.append(right);
  auto joined = chain.coalesce();
  CHECK(joined.size() == 8 && joined.data() != storage.data());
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
      if (split)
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

void chain_insertion() {
  auto data = bytes::copy(raw("0123456789abcdef"));
  auto pieces = [&](std::size_t offset, std::size_t n) {
    buffer_chain result;
    for (std::size_t i = 0; i < n; ++i)
      result.append(data.slice(offset + i, 1));
    return result;
  };
  for (std::size_t n = 0; n <= 7; ++n) {
    for (std::size_t m = 0; m <= 7; ++m) {
      for (bool front : {false, true}) {
        for (bool move : {false, true}) {
          auto dst = pieces(front ? m : 0, n);
          auto src = pieces(front ? 0 : n, m);
          if (front) {
            if (move)
              dst.prepend(std::move(src));
            else
              dst.prepend(std::as_const(src));
          } else {
            if (move)
              dst.append(std::move(src));
            else
              dst.append(src);
          }
          CHECK(src.size() == (move ? 0 : m));
          CHECK(src.segment_count() == src.size());
          CHECK(dst.segment_count() == n + m && dst.size() == n + m);
          for (std::size_t i = 0; i < n + m; ++i)
            CHECK(dst.segments()[i].data() == data.data() + i);
          auto joined = dst.coalesce();
          CHECK(!joined.size() || joined.data() == data.data());
          CHECK(write_exact(src, raw("!")) && src.size() == (move ? 1 : m + 1));
        }
      }
    }
  }

  auto repeated = pieces(0, 3);
  repeated.append(repeated);
  repeated.prepend(repeated);
  repeated.prepend({});
  repeated.append(std::move(repeated));
  repeated.prepend(std::move(repeated));
  CHECK(compare(make_cursor(repeated), make_cursor(raw("012012012012"))) == 0);
}

void chain_writes() {
  buffer_chain out;
  CHECK(out.writable_tail().empty() && out.prepare(0).empty());
  CHECK(out.commit(0) && !out.commit(1));
  auto start = out.prepare(3);
  CHECK(start.size() == 512 && out.empty() && out.segments().empty());
  CHECK(out.split_to(0).empty() && out.writable_tail().data() == start.data());
  start[0] = byte{'a'};
  CHECK(!out.commit(start.size() + 1) && out.empty());
  CHECK(out.commit(1) && out.size() == 1);
  auto saved = out.segments().front();
  writer_ref writer(out);
  CHECK(write_be<std::uint16_t>(writer, 0x6263));
  CHECK(saved.size() == 1 && saved.data() == start.data());
  CHECK(out.segment_count() == 1 && out.size() == 3);
  auto external = bytes::copy(raw("def"));
  out.append(external);
  CHECK(write_le<std::uint16_t>(writer, 0x6867));
  CHECK(out.segments()[1].data() == external.data());
  CHECK(out.segments()[2].data() == start.data() + 3);
  out.prepend(bytes::copy(raw("0")));
  CHECK(write_exact(out, raw("ij")));
  CHECK(out.segment_count() == 4);
  CHECK(compare(make_cursor(out), make_cursor(raw("0abcdefghij"))) == 0);

  auto prefix = out.split_to(8);
  CHECK(write_exact(prefix, raw("!")));
  CHECK(write_exact(out, raw("k")));
  CHECK(out.segment_count() == 1 &&
        out.segments()[0].data() == start.data() + 4);
  CHECK(compare(make_cursor(prefix), make_cursor(raw("0abcdefg!"))) == 0);
  CHECK(compare(make_cursor(out), make_cursor(raw("hijk"))) == 0);
  auto all = out.split_to(out.size());
  CHECK(out.empty() && out.writable_tail().empty());
  CHECK(write_exact(out, raw("new")));
  out = std::move(all);
  CHECK(all.empty() && all.writable_tail().empty());
  CHECK(write_exact(out, raw("l")) && out.segment_count() == 1);
  CHECK(compare(make_cursor(out), make_cursor(raw("hijkl"))) == 0);
}

void chain_growth() {
  buffer_chain out;
  for (std::size_t i = 0; i < 10; ++i) {
    auto dst = out.prepare(1);
    CHECK(dst.size() == std::min<std::size_t>(512u << i, 128 * 1024));
    std::ranges::fill(dst, byte(i));
    CHECK(out.commit(dst.size()) && out.writable_tail().empty());
    CHECK(out.segment_count() == i + 1);
  }
  auto large = out.prepare(200000);
  CHECK(large.size() >= 200000 && out.segment_count() == 10);
  large.front() = byte{42};
  CHECK(out.commit(1));
  auto prefix = out.split_to(out.size() - 1);
  CHECK(prefix.segment_count() == 10 && out.size() == 1);
  for (std::size_t i = 0; i < 10; ++i) {
    auto part = prefix.segments()[i].view();
    CHECK(part.front() == byte(i) && part.back() == byte(i));
  }
  CHECK(write_be<std::uint8_t>(out, 7) && out.segment_count() == 1);
  CHECK(out.segments()[0].data() == large.data());

  std::string text(300000, 'x');
  auto input = make_cursor(text);
  buffer_chain copied;
  CHECK(copy_to(input, copied) == text.size() && input.chunk().empty());
  CHECK(copied.segment_count() > 4);
  CHECK(compare(make_cursor(copied), make_cursor(text)) == 0);
}

void scatter_writes() {
  std::array<mutable_byte_span, 5> windows{};
  auto payload = raw("abcdefghijklmnop");
  for (std::size_t n = 0; n <= payload.size(); ++n) {
    buffer_chain input(buffer_growth{4, 4});
    CHECK(write_exact(input, raw("hi")));
    auto saved = input.segments().front();
    auto *tail = input.writable_tail().data();
    CHECK(!input.prepare_many({}) && !input.prepare_many(windows, 0));
    CHECK(input.prepare_many(windows, payload.size()) == 5);
    CHECK(windows[0].data() == tail && windows[0].size() == 2);
    CHECK(windows[1].size() == 4 && windows[4].size() == 2);
    CHECK(input.size() == 2 && input.segment_count() == 1);
    CHECK(input.prepare(1).empty() && input.writable_tail().empty());
    CHECK(!write_bytes(input, saved) && !write_be<std::uint8_t>(input, 7));
    CHECK(!input.prepare_many(windows, 1));
    CHECK(!input.commit(payload.size() + 1) && input.size() == 2);
    std::size_t written = 0;
    for (auto window : windows) {
      auto used = std::min(window.size(), n - written);
      std::ranges::copy(payload.subspan(written, used), window.begin());
      written += used;
    }
    CHECK(input.commit(n) && input.size() == 2 + n);
    CHECK(input.segment_count() == (2 + n + 3) / 4);
    CHECK(saved.size() == 2 && std::ranges::equal(saved.view(), raw("hi")));
    auto *unused = windows[(n + 2) / 4].data() + (n < 2 ? n : (n - 2) % 4);
    CHECK(input.writable_tail().data() == unused);
    CHECK(input.prepare_many(windows, 1) == 1);
    CHECK(windows[0].data() == unused && windows[0].size() == 1);
    CHECK(!input.commit(2) && input.commit(0));
    CHECK(write_exact(input, raw("!")));
    cursor check(input);
    CHECK(check.read_be<std::uint16_t>() == 0x6869);
    auto body = take_prefix(check, n);
    CHECK(body && compare(*body, make_cursor(payload.first(n))) == 0);
    CHECK(compare(check, make_cursor(raw("!"))) == 0);
  }

  buffer_chain chain(buffer_growth{2, 7});
  CHECK(chain.prepare_many(windows) == 5);
  CHECK(windows[0].size() == 2 && windows[1].size() == 4 &&
        windows[2].size() == 7 && windows[4].size() == 7);
  auto *second = windows[1].data();
  buffer_chain moved(std::move(chain));
  CHECK(chain.empty() && chain.prepare(1).size() == 2);
  CHECK(moved.commit(0));
  CHECK(write_exact(moved, raw("ab")) &&
        moved.writable_tail().data() == second);
  moved.append(bytes::copy(raw("/")));
  CHECK(moved.prepare_many(windows, 5) == 2 && windows[0].data() == second);
  std::ranges::fill(windows[0], byte{'c'});
  windows[1][0] = byte{'d'};
  chain = std::move(moved);
  CHECK(chain.commit(5));
  CHECK(compare(make_cursor(chain), make_cursor(raw("ab/ccccd"))) == 0);
  CHECK(chain.segments()[2].data() == second);
}

void queue_churn() {
  auto block = bytes::copy(raw("0123456789abcdef"));
  for (std::size_t width : {2, 4, 5, 31, 512}) {
    buffer_chain queue;
    for (std::size_t i = 0; i < width; ++i)
      queue.append(block.slice(i % 16, 1));
    for (std::size_t i = 0; i < 4 * width; ++i) {
      auto first = queue.split_to(1);
      CHECK(first.segments()[0].data() == block.data() + i % 16);
      if (i % 3 == 0) {
        queue.prepend(std::move(first));
        first = queue.split_to(1);
        CHECK(first.segments()[0].data() == block.data() + i % 16);
      }
      queue.append(block.slice((i + width) % 16, 1));
      CHECK(queue.size() == width && queue.segment_count() == width);
      CHECK(queue.segments()[0].data() == block.data() + (i + 1) % 16);
    }
    auto prefix = queue.split_to(width / 2);
    buffer_chain moved;
    moved.append(std::move(queue));
    moved.prepend(prefix);
    for (std::size_t i = 0; i < width; ++i)
      CHECK(moved.segments()[i].data() == block.data() + (4 * width + i) % 16);
  }
}

void growth_policy() {
  std::pmr::monotonic_buffer_resource resource;
  buffer_chain out(resource, {.initial = 3, .limit = 7});
  for (std::size_t expected : {3, 6, 7, 7, 19, 7}) {
    auto space = out.prepare(expected == 19 ? expected : 1);
    CHECK(space.size() == expected);
    std::ranges::fill(space, byte{1});
    CHECK(out.commit(space.size()));
  }
  auto first = out.split_to(3);
  CHECK(first.prepare(1).size() == 3);
  auto all = out.split_to(out.size());
  CHECK(all.prepare(1).size() == 7 && out.prepare(1).size() == 3);
  buffer_chain fixed(buffer_growth{5, 5});
  fixed.append(std::move(all));
  CHECK(fixed.prepare(1).size() == 5 && all.prepare(1).size() == 3);
}

void packing() {
  buffer_chain chain;
  auto large = bytes::copy(raw("payload"));
  chain.append(large);
  chain.append(bytes::copy(raw("a")));
  chain.append(bytes::copy(raw("bc")));
  chain.append(large);
  chain.append(bytes::copy(raw("de")));
  CHECK(write_exact(chain, raw("f")));
  auto *spare = chain.writable_tail().data();
  auto snapshot = chain.segments()[1];
  chain.pack(2);
  CHECK(chain.segment_count() == 6);
  chain.pack(3);
  CHECK(chain.segment_count() == 4 && chain.size() == 20);
  CHECK(chain.segments()[0].data() == large.data());
  CHECK(chain.segments()[2].data() == large.data());
  CHECK(std::ranges::equal(snapshot.view(), raw("a")));
  CHECK(chain.prepare(1).data() == spare && write_exact(chain, raw("!")));
  CHECK(chain.segment_count() == 5);
  CHECK(compare(make_cursor(chain),
                make_cursor(raw("payloadabcpayloaddef!"))) == 0);
  chain.pack(4);
  CHECK(chain.segment_count() == 4);
  buffer_chain same;
  same.append(large.slice(0, 3));
  same.append(large.slice(3, 4));
  same.pack(7);
  CHECK(same.segment_count() == 1 && same.segments()[0].data() == large.data());
}

struct tracking_resource : std::pmr::memory_resource {
  void *live = nullptr;
  std::size_t capacity = 0, alignment = 0;
  unsigned allocations = 0;
  void *do_allocate(std::size_t n, std::size_t a) override {
    CHECK(!live);
    ++allocations;
    capacity = n;
    alignment = a;
    return live = std::pmr::new_delete_resource()->allocate(n, a);
  }
  void do_deallocate(void *p, std::size_t n, std::size_t a) override {
    CHECK(live == p && capacity == n && alignment == a);
    std::pmr::new_delete_resource()->deallocate(p, n, a);
    live = nullptr;
  }
  bool do_is_equal(const std::pmr::memory_resource &r) const noexcept override {
    return this == &r;
  }
};

void chain_insertion_storage() {
  tracking_resource dst_resource, src_resource;
  buffer_chain dst(dst_resource), src(src_resource);
  CHECK(write_exact(dst, raw("head")));
  CHECK(write_exact(src, raw("body")));
  auto body = src.segments()[0].data();
  auto next = dst.writable_tail().data();
  dst.append(std::move(src));
  CHECK(src.empty() && src.writable_tail().empty());
  CHECK(write_exact(dst, raw("tail")));
  CHECK(dst.segments()[1].data() == body && dst.segments()[2].data() == next);
  auto cut = dst.split_to(8);
  cut = {};
  CHECK(!src_resource.live && dst_resource.live);

  CHECK(write_exact(src, raw("new")));
  CHECK(src.segments()[0].data() == src_resource.live);
  dst.prepend(src);
  CHECK(write_exact(src, raw("er")));
  CHECK(write_exact(dst, raw("!")));
  CHECK(compare(make_cursor(src), make_cursor(raw("newer"))) == 0);
  CHECK(compare(make_cursor(dst), make_cursor(raw("newtail!"))) == 0);
  CHECK(dst.segment_count() == 2 &&
        dst.segments()[0].data() == src_resource.live);
}

void resources() {
  tracking_resource resource;
  CHECK(bytes::copy({}, resource).empty() && !resource.allocations);
  auto all = bytes::copy(raw("xyz"), resource);
  buffer_chain chain;
  chain.append(all.slice(0, 1));
  chain.append(all.slice(1, 2));
  auto same = chain.coalesce(resource);
  CHECK(same.data() == all.data() && resource.allocations == 1);
  all = {};
  chain = {};
  CHECK(resource.live == same.data());
  same = {};
  CHECK(!resource.live);
  chain.append(bytes::copy(raw("xy")));
  chain.append(bytes::copy(raw("z")));
  auto joined = chain.coalesce(resource);
  CHECK(joined.data() == resource.live && resource.allocations == 2);
  CHECK(std::ranges::equal(joined.view(), raw("xyz")));
  joined = {};
  CHECK(!resource.live);

  bytes held;
  {
    buffer_chain out(resource);
    CHECK(write_exact(out, raw("keep")));
    CHECK(out.segments().front().data() == resource.live);
    held = out.segments().front().slice(1, 3);
  }
  CHECK(resource.live && std::ranges::equal(held.view(), raw("eep")));
  held = {};
  CHECK(!resource.live && resource.allocations == 3);
  {
    buffer_chain out(resource);
    auto full = out.prepare(200000);
    std::ranges::fill(full, byte{1});
    CHECK(out.commit(full.size()));
    out.append(bytes::copy(raw("suffix")));
    auto prefix = out.split_to(full.size());
    CHECK(resource.live && out.size() == 6);
    prefix = {};
    CHECK(!resource.live);
    CHECK(out.prepare(1).size() == 128 * 1024);
  }
  {
    buffer_chain out(resource);
    out.append(bytes::copy(raw("a")));
    out.append(bytes::copy(raw("b")));
    auto joined = out.coalesce();
    CHECK(joined.data() == resource.live);
    joined = {};
    auto prefix = out.split_to(1);
    CHECK(write_exact(prefix, raw("c")));
    CHECK(prefix.segments().back().data() == resource.live);
    tracking_resource other;
    auto result = prefix.coalesce(other);
    CHECK(result.data() == other.live &&
          std::ranges::equal(result.view(), raw("ac")));
  }
  CHECK(!resource.live);
  for (std::size_t alignment : {1u, 8u, 64u, 4096u}) {
    auto odd = bytes_mut::allocate(37, resource, alignment);
    auto *p = odd.writable_tail().data();
    CHECK(p == resource.live && odd.capacity() == 37);
    CHECK(reinterpret_cast<std::uintptr_t>(p) % alignment == 0);
    std::ranges::fill(odd.writable_tail(), byte{0xfa});
    CHECK(odd.commit(37));
    auto tail = odd.split_off(31);
    odd = {};
    CHECK(resource.live && tail.view().back() == byte{0xfa});
    tail = {};
    CHECK(!resource.live);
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
  auto first = bytes_mut::allocate(128);
  auto second = first.split_off(64);
  std::thread completion([part = std::move(second)]() mutable {
    CHECK(part.append(raw("second")));
    auto done = std::move(part).freeze();
    CHECK(std::ranges::equal(done.view(), raw("second")));
  });
  CHECK(first.append(raw("first")));
  auto held = std::move(first).freeze();
  completion.join();
  CHECK(std::ranges::equal(held.view(), raw("first")));
}

void in_flight() {
  std::array<byte, 64> storage{};
  int releases = 0;
  auto receive = bytes_mut::adopt(storage, [&]() noexcept { ++releases; });
  CHECK(receive.append(raw("payload")));
  buffer_chain chain;
  CHECK(write_exact(chain, raw("header")));
  chain.append(std::move(receive).freeze());
  auto snapshot = chain.segments().front();
  auto pending = chain.segments().back();
  CHECK(write_exact(chain, raw("trailer")));
  CHECK(std::ranges::equal(snapshot.view(), raw("header")));
  chain = {};
  CHECK(!releases);
  std::thread completion([part = std::move(pending)] {
    CHECK(std::ranges::equal(part.view(), raw("payload")));
  });
  completion.join();
  CHECK(releases == 1);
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
void failed_projection() {
  auto token = std::make_shared<page>();
  std::weak_ptr<page> weak = token;
  invalid([&] {
    (void)bytes::from_owner(std::move(token), [](auto &) -> byte_span {
      throw std::out_of_range("missing region");
    });
  });
  CHECK(weak.expired());
}

void bounds() {
  invalid([] { (void)buffer_chain(buffer_growth{0, 1}); });
  invalid([] { (void)buffer_chain(buffer_growth{2, 1}); });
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
  invalid([&] { (void)bytes_mut::allocate(huge); });
  invalid([&] {
    (void)bytes_mut::allocate(huge, *std::pmr::null_memory_resource());
  });
  invalid([&] { (void)chain.prepare(huge); });
  CHECK(chain.size() == 4 && chain.segment_count() == 1);
  std::array<mutable_byte_span, 2> windows{};
  CHECK(chain.prepare_many(windows) == 2);
  invalid([&] { chain.append(b); });
  invalid([&] { chain.prepend(b); });
  invalid([&] { (void)chain.split_to(1); });
  invalid([&] { chain.pack(10); });
  invalid([&] { chain.reserve_segments(10); });
  buffer_chain dst;
  invalid([&] { dst.append(std::move(chain)); });
  CHECK(dst.empty() && chain.commit(0) && chain.size() == 4);
}
#endif
} // namespace
int main() {
  static_data();
  sharing();
  raw_sharing();
  raw_writer();
  projections();
  leased_slab();
  adjacent();
  resources();
  split_writes();
  chains();
  chain_insertion();
  chain_insertion_storage();
  chain_writes();
  chain_growth();
  scatter_writes();
  growth_policy();
  queue_churn();
  packing();
  parsing();
  concurrent_receives();
  in_flight();
#ifdef __cpp_exceptions
  bounds();
  failed_projection();
#endif
}
