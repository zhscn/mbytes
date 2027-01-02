# Adapting External Buffers and Transports

Start by deciding whether the bytes outlive the current call:

- **Synchronous parsing or encoding**: borrow the transport's existing memory
  through a cursor, `byte_input`, or `byte_sink` without allocating or copying.
- **Deferred work or asynchronous I/O**: retain the backing storage via
  `bytes::from_owner`, `bytes::adopt`, `buffer_chain`, or the transport's own
  handle—a cursor or `bytes_view` only records a read position and never extends
  payload lifetime.

## Choosing an Integration Path

| External Representation | Recommended Adapter | Guide Section |
| --- | --- | --- |
| Single contiguous byte or character range | `make_cursor(data)` | [README](../README.md#creating-a-cursor-or-input-stream) |
| Forward range of byte ranges or descriptors (`folly::IOBuf`, Asio buffer sequences) | `from_chunks(parts[, project])` | [Project Descriptor Sequences](#1-project-descriptor-sequences-with-from_chunks) |
| Single-pass chunk stream (`absl::Cord::Chunks()`, `std::views::istream`) | `from_chunks(parts[, project])` (yields move-only `byte_input`) | [Stream Single-Pass Ranges](#2-stream-single-pass-ranges) |
| Native view with its own fragment cursor (`FragmentedView`) | Custom `forward_byte_cursor` / `sized_byte_cursor` wrapper | [Wrap a Native Fragmented View](#3-wrap-a-native-fragmented-view) |
| Fixed output window or growable buffer queue (`folly::IOBufQueue`, `absl::CordBuffer`) | Custom `byte_sink` (with optional `prepare(minimum)`) | [Implement a Custom Sink](#4-implement-a-custom-sink-and-resume-short-writes) |
| Standard library stream buffers (`std::streambuf`, `std::stringbuf`, `std::istream` / `std::ostream`) | `make_cursor(buf.view())`, zero-copy `std::streambuf` bridge, or staging `byte_input` / `byte_sink` | [Bridge `std::streambuf` and `iostream`](#5-bridge-stdstreambuf-and-iostream) |
| Move-constructible owner or cache pin (`std::vector`, `rocksdb::PinnableSlice`, `hf3fs::DownwardBytes`) | `bytes::from_owner` / `bytes_mut::from_owner` | [Retain an External Owner](#6-retain-an-external-owner-with-from_owner) |
| Raw span with a custom release hook (driver RX ring or custom pool slot) | `bytes::adopt` / `bytes_mut::adopt` | [Adopt Callback-Managed Memory](#7-adopt-callback-managed-memory) |
| Custom arena (`std::pmr::memory_resource`) or preallocated DMA slab | `bytes_mut::allocate(..., resource, align)` or `bytes_mut::adopt` | [Supply Custom Backing Storage](#8-supply-custom-backing-storage-and-async-lifetimes) |
| Foreign code that keeps an mbytes buffer | `into_raw()` and `from_raw()` | [Transfer Ownership Across a C ABI](#9-transfer-ownership-across-a-c-abi) |

The examples use C++20 modules. The C ABI example pairs a C++ caller with a C implementation.
See [examples/interop/](../examples/interop/README.md) for runnable integrations
against real third-party libraries.

---

## Protocol Concepts and Semantic Contracts

`mbytes` algorithms constrain inputs and outputs with five C++20 concepts
defined in [`src/protocol.cppm`](../src/protocol.cppm). When writing a custom
adapter, ensure it satisfies both the syntactic signatures and the semantic
invariants below:

| Concept | Required Operations | Semantic Contract |
| --- | --- | --- |
| `byte_input` | `chunk() const -> byte_span`<br>`consume(n) -> bool` *(or satisfy `byte_cursor`)* | `chunk()` returns the unread prefix of the current fragment, or `{}` at end of input (empty internal fragments must be skipped). `consume(n)` succeeds for any `n <= chunk().size()`; if `n > chunk().size()`, it returns `false` and leaves the position unchanged. |
| `byte_cursor` | `chunk() const -> byte_span`<br>`advance(n) -> bool` | `chunk()` obeys the `byte_input` rules. `advance(n)` consumes `n` bytes across one or more fragments atomically (`advance(0)` always returns `true`, even at end of input). If fewer than `n` bytes remain, it returns `false` and leaves the cursor unchanged. |
| `forward_byte_cursor` | `byte_cursor` + `std::copyable` | Copies represent independent read positions over stable payload memory. Advancing one copy must never mutate shared offsets or invalidate spans read from another copy. |
| `sized_byte_cursor` | `byte_cursor` + `remaining() const -> std::size_t` | `remaining()` returns the exact total number of unread bytes across all remaining fragments. |
| `byte_sink` | `writable_tail() -> mutable_byte_span`<br>`commit(n) -> bool`<br>*(optional)* `prepare(min) -> mutable_byte_span` | `writable_tail()` returns currently available uninitialized space. `commit(n)` publishes the first `n` bytes of that space (`n <= writable_tail().size()`) and returns `true`, or leaves published bytes unchanged and returns `false`. Growable sinks may also define `prepare(min)` (invoked via `mbytes::prepare(sink, min)`). |

---

### Preserving ownership through adapters

An asynchronous consumer may keep a frame after the parser advances or the
receive queue releases its descriptors. `retain(input)` walks a copy of the
forward cursor and returns an owning chain. A cursor can implement
`bytes retain_chunk(std::size_t n) const` to return an immutable handle to
the first `n` bytes of the current chunk. Keep the position unchanged and
ensure that the handle keeps its bytes alive. A bounded view may request
only part of the underlying chunk. The generic fallback copies each visible
chunk. `from_chunks` projections expose spans, so they use this fallback.

An encoder can pass an existing handle to `mbytes::write_bytes(out, payload)`.
A sink that can attach an immutable slice can implement
`bool write_bytes(const mbytes::bytes& payload)`. Publish the entire payload
in order and keep its storage alive, or return `false` with the published
bytes unchanged. A sink that queues work must keep its own handle until the
work completes. The generic algorithm skips empty payloads, propagates
rejection, and uses `write_exact` when the member is absent. `writer_ref`
forwards this choice to the borrowed sink.

## 1. Project Descriptor Sequences with `from_chunks`

When a transport exposes an iterable range of packet or buffer descriptors, pass
a projection callable returning `mbytes::byte_span` to `from_chunks`. Parsing on
a copied cursor (`trial`) gives atomic whole-frame rollback across fragment
boundaries, while `reader_ref` lets helper functions stay non-templated:

```cpp
import std;
import mbytes;

struct packet {
    std::string_view payload;
};

std::optional<std::uint16_t> read_length(mbytes::reader_ref input) {
    return mbytes::read_be<std::uint16_t>(input);
}

template <mbytes::forward_byte_cursor C>
std::optional<mbytes::bytes_view<C>> next_frame(C& input) {
    auto trial = input;
    auto size = read_length(mbytes::reader_ref{trial});
    if (!size) return std::nullopt;

    auto body = mbytes::take_prefix(trial, *size);
    if (!body) return std::nullopt; // Incomplete body: `input` is untouched.

    input = trial;
    return body;
}

int main() {
    using namespace std::literals;
    std::array packets{
        packet{"\x00"sv},
        packet{""sv},
        packet{"\x03" "a"sv},
        packet{"bc\x00\x04" "x"sv}, // Frame 1 tail ("bc") + incomplete Frame 2
    };

    auto input = mbytes::from_chunks(packets, [](const packet& p) {
        return mbytes::as_byte_span(p.payload);
    });

    auto first = next_frame(input);
    if (!first || mbytes::compare(*first, mbytes::make_cursor("abc"sv)) != 0)
        return 1;

    // Second frame declares 4 bytes but only "x" is available; rollback preserves header.
    auto saved = input;
    return (!next_frame(input) && mbytes::compare(input, saved) == 0) ? 0 : 1;
}
```

### Rules for Projections and Borrowed Ranges

- **Keep backing ranges and payloads alive**: `from_chunks` accepts lvalue
  ranges and temporary `borrowed_range` views (such as `std::span` or
  `std::ranges::subrange`). The underlying descriptors and payload bytes must
  outlive all reads from the cursor and any `bytes_view` derived from it.
- **Return stable memory**: A descriptor value itself may be produced by value
  during iteration as long as the `byte_span` returned by `project` points into
  stable external payload storage—never into a local variable or iterator
  scratch buffer.
- **Keep projections side-effect-free**: Forward cursor copies and unsized
  `read_exact` probes may project the same descriptor more than once. For
  forward ranges, `project` only needs to be `std::copy_constructible` and
  callable as `const`—capturing lambdas work directly by value (use
  `std::ref(fn)` only when deliberately sharing external state).
- **Real-world example**: [folly_asio.cc](../examples/interop/folly_asio.cc)
  uses `from_chunks` both to project `folly::ByteRange` chunks from a
  `folly::IOBuf` chain and to wrap `asio::buffer_sequence_begin/end` in a
  `std::ranges::subrange`.

---

## 2. Stream Single-Pass Ranges

Some sources—such as `std::views::istream` or `absl::Cord::Chunks()`—only satisfy
`std::ranges::input_range` rather than `forward_range`. Incrementing a
single-pass iterator can overwrite or invalidate the previous chunk immediately.

When given a single-pass `borrowed_range`, `from_chunks` returns a move-only
`byte_input` adapter that keeps the iterator parked on the current element and
tracks an internal byte offset, advancing `++it` only after the chunk's final
byte is consumed:

```cpp
import std;
import mbytes;

int main() {
    std::istringstream stream("abcd next");
    auto words = std::views::istream<std::string>(stream); // Bind lvalue range first.
    auto input = mbytes::from_chunks(words);

    // Partial copy consumes 3 bytes ("abc") and leaves "d" in the current chunk.
    auto out = mbytes::bytes_mut::allocate(3);
    if (mbytes::copy_to(input, out) != 3) return 1;

    // Pass move-only `byte_input` by `std::move` and resume from the returned state.
    auto rest = mbytes::for_each_chunk_while(std::move(input), [](mbytes::byte_span part) {
        return part.size() == 1 && part[0] == std::byte{'d'};
    });

    return (rest.chunk().size() == 4 && rest.chunk()[0] == std::byte{'n'}) ? 0 : 1;
}
```

- **Bind the range to a local variable** before passing it to `from_chunks` if
  the view type is not itself a `borrowed_range` (for example,
  `std::ranges::istream_view` owns iterator state and must be passed as an
  lvalue).
- **Finish using each accepted span inside the callback** of
  `for_each_chunk_while`, because advancing to the next element may reuse the
  underlying buffer.
- **Capabilities**: Move-only `byte_input` streams work with `copy_to` and
  `for_each_chunk_while`. Operations requiring multi-fragment lookahead or
  independent positions (`read_exact`, `read_be`/`read_le`, `take_prefix`,
  `compare`, `reader_ref`) require a `forward_byte_cursor`—buffer the needed
  prefix into `bytes_mut` first if your wire protocol needs rollback on a
  single-pass source.
- **Real-world example**: [rocksdb_cord.cc](../examples/interop/rocksdb_cord.cc)
  streams `absl::Cord::Chunks()` back into a contiguous `bytes_mut` via
  `copy_to`.

---

## 3. Wrap a Native Fragmented View

If a framework already provides a value-type fragmented view with its own cursor
mechanics (rather than a standard C++ range), wrap it directly in a small struct
implementing `chunk()`, `advance(n)`, and optionally `remaining()`:

```cpp
template <FragmentedView V>
class scylla_cursor {
    V pos_;

public:
    explicit scylla_cursor(V v) : pos_(std::move(v)) {
        skip_empty_fragments(pos_); // 1. Skip leading empty fragments.
    }

    std::size_t remaining() const { return pos_.size_bytes(); } // 4. Exact unread bytes.

    mbytes::byte_span chunk() const {
        if (pos_.empty()) return {}; // 2. Empty span means EOF.
        return mbytes::as_byte_span(pos_.current_fragment());
    }

    bool advance(std::size_t n) {
        if (n > remaining()) return false; // 3. Atomic failure on short input.
        if (n) {
            pos_.remove_prefix(n);
            skip_empty_fragments(pos_); // Maintain non-empty chunk invariant.
        }
        return true; // `advance(0)` succeeds even at EOF.
    }
};
```

Checklist for custom cursor wrappers (as shown in
[scylla.cc](../examples/interop/scylla.cc)):

1. **Skip empty fragments eagerly** on construction and after advancing so
   `chunk().empty()` never triggers prematurely before real data ends.
2. **Preserve atomicity in `advance(n)`**: check `n <= remaining()` (or test a
   copy first if unsized) before mutating state, and return `true` for
   `advance(0)`.
3. **Verify copy independence**: C++ checks `std::copyable` syntactically, so
   test that copying your wrapper and advancing one instance leaves the other
   reading the original bytes.
4. **Qualify algorithm calls with `mbytes::`**: because a custom cursor type
   lives outside `namespace mbytes`, call `mbytes::take_prefix(cursor, n)` and
   `mbytes::read_be<T>(cursor)` explicitly rather than relying on ADL.

---

## 4. Implement a Custom Sink and Resume Short Writes

Any type offering `writable_tail() -> mutable_byte_span` and `commit(n) -> bool`
models `byte_sink`. When `copy_to` fills a sink completely (or `commit` returns
`false`), it stops without consuming the remaining input bytes, allowing you to
swap in the next output buffer and continue from the exact byte where the first
write stopped:

```cpp
import std;
import mbytes;

struct fixed_window {
    mbytes::mutable_byte_span space;

    mbytes::mutable_byte_span writable_tail() { return space; }
    bool commit(std::size_t n) {
        if (n > space.size()) return false;
        space = space.subspan(n);
        return true;
    }
};

static_assert(mbytes::byte_sink<fixed_window>);

std::size_t pump(mbytes::reader_ref src, mbytes::writer_ref dst) {
    return mbytes::copy_to(src, dst);
}

int main() {
    using namespace std::literals;
    std::array parts{"ab"sv, "cde"sv};
    auto input = mbytes::from_chunks(parts);

    std::array<std::byte, 5> out{};
    fixed_window first{std::span{out}.first(3)};
    fixed_window second{std::span{out}.subspan(3)};

    // First window accepts "abc", leaving "de" unread in `input`.
    if (pump(mbytes::reader_ref{input}, mbytes::writer_ref{first}) != 3)
        return 1;
    if (input.chunk().size() != 2) return 1;

    // Second window receives the remaining "de".
    return (mbytes::copy_to(input, second) == 2 &&
            input.chunk().empty() &&
            out.back() == std::byte{'e'}) ? 0 : 1;
}
```

### Supporting On-Demand Growth (`prepare`)

When an encoder needs `minimum` *contiguous* bytes in a growable container (such
as a length-prefixed header or an `async_read` target), add
`mutable_byte_span prepare(std::size_t minimum)` to your sink. Both manual
reservations via `mbytes::prepare(sink, minimum)` (or `writer_ref::prepare(minimum)`)
and atomic field writers (`write_exact`, `write_be<T>`, `write_le<T>`) automatically
use it:

- [folly_asio.cc](../examples/interop/folly_asio.cc) maps `prepare(min)` to
  `folly::IOBufQueue::preallocate(min, min)` and `commit(n)` to
  `postallocate(n)`. Do not mutate the queue between `prepare` and `commit`
  while an asynchronous read is in flight.
- [rocksdb_cord.cc](../examples/interop/rocksdb_cord.cc) wraps
  `absl::CordBuffer::available()` and `IncreaseLengthBy(n)` in a fixed-capacity
  `byte_sink` loop to build an `absl::Cord`.
- For scatter-gather POSIX sends, `fill_iov` in `mbytes.posix` handles short
  `writev` calls identically: advance the cursor by the positive byte count
  written—even if it lands mid-descriptor—and call `fill_iov` again for the
  remainder (see [tests/posix.cc](../tests/posix.cc)).

---

## 5. Bridge `std::streambuf` and `iostream`

How you connect `std::streambuf` depends on which side owns the memory:

- **In-memory stream buffers**: C++20 `std::stringbuf::view()` (and C++23
  `std::spanbuf::span()`) already expose a contiguous range—pass it directly to
  `mbytes::make_cursor(buf.view())` for zero-copy forward cursor access.
- **Passing `mbytes` buffers to `std::istream` / `std::ostream` APIs**: Subclass
  `std::streambuf` and point `setg` / `setp` directly at `chunk()` and
  `writable_tail()` (or `prepare`) for zero-copy streaming.
- **Reading or writing an arbitrary external `std::streambuf&`**: Because
  `gptr()` and `pptr()` are `protected` (and remain null on unbuffered streams),
  use a small inline staging buffer with `sgetc`/`in_avail`/`sgetn` and `sputn`.

### Expose an `mbytes` Input or Sink as a Zero-Copy `std::streambuf`

When an external parser or serializer expects `std::istream&` or `std::ostream&`
(for example, `std::getline` or `ParseFromIstream`), a thin `std::streambuf`
subclass maps each fragment or writable window in place without intermediate
copies:

```cpp
import std;
import mbytes;

template <mbytes::byte_input C>
class input_streambuf final : public std::streambuf {
    C input_;
    std::size_t mapped_ = 0;

protected:
    int_type underflow() override {
        if (gptr() < egptr())
            return traits_type::to_int_type(*gptr());
        if (mapped_) {
            if constexpr (mbytes::byte_cursor<C>)
                (void)input_.advance(mapped_);
            else
                (void)input_.consume(mapped_);
            mapped_ = 0;
        }
        auto part = input_.chunk();
        if (part.empty())
            return traits_type::eof();
        mapped_ = part.size();
        // Read-only get area: leave pbackfail() at its default so putback never
        // mutates the underlying bytes.
        auto* base = const_cast<char*>(reinterpret_cast<const char*>(part.data()));
        setg(base, base, base + mapped_);
        return traits_type::to_int_type(*gptr());
    }

public:
    explicit input_streambuf(C input) : input_(std::move(input)) {}
};

template <mbytes::byte_sink S>
class output_streambuf final : public std::streambuf {
    S& sink_;

    bool flush_pending() {
        auto n = static_cast<std::size_t>(pptr() - pbase());
        if (!n) return true;
        if (!sink_.commit(n)) return false;
        setp(nullptr, nullptr);
        return true;
    }

protected:
    int_type overflow(int_type ch) override {
        if (!flush_pending())
            return traits_type::eof();
        if (traits_type::eq_int_type(ch, traits_type::eof()))
            return traits_type::not_eof(ch);
        auto space = mbytes::prepare(sink_, 1);
        if (space.empty())
            return traits_type::eof();
        auto window = std::min<std::size_t>(space.size(),
                                            std::numeric_limits<int>::max());
        auto* base = reinterpret_cast<char*>(space.data());
        setp(base, base + window);
        *pptr() = traits_type::to_char_type(ch);
        pbump(1);
        return ch;
    }

    int sync() override { return flush_pending() ? 0 : -1; }

public:
    explicit output_streambuf(S& sink) : sink_(sink) {}
    ~output_streambuf() override { (void)flush_pending(); }
};

int main() {
    using namespace std::literals;
    std::array parts{"hello\n"sv, "wor"sv, "ld"sv};
    input_streambuf in_buf(mbytes::from_chunks(parts));
    std::istream in(&in_buf);

    std::string first, second;
    if (!std::getline(in, first) || !std::getline(in, second))
        return 1;

    auto out_storage = mbytes::bytes_mut::allocate(32);
    {
        output_streambuf out_buf(out_storage);
        std::ostream out(&out_buf);
        out << first << ':' << second;
        out.flush();
    }
    return mbytes::compare(mbytes::make_cursor(out_storage),
                           mbytes::make_cursor("hello:world"sv)) == 0 ? 0 : 1;
}
```

### Adapt an External `std::streambuf&` as `byte_input` or `byte_sink`

An arbitrary `std::streambuf&` (such as `std::filebuf` or a custom stream)
refills its buffer destructively on `underflow()` and may not support seeking,
so its read side models move-only `byte_input` rather than `forward_byte_cursor`.
Using a small inline staging array keeps the adapter entirely on the public
`sgetc` / `in_avail` / `sgetn` and `sputn` interface—preserving custom
`xsgetn`/`xsputn` overrides and working seamlessly on unbuffered streams without
blocking past available chunks:

```cpp
import std;
import mbytes;

class streambuf_input {
    std::streambuf* sb_;
    std::array<char, 256> buf_{};
    std::size_t offset_ = 0;
    std::size_t filled_ = 0;

    void fill() {
        offset_ = 0;
        filled_ = 0;
        if (!sb_) return;
        if (sb_->sgetc() == std::char_traits<char>::eof()) {
            sb_ = nullptr;
            return;
        }
        const auto avail = sb_->in_avail();
        const auto want = avail > 1
            ? std::min<std::size_t>(static_cast<std::size_t>(avail), buf_.size())
            : std::size_t{1};
        const auto got = sb_->sgetn(buf_.data(), static_cast<std::streamsize>(want));
        if (got <= 0) {
            sb_ = nullptr;
            return;
        }
        filled_ = static_cast<std::size_t>(got);
    }

public:
    explicit streambuf_input(std::streambuf& sb) : sb_(&sb) { fill(); }
    streambuf_input(streambuf_input&& other) noexcept
        : sb_(std::exchange(other.sb_, nullptr)),
          buf_(other.buf_),
          offset_(std::exchange(other.offset_, 0)),
          filled_(std::exchange(other.filled_, 0)) {}
    streambuf_input(const streambuf_input&) = delete;

    mbytes::byte_span chunk() const noexcept {
        return std::as_bytes(std::span{buf_}.subspan(offset_, filled_ - offset_));
    }

    bool consume(std::size_t n) {
        const auto rem = filled_ - offset_;
        if (n > rem) return false;
        offset_ += n;
        if (n && offset_ == filled_) fill();
        return true;
    }
};

class streambuf_sink {
    std::streambuf* sb_;
    std::array<std::byte, 256> buf_{};

public:
    explicit streambuf_sink(std::streambuf& sb) noexcept : sb_(&sb) {}

    mbytes::mutable_byte_span writable_tail() noexcept { return buf_; }

    bool commit(std::size_t n) {
        if (n > buf_.size()) return false;
        if (!n) return true;
        auto put = sb_->sputn(reinterpret_cast<const char*>(buf_.data()),
                              static_cast<std::streamsize>(n));
        return put == static_cast<std::streamsize>(n);
    }
};

static_assert(mbytes::byte_input<streambuf_input>);
static_assert(mbytes::byte_sink<streambuf_sink>);

int main() {
    using namespace std::literals;
    std::stringbuf wire;
    streambuf_sink sink(wire);
    if (!mbytes::write_be<std::uint16_t>(sink, 5))
        return 1;
    auto body = mbytes::make_cursor("frame"sv);
    if (mbytes::copy_to(body, sink) != 5)
        return 1;

    streambuf_input input(wire);
    auto received = mbytes::bytes_mut::allocate(16);
    if (mbytes::copy_to(input, received) != 7 || !input.chunk().empty())
        return 1;

    auto reader = mbytes::make_cursor(received);
    return (reader.read_be<std::uint16_t>() == 5 &&
            mbytes::compare(reader, mbytes::make_cursor("frame"sv)) == 0) ? 0 : 1;
}
```

Use `copy_to` when streaming arbitrary lengths into `streambuf_sink`; atomic
field writers (`write_be`, `write_le`, `write_exact`) fit any single field up to
the staging array capacity.

---

## 6. Retain an External Owner with `from_owner`

When data lives inside an external RAII object (a `std::vector`, a database
cache pin, or an arena-allocated message), move the owner into
`bytes::from_owner` or `bytes_mut::from_owner` alongside a projection that
selects the active byte span:

```cpp
import std;
import mbytes;

struct page {
    std::array<std::byte, 256> storage{};
};

int main() {
    auto lease = std::make_unique<page>();

    // Reserve the first 16 bytes for private metadata; expose the rest as writable capacity.
    auto slot = mbytes::bytes_mut::from_owner(std::move(lease), [](auto& owner) {
        return std::span{owner->storage}.subspan(16);
    });

    slot.writable_tail()[0] = std::byte{7};
    if (!slot.commit(1)) return 1;

    mbytes::bytes payload = std::move(slot).freeze();
    return (payload.size() == 1 && payload.view()[0] == std::byte{7}) ? 0 : 1;
}
```

Key details:

- **Post-move projection**: `from_owner` moves the owner into its heap control
  block *before* calling `project(stored_owner)` once. This makes it safe even
  when the owner holds inline storage (such as `std::array`) whose address
  changes on move.
- **Empty projections release immediately**: If `project` returns an empty span,
  `from_owner` drops the control block (and destroys the moved owner) right away
  and returns an empty buffer handle.
- **Foreign `std::shared_ptr` handles**: Import a `shared_ptr` **once** over its
  full relevant extent and share subsets via `bytes::slice`. Calling
  `from_owner` multiple times on copies of the same `shared_ptr` creates
  separate `mbytes` control blocks, preventing `try_extend` from recognizing
  adjacent slices as sharing one allocation.
- **Real-world examples**:
  - [rocksdb_cord.cc](../examples/interop/rocksdb_cord.cc) moves a
    `std::unique_ptr<rocksdb::PinnableSlice>` into `bytes::from_owner`, keeping
    the block cache entry pinned across arbitrary slices until the last handle
    drops.
  - [hf3fs.cc](../examples/interop/hf3fs.cc) moves a backward-grown
    `hf3fs::DownwardBytes` object into `bytes::from_owner`, projecting its
    populated suffix while retaining the full jemalloc arena allocation for
    destruction.

---

## 7. Adopt Callback-Managed Memory

When a C API, custom ring buffer, or hardware pool hands out raw memory paired
with an explicit release step, wrap it with `bytes::adopt` (immutable) or
`bytes_mut::adopt` (writable, starting with `size() == 0`):

```cpp
import std;
import mbytes;

struct rx_slot {
    std::array<std::byte, 64> data{};
    bool free = false;
};

int main() {
    auto slot = std::make_shared<rx_slot>();
    auto buf = mbytes::bytes_mut::adopt(slot->data, [slot]() noexcept {
        slot->free = true;
    });

    buf.writable_tail()[0] = std::byte{42};
    if (!buf.commit(1)) return 1;

    auto msg = std::move(buf).freeze();
    auto sub = msg.slice(0, 1);
    msg = {};
    if (slot->free) return 1; // `sub` still holds a reference.

    sub = {};
    return slot->free ? 0 : 1; // Final slice dropped; callback ran once.
}
```

Callback guarantees:

- The callback must be **nothrow-movable** and **nothrow-invocable** with zero
  arguments (`noexcept`).
- It executes **exactly once**: on the thread that destroys the final non-empty
  handle, immediately if the adopted span is empty, or immediately during
  cleanup if allocating the control block throws `std::bad_alloc`.
- Because the last `bytes` slice may be destroyed on any worker thread, make
  sure the callback itself is thread-safe (or posts the return back to the
  owning reactor/thread).

---

## 8. Supply Custom Backing Storage and Async Lifetimes

### Select storage for new blocks and external regions

Use `buffer_chain(resource)` when the encoder needs to grow a message.
Each new data block combines its payload and control block in one request
to the resource. Budget for alignment and metadata when sizing an arena.
An attached segment keeps its own allocator. The resource also backs a
copy made by `chain.coalesce()`, unless the caller selects another resource
with `chain.coalesce(other)`. Keep each resource alive through the last
release and synchronize concurrent access when sharing it across threads.

For a fixed receive region, wrap the transport's lease with
`bytes_mut::from_owner` or supply the return callback to `bytes_mut::adopt`.
The control block lives outside the region, so the entire capacity is usable.
Use `split_off` for disjoint writers that share one lease. The lease lasts
until all sibling regions and frozen slices are gone. If the transport
recycles individual slots independently, give each slot its own lease.

### Asynchronous Sends and Registered Memory

- **Move owners into completion handlers**: Scatter-gather descriptors
  (`asio::const_buffer`, `iovec`) and `mbytes` views (`cursor`, `bytes_view`)
  do not keep memory alive. Move the owning `bytes`, `buffer_chain`, or native
  handle into the async completion callback, as `send_frame` does in
  [folly_asio.cc](../examples/interop/folly_asio.cc).
- **Batch large chains cleanly**: If a message has more segments than your
  fixed descriptor array (for example, 16 `asio::const_buffer` entries), use
  `for_each_chunk_while` to fill one batch and resume the next send from the
  returned cursor after completion.
- **Wait for hardware completion, not waiter cancellation**: With `io_uring`,
  RDMA, or kernel zero-copy sockets, cancelling a coroutine or user-space waiter
  does not immediately stop DMA. Retain both the memory registration and the
  `bytes` / `bytes_mut` handle until the transport confirms local (and, for
  RDMA, remote) access has ended.

---

## 9. Transfer Ownership Across a C ABI

For a synchronous read, keep the C++ handle alive and lend the callee
`data()` and `size()`. If the callee needs to keep the buffer, transfer its
reference through [`<mbytes/ffi.h>`](../include/mbytes/ffi.h). The CMake
`mbytes::mbytes` and Buck2 `//:mbytes` targets provide both the header and
the C functions.

| C++ handle | C token | What the receiver can do |
| --- | --- | --- |
| `bytes` | `mbytes_raw` | Read the current range, narrow it, or clone it for another reader. |
| `bytes_mut` | `mbytes_mut_raw` | Read or modify the initialized prefix, fill the remaining capacity, or freeze the writer. |

### Pass a writable buffer to C and take a slice back

The C++ caller writes a one-byte tag. The C encoder consumes the writer,
appends a byte and freezes the packet. A second C function borrows the
packet and returns an independently owned slice. C++ can release the
packet immediately and keep reading the slice.

Compile the following as `main.cc` and link it with `encode.c` below.

```cpp
#include <mbytes/ffi.h>
import std;
import mbytes;

extern "C" mbytes_raw encode(mbytes_mut_raw writer) noexcept;
extern "C" mbytes_raw payload(const mbytes_raw *packet) noexcept;

int main() {
    std::array<std::byte, 64> storage{};
    bool released = false;
    auto writer = mbytes::bytes_mut::adopt(storage, [&]() noexcept {
        released = true;
    });
    if (!mbytes::write_be<std::uint8_t>(writer, 1)) return 1;

    auto packet = encode(std::move(writer).into_raw());
    auto body = mbytes::bytes::from_raw(payload(&packet));
    mbytes_raw_drop(&packet);
    if (body.size() != 1 || body.view()[0] != std::byte{42}) return 1;
    if (released) return 1;
    body = {};
    return released ? 0 : 1;
}
```

In `encode.c`, the encoder must consume the writer even when the buffer is full.
The reader clones before adjusting its range so the caller retains the
original packet.

```c
#include <mbytes/ffi.h>

mbytes_raw encode(mbytes_mut_raw writer) {
    if (writer.size == writer.capacity) {
        mbytes_mut_raw_drop(&writer);
        return (mbytes_raw){0};
    }
    writer.data[writer.size] = 42;
    ++writer.size;
    return mbytes_mut_raw_freeze(&writer);
}

mbytes_raw payload(const mbytes_raw *packet) {
    if (packet->size <= 1) return (mbytes_raw){0};
    mbytes_raw body = mbytes_raw_clone(packet);
    ++body.data;
    --body.size;
    return body;
}
```

### Token lifetime

- Start with a token from `into_raw()`, a C API result or a zero-initialized
  empty token. Use `adopt` or `from_owner` to import unrelated memory.
  Keep `owner` opaque. A null owner is valid for static data and empty tokens.
- Each non-null owner represents one reference. Bitwise copies share that
  single obligation. After passing a token by value to a consuming function,
  discard the source. C++ `from_raw` and the C drop and freeze functions clear
  their input. Drop each remaining token exactly once, including on errors.
- For a second immutable handle, call `mbytes_raw_clone(&token)`. Each handle
  may narrow its own `data` and `size` to a subrange. A token narrowed to zero
  still needs to be consumed. Restoring it releases its reference immediately.
- Keep a mutable token exclusive. Preserve its pointer and capacity, including
  when a sibling owns another region of the same allocation. Only publish
  initialized bytes. `bytes_mut::from_raw` preserves spare capacity even when
  `size == 0`. Freezing an empty writer releases its reference.
- A final drop can run the original disposer on the calling thread. Transfer
  tokens between threads only when the backing storage, release callback and
  allocator support this. Keep any borrowed memory resource alive through the
  last release.

### Implement a language binding

Use the field order and C types in the header. For example, a Rust binding
can keep the `#[repr(C)]` tokens private and expose owning wrappers. Map
`Clone` on the immutable wrapper to `mbytes_raw_clone` and each wrapper's
`Drop` to the corresponding C drop function. Make the writer move-only.
When handing a token back by value, replace it in the wrapper with an empty
token so the destructor cannot release the transferred reference.

Return an empty slice directly when the length is zero, since an empty
token can carry a null pointer. For a writer, expose the spare capacity as
uninitialized storage and advance `size` only after the write completes.
Require a thread-safe backing owner before enabling cross-thread use.
The [ownership design](design.md#preserving-ownership-across-a-c-abi)
explains why repeated transfers reuse the same control block.
