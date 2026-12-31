# mbytes

Use `import mbytes;` to parse C++20 byte buffers in place. A parser can read
a contiguous string, a chain of shared buffers or a transport's own fragments
through the same cursor operations. The core uses the C++ standard library.
On POSIX, `import mbytes.posix;` also exposes a send-side `iovec` adapter
and re-exports the core.

- [Design decisions](docs/design.md) explain how ownership, cursor capabilities
  and bounded views fit together.
- [Adapt a third-party buffer](docs/adapters.md) covers projections, cursor
  wrappers, short writes and externally managed memory.
- [Build the interop examples](examples/interop/README.md) with Folly and
  Asio, ScyllaDB and Seastar, RocksDB and Abseil, or 3FS and jemalloc.

Here a two-byte length crosses a fragment boundary. The last fragment also
contains the start of the next frame.

```cpp
import std;
import mbytes;

int main() {
    using namespace std::literals;
    std::array parts{"\0"sv, ""sv, "\003a"sv, "bcnext"sv};
    auto input = mbytes::from_chunks(parts);
    auto length = mbytes::read_be<std::uint16_t>(input);
    if (!length) return 1;
    auto body = mbytes::take_prefix(input, *length);
    if (!body) return 1;
    return mbytes::compare(*body, mbytes::make_cursor("abc"sv)) == 0 &&
           mbytes::compare(input, mbytes::make_cursor("next"sv)) == 0 ? 0 : 1;
}
```

## Adapt an existing buffer

Use `make_cursor(data)` for a contiguous byte or character range, `bytes`,
`bytes_mut` or `buffer_chain`. Only the committed prefix of `bytes_mut` is
readable. A raw character array includes its terminator. Use a string view
when the terminator lies outside the message.

Use `from_chunks(parts)` for a range of contiguous fragments. It skips empty
fragments. To adapt other descriptors, supply a projection callable on a
const object that returns `mbytes::byte_span`. Forward ranges require a
copyable projection. Pass a capturing lambda by `std::ref` if it outlives
the cursor.

```cpp
auto input = mbytes::from_chunks(packets, [](const auto& packet) {
    return mbytes::as_byte_span(packet.payload());
});
```

The factories borrow lvalues and accept temporary borrowed ranges such as
spans. Keep the source and any referenced projection alive through the
last read. The range determines which operations are safe.

- A forward range gives a copyable cursor. Its payloads must stay stable
  across iterator increments and independent reads.
