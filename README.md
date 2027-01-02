# mbytes

`mbytes` is a C++20 module library for working with owned and fragmented byte
buffers without unnecessary copies. It separates **buffer lifetime** (`bytes`,
`bytes_mut`, `buffer_chain`) from **byte traversal and output**
(`cursor`, `from_chunks`, `bytes_view`, `byte_sink`, `reader_ref`, `writer_ref`),
allowing one parser or encoder to operate over contiguous spans, reference-counted
buffer chains, or a third-party transport's native descriptors.

- `import mbytes;` provides the core ownership types, cursor/sink concepts, and
  parsing algorithms using only the C++ standard library.
- `import mbytes.posix;` (on UNIX platforms) re-exports `mbytes` and adds
  `fill_iov` for `writev` output and `prepare_iov` for `readv` and `recvmsg`.
- [`<mbytes/ffi.h>`](include/mbytes/ffi.h) lets C and other foreign callers
  keep a buffer, share immutable slices and return the original storage to C++.
  The core library provides the C symbols.

### Further Documentation

- [Adapting External Buffers and Transports](docs/adapters.md) — recipes for
  projecting descriptors, streaming single-pass ranges, bridging
  `std::streambuf`, implementing custom cursors/sinks, and retaining external
  leases or DMA slots.
- [Architecture and Design Notes](docs/design.md) — chunk-based cursor design,
  intrusive reference counting, PMR memory layout, chain growth, and C++20 module partitions.
- [Third-Party Interop Examples](examples/interop/README.md) — standalone builds
  integrating with Folly + Asio, ScyllaDB + Seastar, RocksDB + Abseil, and
  3FS + jemalloc.

---

## Quick Start

### 1. Parse a fragmented frame in place

A wire protocol frame often arrives split across multiple buffers, with the
tail of one buffer holding the start of the next frame. `from_chunks` projects
a sequence of fragments into a cursor, `read_be` decodes integers across
boundaries, and `take_prefix` bounds the frame body without copying:

```cpp
import std;
import mbytes;

int main() {
    using namespace std::literals;

    // A 2-byte big-endian length (0x0003) split across fragments, followed by
    // the 3-byte body "abc" and the start of the next frame ("next").
    std::array fragments{"\x00"sv, ""sv, "\x03" "a"sv, "bcnext"sv};
    auto input = mbytes::from_chunks(fragments);

    auto length = mbytes::read_be<std::uint16_t>(input);
    if (!length) return 1;

    auto body = mbytes::take_prefix(input, *length);
    if (!body) return 1;

    // `body` exposes only "abc" ("a" then "bc"); `input` now sits at "next".
    bool ok = mbytes::compare(*body, mbytes::make_cursor("abc"sv)) == 0 &&
              mbytes::compare(input, mbytes::make_cursor("next"sv)) == 0;
    return ok ? 0 : 1;
}
```

### 2. Write fields around an existing payload

A `buffer_chain` accepts both encoded fields and existing `bytes` handles.
The encoder writes the length and status into one allocation. The chain
places the payload between them in wire order and keeps its storage alive.

```cpp
import std;
import mbytes;

int main() {
    using namespace std::literals;
    auto payload = mbytes::bytes::from_static("abc"sv);
    mbytes::buffer_chain frame;
    if (!mbytes::write_be<std::uint16_t>(frame, 3)) return 1;
    if (!mbytes::write_bytes(frame, payload)) return 1;
    if (!mbytes::write_be<std::uint8_t>(frame, 0)) return 1;

    auto input = mbytes::make_cursor(frame);
    if (input.read_be<std::uint16_t>() != 3) return 1;
    auto body = mbytes::take_prefix(input, 3);
    if (!body || mbytes::compare(*body, mbytes::make_cursor("abc"sv)) != 0)
        return 1;
    return input.read_be<std::uint8_t>() == 0 ? 0 : 1;
}
```

See [examples/receive.cc](examples/receive.cc) for a reply that uses a
PMR arena for the encoded fields and forwards a received payload in place.

---

## Buffer Ownership (`bytes`, `bytes_mut`, `buffer_chain`)

