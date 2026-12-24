# mbytes

Use `import mbytes;` to share immutable C++20 byte ranges, receive into disjoint
writable ranges, and parse segmented messages. The core depends on the C++
standard library. On POSIX systems, `import mbytes.posix;` also exposes a
send-side `iovec` adapter and re-exports the core.

A receiver can parse a length prefix and forward the original segments to
`writev`. This example prepares the descriptors. The frame must stay alive
through the write.

```cpp
#include <array>
#include <cstdint>
#include <sys/uio.h>
#include <utility>
#include <vector>

import mbytes.posix;

int main() {
    std::vector<unsigned char> packet{0, 3, 'a', 'b', 'c'};
    auto payload = mbytes::bytes::from_owner(std::move(packet));
    auto header = payload.split_to(2);
    auto length = mbytes::cursor(header).read_be<std::uint16_t>();
    if (!length || *length != payload.size()) return 1;

    mbytes::buffer_chain frame;
    frame.append(std::move(header));
    frame.append(std::move(payload));
    std::array<iovec, 2> vec{};
    auto batch = mbytes::fill_iov(mbytes::cursor(frame), vec);
    return batch.count == 2 && batch.size == 5 ? 0 : 1;
}
```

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

For externally managed memory, pass a span and a no-argument `noexcept`
release callback to `bytes::adopt` or `bytes_mut::adopt`. The callback must
be nothrow movable. It runs once on the thread that releases the last handle,
immediately for an empty region, or during cleanup if control-block allocation
fails. Capture everything needed to return the memory to its owner.

Slices use the aliasing constructor of `std::shared_ptr`. A nonempty slice keeps
the original allocation alive and requires no new control block. An empty slice
retains nothing. To keep a short header for a long time, consider copying it so
the receiver can reuse its slot.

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

A `buffer_pool(slots, slot_size)` requires two positive dimensions.
`try_acquire()` returns an empty optional on exhaustion. Each acquisition
allocates a shared control block and keeps the pool state alive. The final
reference to any part of a slot returns that slot to the pool. Other slots
can be reused independently.

For asynchronous I/O, the operation must retain the handles until the transport
guarantees local reuse. Cancelling a waiter can leave the device active.
Keep memory registrations, remote access permissions and completion tracking
in the transport. The [receive example](examples/receive.cc) models two
sends holding references to the same payload.

## Parse and send

Chain operations move or share descriptors. `split_to(n)` can split a segment
at the boundary. `coalesce()` shares a single segment and copies a multi-segment
message into one allocation. Prepending or removing leading segments can move
the remaining descriptors.

Keep a cursor's input alive and unchanged while reading. `read_be<T>()` and
`read_le<T>()` return an optional unsigned integer. `advance(n)` and
`read_exact(out)` return a boolean. Insufficient input leaves the position and
destination unchanged. The destination must be disjoint from the input.
Validate untrusted lengths before calling slice, split or prefix operations.
Out-of-range arguments throw `std::out_of_range` in exception-enabled builds
and abort when exceptions are disabled.

`fill_iov(cursor, descriptors)` fills as many whole remaining segments as fit
and reports both descriptor count and byte count. It leaves the caller's cursor
unchanged. After a successful `writev`, advance by the actual number of bytes
written, then refill for the next call. Keep the source stable and use the
descriptors only for output.

## Build with CMake

Use CMake 3.30 or newer, Ninja with module scanning, and a matching module-capable
compiler and standard library. Clang needs a matching `clang-scan-deps`.

```sh
cmake -S . -B build/clang -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_CXX_FLAGS=-stdlib=libc++
cmake -S . -B build/gcc -G Ninja -DCMAKE_CXX_COMPILER=g++
for dir in build/clang build/gcc; do
    cmake --build "$dir"
    ctest --test-dir "$dir" --output-on-failure
done
```

Consumers can use `add_subdirectory(path/to/mbytes)` and link to
`mbytes::mbytes` or `mbytes::posix`. Examples and tests build only when
mbytes is the top-level project.

## Build with Buck2

The workspace bundles [rules_cppm](https://github.com/zhscn/rules_cppm) and
uses DotSlash to run the pinned Buck2 release. Set the toolchain roots in
the ignored `.buckconfig.local` when necessary.

```ini
[rules_cppm]
llvm_prefix = /opt/llvm
gcc_prefix = /usr
```

```sh
./buck2 test //... -c mbytes.compiler=clang
./buck2 test //... -c mbytes.compiler=gcc
./buck2 run //examples:receive -m release
```

Depend on `//:mbytes` or `//:posix` from a module-aware target in this
workspace. Use the same compiler and runtime configuration throughout the graph.