- A single-pass range gives a move-only input. Its current payload may
  expire as soon as its last byte is consumed. Use `copy_to` or pass
  `std::move(input)` to `for_each_chunk_while` and continue from the
  returned position. See the [streaming example](docs/adapters.md#consume-a-single-pass-range).

A custom adapter can implement the following operations directly. The cursor
holds the position, so parsers can advance independently of the buffer owner.

| Concept | Contract |
| --- | --- |
| `byte_input` | Expose the current prefix through `chunk() const`. Implement `consume(n)` within that prefix or provide the stronger `byte_cursor` operations. |
| `byte_cursor` | `chunk() const` returns a `byte_span` over the current contiguous prefix. An empty span means end of input. `advance(n)` consumes exactly `n` bytes across fragments, or returns false and leaves the position unchanged. |
| `forward_byte_cursor` | The cursor is copyable. Advancing a copy leaves other positions intact. |
| `sized_byte_cursor` | `remaining() const` returns the exact number of unread bytes as `std::size_t`. |
| `byte_sink` | `writable_tail()` returns a `mutable_byte_span`. `commit(n)` publishes the initialized prefix and returns true, or leaves the published length unchanged and returns false. |

[The Folly and Asio example](examples/interop/folly_asio.cc) projects an
`IOBuf` chain into a cursor and receives into an `IOBufQueue`.
[The ScyllaDB example](examples/interop/scylla.cc) wraps a `FragmentedView`
as a sized cursor. All third-party examples use an
[independent CMake build](examples/interop/README.md).

## Parse a frame

`read_exact(input, out)`, `read_be<T>(input)` and `read_le<T>(input)`
work across fragments. The integer readers return an optional unsigned
integer. On short input the position and destination stay unchanged. With
an unsized cursor, `read_exact` checks that the requested prefix fits before
writing. To roll back several reads together, parse a copy of a forward
cursor and assign it back only when the whole frame is available.

`take_prefix(input, n)` advances a forward cursor and returns an optional
`bytes_view` bounded to those bytes. A short input leaves the cursor in place.
The view is itself a sized forward cursor. `body->chunks()` and `chunks(input)`
give C++20 ranges of nonempty spans. `remaining()` counts bytes, while the
range distance counts fragments. `for_each_chunk_while(input, accept)` stops
at the first rejected span and returns a cursor at that position.
`compare(a, b)` compares two forward cursors lexicographically. Both operations
work on copies when passed forward cursor lvalues.

Use `reader_ref` at a non-template parser boundary. Construct it from a live
forward cursor lvalue. This move-only handle stores a pointer to the cursor
and a pointer to its operations. Reads advance the original position.

## Write a field or copy a stream

Pass `writer_ref{sink}` to a non-template encoder. It borrows a mutable
sink lvalue and forwards writes to that sink. `prepare(sink, minimum)`
requests contiguous space. A sink can implement `prepare(minimum)` to grow
its storage. Otherwise the helper checks its current writable tail. An
empty result for a positive request means the field did not fit. Call
`commit(n)` after initializing the first `n` bytes.

`copy_to(input, sink)` requests at least one writable byte at a time and
copies as much as each pair of spans allows. It returns the committed byte
count and leaves any uncommitted suffix available for the next call.
It accepts a single-pass input, a typed cursor or a `reader_ref` and
works with both concrete sinks and `writer_ref`.
For both `read_exact` and `copy_to`, keep the destination disjoint from the
source.

## Choose the ownership boundary

| Type | Contract |
| --- | --- |
| `bytes` | Copying shares immutable data. `slice(offset, length)` keeps the selected range alive. `split_to(n)` consumes the first n bytes and returns them. |
| `bytes_mut` | A move-only, fixed-capacity writable range. `view()` exposes the initialized prefix. `std::move(buf).freeze()` transfers that prefix to a shared immutable handle. |
| `buffer_chain` | An ordered, move-only collection of nonempty `bytes`. The first four descriptors fit inline. |
| `cursor` | A borrowed read position over a span, a `bytes` handle or a chain. Copies advance independently. |
| `buffer_pool` | A thread-safe pool of fixed-size slots backed by one allocation for payloads. Copies share the pool. |

Use `bytes::copy(span)` for borrowed input. Pass an owning contiguous container
of one-byte elements to `bytes::from_owner(std::move(container))` to keep the
container itself alive. The container must own a stable range and callers must
stop writing through any other aliases. A moved vector retains its payload.
Moving an inline container can copy its elements.

For a lease, pass `std::move(lease)` and a projection to `bytes::from_owner`
or `bytes_mut::from_owner`. The projection selects a contiguous region after
the owner reaches its final address. The mutable form starts with zero
committed bytes and requires exclusive access. See the [3FS
example](examples/interop/hf3fs.cc) for a payload stored at an offset.

For externally managed memory, pass a span and a no-argument `noexcept`
release callback to `bytes::adopt` or `bytes_mut::adopt`. The callback must
be nothrow movable. It runs once on the thread that releases the last handle,
immediately for an empty region, or during cleanup if control-block allocation
fails. Capture everything needed to return the memory to its owner.

A nonempty slice retains the original storage through an intrusive strong
reference. Each allocation or active pool slot has one control block.
Copying and slicing share that block. Moving and freezing transfer the
reference. An empty slice retains nothing. To keep a short header for a
long time, consider copying it so the receiver can reuse its slot.

Use `bytes::from_static` for immutable data with a constant address and
length. It accepts static arrays and string views over literals. The
compiler checks the range at compile time. A raw character array includes
its terminator, so use `bytes::from_static(std::string_view{"GET"})` for
just the three letters. Static handles allocate nothing and skip reference
counting. Keep the underlying storage immutable.

## Receive and publish

1. Allocate with `bytes_mut::allocate(capacity)` or acquire a pool slot.
   Both start with size zero. A recycled slot can contain old data.
2. Write into `writable_tail()` and call `commit(n)` only for bytes actually
   initialized by the writer. `append(span)` copies and commits in one step.
   Both return false and preserve the size when capacity is insufficient.
3. Use `split_to(n)` to extract an initialized prefix. Use `split_off(offset)`
   to partition capacity, including spare space for independent receives.
   Each handle can write only its own range.
4. Finish all writes before freezing a range. Discard writable spans before
   splitting, moving or freezing. C++ cannot revoke outstanding raw pointers.

A `buffer_pool(slots, slot_size)` requires two positive dimensions. To use
external storage, pass `buffer_pool(std::move(slab), slot_size)` with a
`bytes_mut` that has zero committed bytes and capacity equal to a positive
multiple of the slot size. The pool keeps the slab until its final slot and
pool handle have both been released.

`bytes_mut::allocate(capacity, resource, alignment)`, `bytes::copy(span, resource)`
and `chain.coalesce(resource)` use a supplied `std::pmr::memory_resource&`
when allocating a buffer. A single request covers the payload, padding and
control block. Budget extra space in fixed arenas. Alignment defaults to
`alignof(std::max_align_t)` and must be a power of two. Keep the resource
alive until the last release. See [supplying storage](docs/adapters.md#supply-the-payload-storage)
for how to use a full existing region as payload.

`try_acquire()` returns an empty optional on exhaustion. The pool allocates
the slot metadata once during construction. Acquisition and return reuse
those records and take a mutex. The last reference to any part of a slot
returns that slot to the pool. Other slots can be reused independently.

For asynchronous I/O, the operation must retain the handles until the transport
guarantees local reuse. Cancelling a waiter can leave the device active.
Keep memory registrations, remote access permissions and completion tracking
in the transport. The [receive example](examples/receive.cc) models two
sends holding references to the same payload.

## Send a chain

Chain operations move or share descriptors. `split_to(n)` can split a segment
at the boundary. `left.try_extend(right)` extends a nonempty slice with a
nonempty, immediately adjacent suffix sharing its owner. The suffix stays
valid. Static spans lack a shared allocation identity, so `try_extend`
declines them. A failed join leaves both slices unchanged. `coalesce()` shares
storage when every segment joins in order. Otherwise it copies the whole
message into one allocation. The chain keeps its original boundaries.
Prepending or removing leading segments can move the remaining descriptors.

Validate lengths before slicing or splitting an owning buffer.
Out-of-range arguments throw `std::out_of_range` in exception-enabled builds
and abort when exceptions are disabled.

`fill_iov(cursor, descriptors)` fills as many whole remaining segments as fit
and reports both descriptor count and byte count. It leaves the caller's cursor
unchanged. After a successful `writev`, advance by the actual number of bytes
written, then refill for the next call. Keep the source stable and use the
descriptors only for output.

## Toolchain requirements

The library uses C++20 language features and imports the standard library
as a module. C++23 standardizes `import std;`. For the C++20 mode used here,
choose a toolchain that also provides the module in that mode, such as
Clang 23 with libc++ or GCC 16 with libstdc++. Install the library's module
sources and manifest (`libc++.modules.json` or `libstdc++.modules.json`).
Clang also needs a matching `clang-scan-deps`.

Import `std` in each consumer that uses standard library names. Both build
systems compile the standard library module for the selected configuration.

## Build with CMake

Use CMake 4.5 or newer and Ninja 1.11 or newer for module discovery.

```sh
cmake -S . -B build/clang -G Ninja -DCMAKE_CXX_COMPILER=/usr/bin/clang++ -DCMAKE_CXX_FLAGS=-stdlib=libc++
cmake -S . -B build/gcc -G Ninja -DCMAKE_CXX_COMPILER=/usr/bin/g++
for dir in build/clang build/gcc; do
    cmake --build "$dir"
    ctest --test-dir "$dir" --output-on-failure
done
```

Consumers can use `add_subdirectory(path/to/mbytes)` and link to
`mbytes::mbytes` or `mbytes::posix`. The receive example and tests build
only when mbytes is the top-level project. Run `./build/clang/receive` to
see when a receive slot returns to the pool.

## Build with Buck2

Install DotSlash and use the checked-in launchers. The Buckmod fork of Buck2
provides `cxx_module` in its Prelude. This workspace uses
`buckmod/rules_cpp_toolchain@0.2.1` as a development dependency to configure
C++20. A consuming workspace supplies its own toolchain and configuration.

```sh
./buck2 mod check
./buck2 test //... -c cxx.compiler=clang
./buck2 test //... -c cxx.compiler=gcc
./buck2 run //examples:receive -m release
```

The default compiler is Clang with libc++. GCC uses libstdc++. Both prefixes
default to `/usr`. Override them in the ignored `.buckconfig.local` as needed.

```ini
[cxx]
llvm_prefix = /opt/llvm
gcc_prefix = /usr
```

To consume a checkout at `vendor/mbytes`, add this entry to `deps` in the
root project's `MODULE.bzl`.

```python
deps = {
    "wire": local("vendor/mbytes", package = "buckmod/mbytes"),
}
```

Run `./buck2 mod resolve` and depend on `wire//:mbytes` or `wire//:posix`
from a module-aware target. Tests and examples belong to the standalone
workspace.