| Type | Role | Ownership & Threading |
| --- | --- | --- |
| `bytes` | Immutable view over shared storage (`data()`, `size()`, `view()`). Supports zero-copy `slice(offset, len)`, `split_to(n)`, `remove_prefix(n)`, and `try_extend(suffix)`. | Copyable; atomic intrusive refcount (`noexcept` copy/move). Empty and static handles skip refcounting. |
| `bytes_mut` | Fixed-capacity writable buffer separating committed bytes (`size()`, `view()`) from spare space (`capacity()`, `writable_tail()`). Models `byte_sink`. | Move-only exclusive access. Convert to `bytes` via `std::move(buf).freeze()`. |
| `buffer_chain` | Growable `byte_sink` and sequence of immutable segments. Supports `append`, `prepend`, `split_to(n)` and `coalesce()`. | Move-only. One writer owns the spare capacity. Copies of published segments retain their original ranges. |

### Acquiring and Importing Storage

Choose how storage enters `mbytes` based on who allocates and frees it:

- **Heap or `std::pmr::memory_resource`**:
  - `bytes_mut::allocate(capacity)` or `bytes_mut::allocate(capacity, resource, alignment)`
    allocates storage and its control block in one request (`alignment` defaults
    to `alignof(std::max_align_t)` and must be a power of two; keep `resource`
    alive until the last handle releases).
  - `bytes::copy(span)` or `bytes::copy(span, resource)` copies borrowed input
    into a fresh immutable buffer.
- **Compile-time constants**:
  - `bytes::from_static(range)` wraps a `consteval`-checked static byte or
    character range without allocating or reference counting. Pass a
    `std::string_view` literal (`"GET"sv`) rather than a raw string literal if
    you want to exclude the trailing `'\0'`.
- **External C++ owners and leases**:
  - `bytes::from_owner(std::move(owner)[, project])` retains a move-constructed
    owning container (such as `std::vector<std::byte>`) or custom lease (such as
    a cache pin), evaluating `project(stored_owner)` after the owner reaches its
    final address.
  - `bytes_mut::from_owner(std::move(owner), project)` does the same for an
    exclusively owned writable region, starting with `size() == 0`.
- **Raw spans with release callbacks**:
  - `bytes::adopt(span, release)` and `bytes_mut::adopt(span, release)` pair an
    externally managed region with a `noexcept`, nothrow-movable `release()`
    callback. The callback runs once when the final non-empty handle drops (or
    immediately if `span` is empty or control-block allocation fails).
