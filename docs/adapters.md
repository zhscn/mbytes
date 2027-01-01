# Adapting External Buffers and Transports

Start by deciding whether the bytes outlive the current call:

- **Synchronous parsing or encoding**: borrow the transport's existing memory
  through a cursor, `byte_input`, or `byte_sink` without allocating or copying.
- **Deferred work or asynchronous I/O**: retain the backing storage via
  `bytes::from_owner`, `bytes::adopt`, `buffer_pool`, or the transport's own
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
| Move-constructible owner or cache pin (`std::vector`, `rocksdb::PinnableSlice`, `hf3fs::DownwardBytes`) | `bytes::from_owner` / `bytes_mut::from_owner` | [Retain an External Owner](#5-retain-an-external-owner-with-from_owner) |
| Raw span with a custom release hook (driver RX ring or custom pool slot) | `bytes::adopt` / `bytes_mut::adopt` | [Adopt Callback-Managed Memory](#6-adopt-callback-managed-memory) |
| Custom arena (`std::pmr::memory_resource`) or preallocated DMA slab | `bytes_mut::allocate(..., resource, align)` or `buffer_pool(std::move(slab), slot_size)` | [Supply Custom Backing Storage](#7-supply-custom-backing-storage-and-async-lifetimes) |

All code snippets below are complete C++20 programs (`import std; import mbytes;`).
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

## 5. Retain an External Owner with `from_owner`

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

## 6. Adopt Callback-Managed Memory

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

## 7. Supply Custom Backing Storage and Async Lifetimes

### PMR Allocators vs. Exact-Size Slabs

`mbytes` supports two ways to supply custom backing memory for buffers and
`buffer_pool`:

1. **`std::pmr::memory_resource` (`bytes_mut::allocate`, `bytes::copy`, `chain.coalesce`)**:
   - Allocates both the payload and an internal `resource_block` in a single
     request to the resource (see [examples/receive.cc](../examples/receive.cc)).
   - When sizing a fixed-capacity arena (such as
     `std::pmr::monotonic_buffer_resource`), budget extra bytes beyond the raw
     payload capacity for alignment and the trailing control block.
   - Keep the `memory_resource` and its backing memory alive until the final
     slice or pool slot releases, and use a thread-safe resource if handles can
     be destroyed concurrently across threads.
2. **Exact-size external slabs (`from_owner` or `adopt` + `buffer_pool(std::move(slab), slot_size)`)**:
   - Keeps control metadata on the heap *outside* the slab so 100% of an
     exact-size page or DMA region remains usable for slots.
   - Pass an uncommitted `bytes_mut` (`slab.size() == 0`) whose `capacity()` is
     a positive exact multiple of `slot_size`.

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
