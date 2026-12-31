# Connect a transport to mbytes

Start with the lifetime of a receive buffer. If parsing finishes while the
transport holds it stable, borrow the bytes. If work continues after the
callback, retain the transport's owner or copy the data you need. Keeping a
cursor alone cannot extend the lifetime of the payload.

| What the transport provides | How to connect it |
| --- | --- |
| One contiguous byte or character range | Call `make_cursor(data)` on an lvalue or borrowed range. |
| A forward range of spans or string views | Pass the range to `from_chunks`. |
| An iterable sequence of descriptors | Project each descriptor to `byte_span` with `from_chunks(parts, project)`. |
| A native view with a current fragment and a way to consume bytes | Wrap the view as a [cursor](#wrap-a-native-view). |
| Space to write followed by a publish operation | Implement a [sink](#resume-after-a-short-write). |
| A receive slot with a release callback | [Adopt the slot](#retain-a-receive-slot) and freeze the initialized prefix. |

The C++ examples below are separate translation units that import `mbytes`.
For a complete build, see [CMake](../README.md#build-with-cmake) or
[Buckmod](../README.md#build-with-buck2). The [interop programs](../examples/interop/README.md)
exercise real transport types.

## Parse a frame across descriptors

Here each descriptor holds part of the wire data. The two-byte big-endian
length can cross a boundary. The parser must consume a frame only when its
entire body is available.

```cpp
#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <string_view>

import mbytes;

struct packet {
    std::string_view data;
};

std::optional<std::uint16_t> read_length(mbytes::reader_ref input) {
    return mbytes::read_be<std::uint16_t>(input);
}

template<mbytes::forward_byte_cursor C>
std::optional<mbytes::bytes_view<C>> next_frame(C& input) {
    auto trial = input;
    auto size = read_length(mbytes::reader_ref{trial});
    if (!size) return std::nullopt;
    auto body = mbytes::take_prefix(trial, *size);
    if (body) input = trial;
    return body;
}

int main() {
    using namespace std::literals;
    std::array packets{packet{"\0"sv}, packet{""sv}, packet{"\003a"sv},
                       packet{"bc\0\004x"sv}};
    auto input = mbytes::from_chunks(packets, [](const packet& p) {
        return mbytes::as_byte_span(p.data);
    });
    auto body = next_frame(input);
    if (!body || mbytes::compare(*body, mbytes::make_cursor("abc"sv)) != 0)
        return 1;
    auto mark = input;
    return !next_frame(input) && mbytes::compare(input, mark) == 0 ? 0 : 1;
}
```

The first frame borrows `a` and `bc`. The next frame announces four bytes
but contains only `x`. Its header remains unread, ready for a retry.
`reader_ref` advances `trial` inside the non-template function. The typed
cursor retains the ability to copy a position and return a bounded view.

A projection returns exactly `mbytes::byte_span` over stable memory. A
descriptor may be a temporary as long as its payload outlives the cursor.
Returning a span into a local string, or into scratch storage overwritten
on iterator increment, would leave the cursor with invalid data. A probe
can visit a descriptor more than once, so keep projection independent of
consumption. If appending data invalidates iterators, rebuild the cursor
from the retained unread bytes before retrying.

[folly_asio.cc](../examples/interop/folly_asio.cc) uses this pattern twice.
It projects `folly::ByteRange` values from an `IOBuf` chain and uses
`asio::buffer_sequence_begin/end` to iterate either one Asio buffer or a
sequence. The local iterator pair can go out of scope. The underlying
descriptors and payload must still be valid.

## Wrap a native view

When the transport already provides an independently copyable position,
store that position by value. Follow the [cursor contracts](../README.md#adapt-an-existing-buffer)
when implementing the wrapper. The [ScyllaDB adapter](../examples/interop/scylla.cc)
wraps a `FragmentedView` in four steps.

1. Skip empty fragments on construction and after consuming data. An empty
   `chunk()` ends iteration, even if the transport has more fragments.
2. Return the unread prefix of the current fragment as `byte_span`.
3. In `advance(n)`, check the byte count before calling `remove_prefix`.
   Return false on short input and true for `advance(0)`, including at end.
4. Expose `remaining()` when the source knows its unread byte count.

Copy a position, advance one copy, and verify that the other still reads
the original data. C++ can check that the wrapper is copyable but cannot
detect two copies that share a mutable offset. For destructive or streaming
sources, retain a stable window of bytes before exposing a forward cursor.

## Resume after a short write

A sink advertises the next writable span. `copy_to` stops on an empty span
or a failed commit. Advance the write position only on success. A failed
commit may leave bytes in the spare area, so readers must respect the
published length.

```cpp
#include <array>
#include <cstddef>
#include <span>
#include <string_view>

import mbytes;

struct window {
    mbytes::mutable_byte_span space;
    mbytes::mutable_byte_span writable_tail() { return space; }
    bool commit(std::size_t n) {
        if (n > space.size()) return false;
        space = space.subspan(n);
        return true;
    }
};

static_assert(mbytes::byte_sink<window>);

int main() {
    using namespace std::literals;
    std::array parts{"ab"sv, "cde"sv};
    auto input = mbytes::from_chunks(parts);
    std::array<std::byte, 5> storage{};
    window first{std::span{storage}.first(3)};
    window second{std::span{storage}.subspan(3)};
    if (mbytes::copy_to(input, first) != 3) return 1;
    if (input.chunk().size() != 2) return 1;
    return mbytes::copy_to(input, second) == 2 && input.chunk().empty()
        && storage.back() == std::byte{'e'} ? 0 : 1;
}
```

For scatter/gather output, `fill_iov` from `mbytes.posix` builds descriptors
over existing data. Advance by the positive byte count returned by `writev`.
A short write can end partway through a descriptor. Refill the array from
the updated cursor. [The POSIX test](../tests/posix.cc) exercises both
a descriptor limit and a partial advance.

## Retain a receive slot

Use `bytes_mut::adopt` when a transport grants exclusive access to writable
memory. Use `bytes::adopt` for an already initialized, immutable span.
The example models a single-threaded pool with a slot that becomes reusable
only after the last slice is released.

```cpp
#include <array>
#include <cstddef>
#include <memory>
#include <utility>

import mbytes;

struct slot {
    std::array<std::byte, 64> data{};
    bool available = false;
};

int main() {
    auto lease = std::make_shared<slot>();
    auto buffer = mbytes::bytes_mut::adopt(lease->data, [lease]() noexcept {
        lease->available = true;
    });
    buffer.writable_tail()[0] = std::byte{42};
    if (!buffer.commit(1)) return 1;
    auto message = std::move(buffer).freeze();
    auto send = message.slice(0, 1);
    message = {};
    if (lease->available) return 1;
    send = {};
    return lease->available ? 0 : 1;
}
```

In a real receive, commit the count reported by the transport after it
finishes writing. Release callbacks must be nothrow movable and callable
with no arguments in a `noexcept` context. The last handle may disappear on
another thread. Synchronize the pool or enqueue the return on its owner
thread. An empty region is released immediately.

For a queued send, move the owner into the completion handler. Asio copies
descriptors, while the handler in [send_frame](../examples/interop/folly_asio.cc)
keeps the `IOBuf` chain alive. Its fixed array accepts up to 16 nonempty
body fragments. The example rejects larger batches before sending. To
support larger messages, resume at the cursor returned by
`for_each_chunk_while` after each successful batch.

For registered memory, keep the registration and slot alive until the
transport confirms local reuse is safe. If a peer retains remote access,
the transport must also revoke or otherwise end that access before reusing
the region. See [the design notes](design.md#keep-ownership-at-the-io-boundary)
for the distinction between a view and an owner.