- **Transferring ownership across a C ABI**:
  - `std::move(buf).into_raw()` transfers a `bytes` or `bytes_mut` into a
    [C token](include/mbytes/ffi.h). Use `bytes::from_raw(std::move(token))`
    or `bytes_mut::from_raw(std::move(token))` to take it back. Each transfer
    clears the source and keeps the existing storage and control block.
    See [FFI ownership rules](docs/adapters.md#9-transfer-ownership-across-a-c-abi).

> **Small long-lived headers** — Each non-empty slice keeps the whole allocation
> alive. Copy a header with `bytes::copy(hdr.view())` if the rest of a large
> receive buffer should be released immediately.

### Writing to a growing chain

Use `buffer_chain chain;` for ordinary heap storage or
`buffer_chain chain(resource);` to select a `std::pmr::memory_resource` for new
data blocks and copies made by `pack(limit)` and `coalesce()`. The resource
must outlive the chain and all slices backed by it. The first four segment descriptors fit
inline. Additional descriptors use a standard vector.

The default block size starts at 512 bytes and doubles up to 128 KiB.
Pass `mbytes::buffer_growth{.initial = 4096, .limit = 65536}` to the
constructor, optionally after the memory resource, to set a different
range. Choose `0 < initial <= limit`. Equal values select fixed growth.
A field larger than the limit still gets a contiguous window large enough
to hold it. The next allocation returns to the configured limit.
`reserve_segments(n)` reserves descriptor storage for a total of `n`
segments, leaving the payload and published length unchanged.

- `chain.prepare(n)` reserves at least `n` contiguous bytes for one field.
  It may allocate a data block or space for another descriptor.
  `chain.writable_tail()` returns only the window available immediately and
  can be empty even when the data block has spare capacity.
- Fill the window and call `chain.commit(n)` with the initialized byte count.
  A successful commit publishes the bytes immediately to `size()`, `segments()`
  and new cursors. It never allocates. An oversized commit returns `false`
  and leaves the chain unchanged.
- Use `write_exact` to copy a contiguous field, `copy_to` to stream across
  blocks, or `append(bytes)` to attach shared data. Later writes can reuse
  spare space from before the attachment.
- Discard borrowed windows, segment spans and cursors before modifying the
  chain, including calling `prepare` again. To retain a segment independently,
  copy its `bytes` handle.

### Receiving into multiple windows

Call `chain.prepare_many(windows, maximum)` with an array or span of
`mutable_byte_span` values. It returns the number of entries filled, in
write order. The array bounds the window count and the optional `maximum`
bounds their combined length. The first window uses the current writable
tail. Further blocks follow the chain's growth policy and memory resource.
Use equal initial and limit values for fixed-size blocks.

Fill the windows in order, then call `chain.commit(n)` with the actual byte
count across all windows. The bytes appear after the existing data in the
same chain. A short read leaves the unwritten suffix and later blocks
available for reuse. `commit(0)` releases the reservation and publishes
nothing. An excessive count returns `false` and leaves the batch pending.

A chain accepts one outstanding batch. Empty output, a zero byte budget
or a pending batch returns zero windows. Until completion, `prepare` and
`writable_tail` return empty spans. Finish the batch before changing the
chain's segments, including splitting, packing or joining chains. Keep the
chain and descriptors alive until the transport stops using them.

### Joining chains

`append` and `prepend` accept a single `bytes` or an entire `buffer_chain`.
Both operations preserve segment order and share the original payloads.
Pass an lvalue to keep the source or move a chain to transfer its segments.

```cpp
import std;
import mbytes;

int main() {
    using namespace std::literals;
    mbytes::buffer_chain header, body, frame;
    if (!mbytes::write_be<std::uint16_t>(header, 3)) return 1;
    body.append(mbytes::bytes::from_static("ab"sv));
    body.append(mbytes::bytes::from_static("c"sv));

    frame.append(std::move(body));
    frame.prepend(header);
    return body.empty() && header.size() == 2 && frame.size() == 5 ? 0 : 1;
}
```

The destination keeps its write block and allocation policy. Moving a
non-empty source leaves it empty and ready for new writes. Keep any resources
backing the transferred segments alive until their final release.
Appending or prepending a chain to itself duplicates its committed sequence
once. A self-move leaves it unchanged.

### Packing small segments for transmission

When a message contains many tiny fields, `chain.pack(4096)` combines
consecutive whole segments into groups of at most 4096 bytes each.
The limit applies to each group. Larger segments and singletons keep
their original storage. Adjacent slices of one owner can share a single
descriptor. Other groups require a copy. Call `pack` before creating
cursors or filling an `iovec` array. Plain `append` and `prepend` preserve
the input segmentation.

### Writing, Splitting, and Coalescing

1. **Populate `bytes_mut`**: Either copy and publish in one step with
   `buf.append(span)`, or write into `buf.writable_tail()` and call
   `buf.commit(n)` for the exact byte count initialized. Both return `false` and
   leave `size()` unchanged if spare capacity is insufficient.
2. **Partition writable buffers**:
   - `buf.split_to(n)` extracts the first `n` *committed* bytes as a separate
     `bytes_mut` (with capacity `n`), leaving the remaining committed bytes and
     spare capacity in `buf`.
   - `buf.split_off(offset)` splits capacity at `offset` (up to `capacity()`),
     allowing one allocation to be divided into disjoint writable
     regions for concurrent receives before freezing.
   - Discard any raw `view()` or `writable_tail()` spans before splitting,
     moving, or freezing.
3. **Rejoin adjacent slices**:
   - `left.try_extend(right)` merges `right` onto `left` in O(1) when both are
     non-empty, share the same live control block, and sit adjacent in memory
     (`left.data() + left.size() == right.data()`). Static buffers carry no
     control block and are never merged by `try_extend`.
   - `chain.coalesce([resource])` returns a single `bytes` without copying if
     every segment in the `buffer_chain` extends consecutively; otherwise it
     allocates one contiguous buffer and copies all segments into it. The chain
     itself keeps its original segmentation.

### Error Handling and Temporary Safety

- Capacity checks (`commit`, `bytes_mut::append`, cursor `advance` /
  `read_exact`) report exhaustion via `bool` or `std::optional` without throwing.
- Precondition violations—out-of-range offsets in `slice`, `split_to`,
  `split_off`, or `remove_prefix`, non-power-of-two PMR alignments, or size
  overflow—throw `std::out_of_range` when exceptions are enabled and call
  `std::abort()` under `-fno-exceptions`.
- If allocation fails during `chain.prepare(n)`, the exception propagates
  and previously committed segments remain intact.
- `.data()`, `.view()`, and `buffer_chain::segments()` are deleted on rvalues to
  prevent dangling spans into temporary handles.

---

## Cursors, Views, and Sinks

Parsers and encoders interact with buffers through lightweight C++20 concepts
rather than concrete container types.

### Creating a Cursor or Input Stream

- **Contiguous ranges and `mbytes` containers**: `make_cursor(source)` borrows
  a `bytes`, `bytes_mut` (its committed prefix), `buffer_chain`, or any borrowed
  contiguous `byte_range` of `std::byte`, `char`, `unsigned char`, `signed char`,
  or `char8_t` (such as `std::span` or `std::string_view`, or an lvalue
  `std::string` / `std::vector`). Rvalue owning containers are rejected at
  compile time.
- **Fragmented ranges**: `from_chunks(parts[, project])` adapts a borrowed range
  of fragments, automatically skipping empty spans. Supply an optional
  projection `const F&` mapping each element to `mbytes::byte_span`:
  - Over a `std::ranges::forward_range`, `from_chunks` returns a copyable
    `forward_byte_cursor` (accepts any copy-constructible projection, including
    capturing lambdas passed by value; use `std::ref` only when sharing mutable
    projection state across copies).
  - Over a single-pass `std::ranges::input_range`, `from_chunks` returns a
    move-only `byte_input` that holds the iterator at the current fragment until
    its final byte is consumed.

```cpp
auto input = mbytes::from_chunks(packets, [](const Packet& pkt) {
    return mbytes::as_byte_span(pkt.payload());
});
```

### Partial transfers and lookahead

Use partial operations when a caller can resume after a short transfer.
Each returns the number of bytes actually consumed or published. A zero
request returns zero. Keep the input and output storage disjoint.

| Operation | Effect |
| --- | --- |
| `read_at_most(input, dst)` | Copy from any `byte_input` until the destination fills or input ends. Leave the rest of `dst` untouched. |
| `skip_at_most(input, n)` | Consume up to `n` bytes across chunks. |
| `skip_while(input, pred)` | Consume the longest prefix of bytes accepted by `pred(std::byte)`. Leave the first rejected byte unread. |
| `write_at_most(sink, src)` | Fill successive windows until all bytes are written, no space is available, or a commit fails. Resume with `src.subspan(written)`. |

Wrap a position in `counting_input in(cursor)` to track `in.consumed()`
from that position. The wrapper stores its input by value. Copies of a
forward cursor keep independent counts. Move a single-pass input into the
wrapper to continue consuming it there.

`can_advance(input, n)` tests availability on a sized or forward cursor.
`peek_exact(input, scratch)` returns an optional contiguous span as long as
`scratch`. It borrows the current chunk when the prefix fits and otherwise
copies the prefix into the supplied scratch space. Keep both sources alive
and disjoint. Short input leaves scratch untouched. Both operations also
accept `reader_ref` and preserve the read position.

### Scanning and retaining a frame

`take_until` finds the first complete delimiter across chunks, consumes it
and returns a borrowed view of the preceding bytes. It accepts a `char`,
`std::byte`, `std::string_view` or `byte_span`. An empty or missing delimiter
returns `std::nullopt` and leaves the input unchanged. A delimiter at the
current position yields a successful empty view.

`take_while` returns the longest matching prefix as a view, which may be
empty. Both operations require a forward cursor. Call `retain(view)` when
the bytes need to outlive the input.

```cpp
import std;
import mbytes;

int main() {
    using namespace std::literals;
    std::array parts{"GET /items\r"sv, "\nnext"sv};
    mbytes::counting_input input(mbytes::from_chunks(parts));
    auto line = mbytes::take_until(input, "\r\n"sv);
    if (!line) return 1;
    auto method = mbytes::take_while(*line, [](std::byte b) {
        return b != std::byte{' '};
    });
    auto saved = mbytes::retain(method);
    return saved.size() == 3 && input.consumed() == 12 ? 0 : 1;
}
```

`retain(cursor)` returns a `buffer_chain` holding the remaining bytes of a
forward cursor and preserves its position. Cursors over `bytes` and
`buffer_chain` share immutable slices. Keep the original descriptors stable
until the borrow ends. Spans, mutable storage and ordinary `from_chunks`
projections supply borrowed data, so retaining them copies the visible bytes.
Any external resources backing shared slices must outlive those slices.

### Reading, Framing, and Type Erasure

All exact readers operate atomically with respect to short input: if fewer bytes
remain than requested, they leave both the cursor position and destination
buffer untouched. To roll back across *multiple* fields when a frame is
incomplete, parse a copy of a `forward_byte_cursor` and commit the advanced
position once the full frame succeeds:

```cpp
import std;
import mbytes;

// Non-template parser boundary using `reader_ref` (two pointers, no allocation).
std::optional<std::uint16_t> parse_header(mbytes::reader_ref in) {
    auto magic = mbytes::read_be<std::uint16_t>(in);
    if (magic != 0xCAFE) return std::nullopt;
    return mbytes::read_be<std::uint16_t>(in);
}

template <mbytes::forward_byte_cursor C>
std::optional<mbytes::bytes_view<C>> next_frame(C& input) {
    auto trial = input;
    auto body_len = parse_header(mbytes::reader_ref{trial});
    if (!body_len) return std::nullopt;

    auto body = mbytes::take_prefix(trial, *body_len);
    if (!body) return std::nullopt; // Full body not yet buffered; `input` stays put.

    input = trial;
    return body;
}
```

Key traversal and output operations:

- **Primitive & exact reads**: `read_exact(cursor, mutable_byte_span)`,
  `read_be<T>(cursor)`, and `read_le<T>(cursor)` (for any unsigned integer `T`
  other than `bool`) work on any `forward_byte_cursor` or `reader_ref`. Concrete
  `mbytes::cursor` instances also provide member `.read_exact(out)`,
  `.read_be<T>()`, and `.read_le<T>()`.
- **Bounded subviews**: `take_prefix(cursor, n)` advances `cursor` by `n` bytes
  and returns `std::optional<bytes_view<C>>`. `bytes_view<C>` is itself a
  `sized_byte_cursor` and `forward_byte_cursor` clipped to `n` bytes.
- **Chunk iteration**:
  - `chunks(cursor)` and `view.chunks()` return a C++20 `input_range` of
    non-empty `byte_span` fragments (iterating a private copy of `cursor`).
  - `for_each_chunk_while(input, accept)` invokes `accept(byte_span)` on each
    non-empty chunk while it returns `true`, consuming accepted chunks and
    returning the cursor/input positioned at the first rejected chunk.
  - `compare(a, b)` lexicographically compares two `forward_byte_cursor` values
    (`std::strong_ordering`).
- **Sinks, field writers, and streaming copies**:
  - `write_bytes(sink, payload)` publishes an entire immutable `bytes` value
    or returns `false` with the published length unchanged. A `buffer_chain`
    shares the payload. A sink with only the basic protocol uses
    `write_exact` to copy it. A `writer_ref` preserves the sink's behavior.
  - `write_exact(sink, byte_span)`, `write_be<T>(sink, value)`, and
    `write_le<T>(sink, value)` reserve contiguous space via `prepare(sink, n)`
    and publish it with `sink.commit(n)` in one step, working on any `byte_sink`
    (including `bytes_mut`, `buffer_chain` and `writer_ref`). If the sink returns
    a short window, they return `false` and leave the published length unchanged.
  - `prepare(sink, minimum)` calls `sink.prepare(minimum)` if the sink supports
    on-demand growth, or falls back to `sink.writable_tail()`, returning an
    empty span if fewer than `minimum` contiguous bytes are available. Follow
    manual writes with `sink.commit(n)`.
  - `writer_ref{sink}` borrows a mutable `byte_sink` lvalue across non-template
    encoding boundaries.
  - `copy_to(input, sink)` streams bytes from any `byte_input` (including
    single-pass streams and `reader_ref`) into any `byte_sink` (including
    `bytes_mut` and `writer_ref`), stopping cleanly on end-of-input or sink
    exhaustion and returning the total committed byte count. Keep source and
    destination memory disjoint in `read_exact`, `write_exact`, and `copy_to`.

### Vectored POSIX Send (`mbytes.posix`)

`fill_iov(cursor, std::span<iovec>)` populates as many remaining non-empty
chunks as fit in the descriptor array without mutating the caller's cursor,
returning `iov_batch{count, size}`. Advance the cursor by the actual byte count
returned by `writev` and refill on partial writes or descriptor limits:

```cpp
#include <sys/uio.h>
#include <unistd.h>

import std;
import mbytes.posix;

void write_all(int fd, mbytes::cursor input) {
    std::array<iovec, 16> iov{};
    while (input.remaining() > 0) {
        auto batch = mbytes::fill_iov(input, iov);
        ssize_t n = ::writev(fd, iov.data(), static_cast<int>(batch.count));
        if (n <= 0) break; // Handle EINTR / EAGAIN / error as needed.
        (void)input.advance(static_cast<std::size_t>(n));
    }
}
```

Keep the underlying buffer owner alive for the entire duration of the write (or
until the asynchronous completion callback fires) and treat the resulting
`iovec` array as read-only output descriptors.

### Vectored POSIX receive

Use `prepare_iov` to write directly into a chain that may already contain
an incomplete frame. The adapter fills the caller's descriptors and returns
the entry count and total byte budget. This example returns the number of
bytes appended, zero on EOF, or an empty optional on failure.

```cpp
#include <sys/uio.h>

import std;
import mbytes.posix;

std::optional<std::size_t> receive_once(int fd, mbytes::buffer_chain& input) {
    std::array<iovec, 16> vec{};
    auto batch = mbytes::prepare_iov(input, vec, 65536);
    if (!batch.count) return std::nullopt;
    auto n = ::readv(fd, vec.data(), static_cast<int>(batch.count));
    if (n < 0) {
        (void)input.commit(0);
        return std::nullopt;
    }
    auto received = static_cast<std::size_t>(n);
    if (!input.commit(received)) return std::nullopt;
    return received;
}
```

Use an array within the platform's I/O vector limit. For `recvmsg`, commit
only the number of bytes actually stored, even when the transport reports
the full length of a truncated datagram. For asynchronous I/O, wait for
completion before committing or releasing the reservation. Parse the
published bytes with `make_cursor(input)` and use `split_to` to extract
complete frames.

---

## Toolchain and Build

### Requirements

`mbytes` compiles as C++20 modules and uses `import std;` (standardized in
C++23, supported in C++20 mode by recent toolchains):

- **Clang 23+ with libc++** (including `libc++.modules.json`, library module
  sources, and a matching `clang-scan-deps`), or
- **GCC 16+ with libstdc++** (including `libstdc++.modules.json` and library
  module sources).

Consumers that reference standard library names should also `import std;`. Both
CMake and Buck2 compile the standard library module automatically for the active
toolchain.

### Build with CMake

Requires **CMake 4.5+** and **Ninja 1.11+**:

```sh
cmake -S . -B build/clang -G Ninja \
    -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
    -DCMAKE_CXX_FLAGS=-stdlib=libc++
cmake -S . -B build/gcc -G Ninja \
    -DCMAKE_CXX_COMPILER=/usr/bin/g++

for dir in build/clang build/gcc; do
    cmake --build "$dir"
    ctest --test-dir "$dir" --output-on-failure
done
```

To embed `mbytes` in another CMake project, call `add_subdirectory(path/to/mbytes)`
and link against `mbytes::mbytes` or `mbytes::posix`. Tests and the standalone
`receive` example (`./build/clang/receive`) are built only when `mbytes` is the
top-level project.

### Build with Buck2

Requires [DotSlash](https://dotslash-cli.com/) to run the checked-in `./buck2`
and `./buckmod` launchers (using the Buckmod fork of Buck2 with `cxx_module`
support in Prelude):

```sh
./buck2 mod check
./buck2 test //... -c cxx.compiler=clang
./buck2 test //... -c cxx.compiler=gcc
./buck2 run //examples:receive -m release
```

Clang (`libc++`) is the default compiler; `cxx.compiler=gcc` selects GCC
(`libstdc++`). Both toolchains default to `/usr` and can be overridden in an
untracked `.buckconfig.local`:

```ini
[cxx]
llvm_prefix = /opt/llvm
gcc_prefix = /usr
```

To depend on a local checkout (for example at `vendor/mbytes`) from another
Buckmod workspace, register it in the root `MODULE.bzl` (the development
toolchain dependency `buckmod/rules_cpp_toolchain` is ignored for consumers):

```python
deps = {
    "wire": local("vendor/mbytes", package = "zhscn/mbytes"),
}
```

Run `./buck2 mod resolve` and add `wire//:mbytes` or `wire//:posix` to your
module-aware targets.
