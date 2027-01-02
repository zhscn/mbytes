import std;
import mbytes;

namespace {
#define CHECK(e)                                                               \
  do {                                                                         \
    if (!(e)) {                                                                \
      std::cerr << __FILE__ << ':' << __LINE__ << ": " #e "\n";                \
      std::abort();                                                            \
    }                                                                          \
  } while (false)

// Before the using-directive below, only ADL can find the
// operations on the cursor returned by from_chunks.
void cursor_lookup() {
  std::array<std::string_view, 2> parts{"a", "bc"};
  auto input = mbytes::from_chunks(parts);
  CHECK(read_be<std::uint16_t>(input) == 0x6162);
  auto tail = take_prefix(input, 1);
  CHECK(tail && tail->remaining() == 1 && input.chunk().empty());
  std::istringstream data("chunk");
  auto stream = std::views::istream<std::string>(data);
  auto rest = for_each_chunk_while(mbytes::from_chunks(stream),
                                   [](auto part) { return part.size() == 5; });
  CHECK(rest.chunk().empty());

  auto out = mbytes::bytes_mut::allocate(5);
  CHECK(write_be<std::uint16_t>(out, 0x6162));
  mbytes::writer_ref writer(out);
  CHECK(write_le<std::uint16_t>(writer, 0x6463));
  CHECK(write_exact(writer, mbytes::as_byte_span(std::string_view{"e"})));
  CHECK(compare(make_cursor(out),
                mbytes::make_cursor(std::string_view{"abcde"})) == 0);
}

using namespace mbytes;
using namespace std::literals;
using std::byte;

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
static_assert(byte_sink<bytes_mut> && byte_sink<buffer_chain> &&
              !byte_sink<bytes>);

static_assert(byte_sink<writer_ref> && !std::copy_constructible<writer_ref>);
static_assert(!std::constructible_from<writer_ref, bytes_mut &&> &&
              !std::constructible_from<writer_ref, const bytes_mut &>);
static_assert(sizeof(decltype(from_chunks(std::span<const byte_span>{}))) ==
              2 * sizeof(std::span<const byte_span>::iterator) +
                  sizeof(byte_span));

template <class T>
concept can_write_be = requires(bytes_mut &out, T v) { write_be(out, v); };
static_assert(can_write_be<std::uint16_t> && !can_write_be<int> &&
              !can_write_be<bool>);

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
        auto peek = peek_exact(ref, dst);
        CHECK(bool(peek) == (n <= left.size()));
        CHECK(can_advance(ref, n) == bool(peek) && compare(c, mark) == 0);
        if (peek) {
          CHECK(std::ranges::equal(*peek, left.first(n)));
          CHECK(peek->data() ==
                (n <= mark.chunk().size() ? mark.chunk().data() : dst.data()));
        }
        if (!peek || n <= mark.chunk().size())
          CHECK(std::ranges::all_of(out, [](auto b) { return b == byte{}; }));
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

void scanning() {
  auto text = "aaab\r\n\nX"sv;
  for (std::size_t a = 0; a <= text.size(); ++a) {
    for (std::size_t b = a; b <= text.size(); ++b) {
      std::array parts{text.substr(0, a), text.substr(a, b - a), ""sv,
                       text.substr(b)};
      counting_input input(from_chunks(parts));
      static_assert(forward_byte_cursor<decltype(input)> &&
                    !sized_byte_cursor<decltype(input)>);
      CHECK(!take_until(input, ""sv) && !take_until(input, "XY"sv));
      CHECK(!input.consumed() && compare(input, make_cursor(text)) == 0);
      auto trial = input;
      auto is_a = [](byte c) { return c == byte{'a'}; };
      auto token = take_while(trial, is_a);
      CHECK(compare(token, make_cursor("aaa"sv)) == 0);
      CHECK(take_while(trial, is_a).remaining() == 0);
      CHECK(trial.consumed() == 3 && !input.consumed());
      auto prefix = take_until(input, as_byte_span("aab"sv));
      CHECK(prefix && compare(*prefix, make_cursor("a"sv)) == 0);
      CHECK(input.consumed() == 4);
      auto line = take_until(input, "\r\n"sv);
      CHECK(line && !line->remaining() && input.consumed() == 6);
      auto empty = take_until(input, '\n');
      CHECK(empty && !empty->remaining());
      CHECK(!take_until(input, byte{'Y'}) && input.consumed() == 7);
      auto final = take_until(input, byte{'X'});
      CHECK(final && !final->remaining());
      CHECK(input.chunk().empty() && !take_until(input, 'X'));
      CHECK(input.consumed() == text.size() && !input.advance(1));
      CHECK(!take_while(input, is_a).remaining());
    }
  }
  auto whole = make_cursor("abc\r\n"sv);
  auto partial = take_prefix(whole, 4);
  CHECK(partial && !take_until(*partial, "\r\n") && partial->remaining() == 4);
  CHECK(take_while(*partial, [](byte) { return true; }).remaining() == 4);
  CHECK(partial->chunk().empty());
}

void partial_io() {
  std::istringstream stream("aa a1 23 45 6");
  auto parts = std::views::istream<std::string>(stream);
  counting_input stream_in(from_chunks(parts));
  static_assert(byte_input<decltype(stream_in)> &&
                !byte_cursor<decltype(stream_in)>);
  CHECK(!stream_in.consume(3) && !stream_in.consumed());
  CHECK(skip_while(stream_in, [](byte b) { return b == byte{'a'}; }) == 3);
  CHECK(!skip_at_most(stream_in, 0) && !read_at_most(stream_in, {}));
  std::array<byte, 4> out{};
  CHECK(read_at_most(stream_in, out) == 4);
  CHECK(std::ranges::equal(out, as_byte_span("1234"sv)));
  CHECK(skip_at_most(stream_in, 5) == 2 && stream_in.consumed() == 9);
  CHECK(!read_at_most(stream_in, out) && stream_in.chunk().empty());

  counting_input in(make_cursor("abc"sv));
  static_assert(sized_byte_cursor<decltype(in)>);
  CHECK(!in.advance(4) && !in.consumed() && can_advance(in, 3));
  reader_ref reader(in);
  CHECK(skip_at_most(reader, 1) == 1 && in.remaining() == 2);
  CHECK(read_at_most(reader, out) == 2 && in.consumed() == 3);
  CHECK(std::ranges::equal(out, as_byte_span("bc34"sv)));
  auto fixed = bytes_mut::allocate(3);
  writer_ref writer(fixed);
  CHECK(write_at_most(writer, {}) == 0);
  CHECK(write_at_most(writer, out) == 3 && !write_at_most(writer, out));
  CHECK(std::ranges::equal(fixed.view(), as_byte_span("bc3"sv)));
}

void owned_data() {
  buffer_chain saved;
  int releases = 0;
  {
    auto first =
        bytes::adopt(as_byte_span("!ab"sv), [&]() noexcept { ++releases; });
    auto last = bytes::copy(as_byte_span("cd?"sv));
    buffer_chain source;
    writer_ref writer(source);
    CHECK(write_bytes(writer, first) && write_bytes(source, last));
    CHECK(source.segments()[0].data() == first.data());
    CHECK(source.segments()[1].data() == last.data());
    counting_input input(make_cursor(source));
    CHECK(input.advance(1));
    auto body = take_prefix(input, 4);
    CHECK(body);
    saved = retain(*body);
    CHECK(body->remaining() == 4 && input.consumed() == 5);
    CHECK(saved.segment_count() == 2 && saved.size() == 4);
    CHECK(saved.segments()[0].data() == first.data() + 1);
    CHECK(saved.segments()[1].data() == last.data());
    auto single = retain(make_cursor(last));
    CHECK(single.segments()[0].data() == last.data());
    auto fixed = bytes_mut::allocate(3);
    writer_ref sink(fixed);
    CHECK(write_bytes(sink, {}) && write_bytes(sink, first));
    CHECK(!write_bytes(sink, last) && fixed.size() == first.size());
    CHECK(fixed.view().data() != first.data() &&
          std::ranges::equal(fixed.view(), first.view()));
  }
  CHECK(releases == 0 &&
        compare(make_cursor(saved), make_cursor("abcd"sv)) == 0);
  saved = {};
  CHECK(releases == 1);

  std::string text = "xyz";
  std::array parts{std::string_view(text).substr(0, 1),
                   std::string_view(text).substr(1)};
  auto source = from_chunks(parts);
  auto copy = retain(source);
  auto contiguous = retain(make_cursor(text));
  CHECK(source.advance(3) && retain(source).empty());
  text[0] = '!';
  CHECK(compare(make_cursor(copy), make_cursor("xyz"sv)) == 0);
  CHECK(compare(make_cursor(contiguous), make_cursor("xyz"sv)) == 0);

  // An adapter can provide ownership independently of its cursor and sink
  // operations. Rejection must not trigger a second attempt through commit.
  struct source_adapter {
    bytes payload;
    byte_span chunk() const { return payload.view(); }
    bool advance(std::size_t n) {
      if (n > payload.size())
        return false;
      payload.remove_prefix(n);
      return true;
    }
    bytes retain_chunk(std::size_t n) const { return payload.slice(0, n); }
  } adapter{bytes::copy(as_byte_span("abcd"sv))};
  auto range = take_prefix(adapter, 2);
  CHECK(range);
  auto retained = retain(*range);
  CHECK(retained.size() == 2 &&
        retained.segments()[0].data() == range->chunk().data());
  struct rejecting_sink {
    mutable_byte_span writable_tail() { std::abort(); }
    bool commit(std::size_t) { std::abort(); }
    bool write_bytes(const bytes &) { return false; }
  } reject;
  writer_ref writer(reject);
  CHECK(!write_bytes(writer, adapter.payload));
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

  // Capturing lambdas delete copy assignment; from_chunks still yields a
  // copyable forward cursor when passed by value.
  auto make_trimmed = [](std::size_t skip) {
    return [skip](const fragment &f) -> byte_span {
      return f.payload.size() > skip ? as_byte_span(f.payload).subspan(skip)
                                     : byte_span{};
    };
  };
  std::array<fragment, 3> prefixed{{{"_ab"sv}, {"_"sv}, {"__cd"sv}}};
  auto skip1 = from_chunks(prefixed, make_trimmed(1));
  auto skip2 = from_chunks(prefixed, make_trimmed(2));
  static_assert(forward_byte_cursor<decltype(skip1)>);
  CHECK(compare(skip1, make_cursor("ab_cd"sv)) == 0);
  CHECK(compare(skip2, make_cursor("bcd"sv)) == 0);
  auto trial = skip1;
  CHECK(trial.advance(2));
  skip2 = trial;
  CHECK(compare(skip2, make_cursor("_cd"sv)) == 0);
  skip2 = std::move(skip1);
  CHECK(compare(skip2, make_cursor("ab_cd"sv)) == 0);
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
  CHECK(write_at_most(sink, as_byte_span("test"sv)) == 2);
  CHECK(sink.used == 2 && !write_bytes(sink, bytes::from_static("x"sv)));
  sink = {};
  reader_ref reader(c);
  writer_ref writer(sink);
  CHECK(copy_to(reader, writer) == 2 && sink.used == 2);
  CHECK(sink.buf[0] == byte{'d'} && sink.buf[1] == byte{'e'});
  CHECK(compare(c, make_cursor("f"sv)) == 0);
  CHECK(reader.advance(1) && reader.chunk().empty());
}
void stream_input() {
  // Each extraction overwrites the same string. A short write must leave
  // both its suffix and the next extraction intact.
  std::istringstream stream("_ abc _ def gh _");
  auto parts = std::views::istream<std::string>(stream);
  auto input = from_chunks(parts, [](const std::string &s) {
    return s == "_" ? byte_span{} : as_byte_span(s);
  });
  using stream_type = decltype(input);
  static_assert(byte_input<stream_type> && !byte_cursor<stream_type>);
  static_assert(!std::copy_constructible<stream_type> &&
                !std::constructible_from<reader_ref, stream_type &>);
  static_assert(!can_project<decltype(parts)>);
  CHECK(!input.consume(4) && input.consume(0));
  CHECK(std::ranges::equal(input.chunk(), as_byte_span("abc"sv)));
  auto first = bytes_mut::allocate(2);
  writer_ref target(first);
  CHECK(prepare(target, 3).empty() && target.writable_tail().size() == 2);
  CHECK(copy_to(input, target) == 2 && copy_to(input, target) == 0);
  CHECK(std::ranges::equal(first.view(), as_byte_span("ab"sv)));
  CHECK(std::ranges::equal(input.chunk(), as_byte_span("c"sv)));
  auto later = for_each_chunk_while(
      std::move(input), [](byte_span part) { return part.size() == 1; });
  CHECK(std::ranges::equal(later.chunk(), as_byte_span("def"sv)));
  auto last = bytes_mut::allocate(16);
  CHECK(copy_to(later, last) == 5 && later.chunk().empty());
  CHECK(std::ranges::equal(last.view(), as_byte_span("defgh"sv)));
  CHECK(later.consume(0) && !later.consume(1));
}

void reserve_field() {
  struct growing_sink {
    std::vector<byte> data;
    std::size_t used = 0;
    mutable_byte_span writable_tail() {
      return mutable_byte_span(data).subspan(used);
    }
    mutable_byte_span prepare(std::size_t n) {
      data.resize(used + n);
      return writable_tail();
    }
    bool commit(std::size_t n) {
      if (n > writable_tail().size())
        return false;
      used += n;
      return true;
    }
  } out;
  writer_ref writer(out);
  CHECK(writer.writable_tail().empty());
  auto field = prepare(writer, 2);
  CHECK(field.size() == 2 && !out.used);
  field[0] = byte{0};
  field[1] = byte{2};
  CHECK(!writer.commit(3) && writer.commit(2));
  auto input = make_cursor("ok"sv);
  CHECK(copy_to(input, writer) == 2 && out.used == 4);
  CHECK(std::ranges::equal(out.data, as_byte_span("\0\2ok"sv)));
  CHECK(write_be<std::uint16_t>(writer, 3));
  CHECK(write_exact(writer, as_byte_span("end"sv)));
  CHECK(out.used == 9 &&
        std::ranges::equal(out.data, as_byte_span("\0\2ok\0\3end"sv)));
}

void encoding() {
  bytes_mut empty;
  CHECK(write_exact(empty, {}) && !write_be<std::uint8_t>(empty, 1));

  auto buf = bytes_mut::allocate(16);
  CHECK(write_be<std::uint8_t>(buf, 0xfe));
  CHECK(write_be<std::uint16_t>(buf, 0x0102));
  CHECK(write_le(buf, std::uint32_t{0x07060504u}));
  CHECK(write_be<std::uint64_t>(buf, 0x80090a0b0c0d0e0fULL));
  CHECK(buf.size() == 15);
  CHECK(!write_le<std::uint16_t>(buf, 0x1122) && buf.size() == 15);
  CHECK(!write_exact(buf, as_byte_span("xy"sv)) && buf.size() == 15);
  CHECK(write_exact(buf, as_byte_span("z"sv)) && buf.size() == 16);
  CHECK(write_exact(buf, {}));

  // Verify wire byte order across 1-byte fragments.
  std::vector<byte_span> single_bytes;
  for (std::size_t i = 0; i < buf.size(); ++i)
    single_bytes.push_back(buf.view().subspan(i, 1));
  auto in = from_chunks(single_bytes);
  CHECK(read_be<std::uint8_t>(in) == 0xfe);
  CHECK(read_be<std::uint16_t>(in) == 0x0102);
  CHECK(read_le<std::uint32_t>(in) == 0x07060504u);
  CHECK(read_be<std::uint64_t>(in) == 0x80090a0b0c0d0e0fULL);
  std::array<byte, 1> tail{};
  CHECK(read_exact(in, tail) && tail[0] == byte{'z'} && in.chunk().empty());
}

template <class T> void integer_paths(T value, std::string_view big) {
  CHECK(big.size() == sizeof(T));
  std::string little(big.rbegin(), big.rend());
  auto out = bytes_mut::allocate(1 + 2 * sizeof(T));
  CHECK(write_be<std::uint8_t>(out, 0));
  CHECK(write_be(out, value) && write_le(out, value));
  auto data = out.view().subspan(1);
  CHECK(std::ranges::equal(data.first(sizeof(T)), as_byte_span(big)));
  CHECK(std::ranges::equal(data.last(sizeof(T)), as_byte_span(little)));
  for (std::size_t cut = 0; cut <= data.size(); ++cut) {
    std::array parts{byte_span(data.first(cut)), byte_span(data.subspan(cut))};
    auto in = from_chunks(parts);
    auto erased = in;
    reader_ref reader(erased);
    CHECK(read_be<T>(in) == value && read_le<T>(in) == value);
    CHECK(read_be<T>(reader) == value && read_le<T>(reader) == value);
    CHECK(in.chunk().empty() && reader.chunk().empty());
  }
}
} // namespace

int main() {
  cursor_lookup();
  splits();
  scanning();
  partial_io();
  owned_data();
  projection();
  sinks();
  stream_input();
  reserve_field();
  encoding();
  integer_paths<std::uint16_t>(0x80ff, "\x80\xff"sv);
  integer_paths<std::uint32_t>(0x80010203, "\x80\x01\x02\x03"sv);
  integer_paths<std::uint64_t>(0x8001020304050607ULL,
                               "\x80\x01\x02\x03\x04\x05\x06\x07"sv);
}
