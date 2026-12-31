# How mbytes handles fragmented data

A transport may deliver a two-byte length in two buffers and put the end of
one message next to the start of another. A parser needs to see a sequence
of bytes. The transport needs to know which allocations it can reuse.
mbytes keeps those questions separate. An owner controls the lifetime of
storage, a cursor records a read position, and a bounded view limits how far
a parser can read.

## Why the cursor exposes a chunk

A single span describes one contiguous region. Making a span for a whole
fragmented message would require a copy. A byte iterator can visit every
byte, but a caller preparing a scatter/gather send would have to recover
which bytes occupy adjacent memory.

The [cursor protocol](../src/protocol.cppm) exposes the contiguous prefix
with `chunk()` and consumes a byte count with `advance(n)`. Empty input
fragments are skipped so an empty chunk always means end of input. A parser
can compare or copy a whole span at once. A partial write can end in the
middle of a span. The same cursor can resume at that byte.

Algorithms state the capabilities they need. C++20 concepts check the
operations and their types. An adapter must also preserve the semantics.

| Capability | What the caller can assume | Where it matters |
| --- | --- | --- |
| `byte_input` | The current prefix stays valid until consumed. Empty input signals the end. | A sink can accept a prefix and resume a short copy. |
| `byte_cursor` | Advancing across chunks succeeds in full or preserves the position. | A parser can skip a field spanning several fragments. |
| `forward_byte_cursor` | Copies traverse the same bytes independently. | `compare`, `take_prefix` and `fill_iov` can work on a copy. |
| `sized_byte_cursor` | `remaining()` is the exact unread byte count. | `read_exact` can check capacity before writing any bytes. |
| `byte_sink` | Only a successful `commit(n)` publishes the first `n` writable bytes. | A short copy can resume at the first uncommitted input byte. |

Size and independent traversal are separate capabilities. For example,
`from_chunks` can copy a forward iterator cheaply even when computing the
total byte count would require visiting the whole sequence. The adapter
leaves the size unknown. A `bytes_view` over the same cursor knows its exact
length because its creator already checked that the prefix fits.

## Match the source's traversal guarantee

An input iterator can refill the same string on every increment. Advancing
it while the caller still holds a span would overwrite the current bytes.
For a single-pass range, `from_chunks` therefore keeps the iterator at the
current descriptor and records an offset. It advances only after consuming
that chunk and then skips empty fragments. A short write never discards
the unread suffix. Moving the input transfers the position.

For a forward range, the adapter can save a position, read ahead and
discard the probe. This requires stable payloads as well as independent
iterators. Only this stronger contract supports rollback for arbitrary
cross-fragment reads. A streaming protocol that needs rollback can copy a
bounded prefix into stable storage at the transport boundary.

## Keep a parser inside one frame

Consider the fragments below. The length is big endian.

```text
[00] [] [03 a] [b c n e x t]
            └─────┘
             body
```

Reading the length consumes two bytes. `take_prefix(input, 3)` saves a copy
of the position at `a` and advances `input` to `n`. The resulting
`bytes_view` holds the saved cursor and a count. It exposes `a` and `bc`,
clipping the last span so even a parser that reads to the end cannot consume
`next`. The caller can keep parsing the rest independently. Both positions
borrow the same storage.

An exact read checks availability before it writes. For an unsized source,
a read that crosses a chunk boundary probes a copy of the cursor first.
This can visit the requested fragments twice. It keeps the destination
unchanged on short input and avoids computing the full length. Advancing
to a fragment boundary can still project the next nonempty chunk to keep
it ready for the next read.

A failed body read does not undo a preceding successful length read. For
whole-frame rollback, [parse on a copy](adapters.md#parse-a-frame-across-descriptors).

## Choose the traversal interface

- `chunks(input)` adapts a forward cursor to a C++20 input range of spans.
  Iteration advances a private copy. A range algorithm counts fragments
  when it counts elements.
- `for_each_chunk_while(input, accept)` drives the loop and returns the
  cursor at the first rejected span. This lets a caller fill a fixed-size
  descriptor array and continue with the next batch over stable storage.
  For a single-pass input, consume accepted spans inside the callback
  before the iterator advances.
- `reader_ref` gives a non-template parser one borrowed read position.
  It stores a cursor pointer and a pointer to operations for that cursor
  type. The constructor takes a live forward cursor so the concrete type
  can implement exact reads. The erased handle cannot promise an independent
  copy, so operations such as `take_prefix` stay on the typed side.

Use a typed cursor where the concrete type is available. Pass a
`reader_ref` when one parser implementation must serve many cursor types.
Each erased operation uses an indirect call. An exact read dispatches once
and runs its fragment loop on the concrete cursor.

## Reserve and publish separately

An encoder may need one contiguous field in a growable output queue.
`prepare(out, minimum)` calls a sink's optional reservation method or
checks the current writable tail. An insufficient window yields an empty
span. A successful reservation can relocate storage, so use only the latest
window and finish writing before another reservation. Publish with
`commit(n)`. For a byte stream, `copy_to` asks for one byte and uses the
whole available window to make progress even with small fixed buffers.

`writer_ref` borrows a sink through two pointers, like `reader_ref` for a
cursor. It forwards reservations as well as tail queries and commits.
Neither handle owns the backing storage. An asynchronous receive must
retain the sink and keep the reservation stable until completion.

## Keep ownership at the I/O boundary

A `bytes_mut` handle grants exclusive access to a region. Its committed
length separates initialized bytes from spare capacity. Splitting creates
disjoint writable regions. Freezing transfers a committed prefix to `bytes`.
Nonempty slices share the allocation, so even a small slice can hold an
entire receive slot. Copying a small long-lived field can free the slot
sooner.

A `buffer_chain` retains one owning handle per segment. Use it to queue data
after a receive callback returns. For immediate parsing, a cursor over the
transport's original descriptors avoids constructing a chain. If an API
requires contiguous storage, `coalesce()` tries to join consecutive slices.
Two independently acquired slots can occupy adjacent addresses but return
to the pool independently. Keeping only the first slot alive would let the
pool overwrite the second. `try_extend` checks both shared ownership identity
and address order. Each owner starts with one contiguous extent, and each
slot has its own control block. If any join fails, coalescing allocates one
destination for the full message. It preserves the chain's segmentation.

The transport decides when hardware or an asynchronous operation has
finished using memory. A cursor, a `bytes_view` and a POSIX `iovec` all
borrow that memory. Keep the owner and any registration alive until the
transport permits reuse. The [adapter guide](adapters.md) covers external
owners, partial writes and completion callbacks.

## Share the lifetime of a region

A `bytes` handle stores a span and an intrusive pointer. `bytes_mut` also
tracks the committed length. The [internal control block](../src/buffer.cppm)
contains one atomic strong count and a final release function. The function
determines how to release the backing allocation or return a slot. External
types keep their native destruction protocol.

A copy or nonempty slice increments the count with relaxed ordering while
a live reference already protects the object. The final decrement uses
acquire-release ordering before running the release function. The caller
still has to synchronize a handoff between threads. Write to disjoint
mutable regions and finish writing before publishing immutable handles.
Borrowed cursors and spans never change the count.

For `bytes::from_static`, a constant-evaluated range supplies the address
and length. Its handle has a null owner. Two distinct static objects can
happen to touch in memory, so two null owners cannot establish a common
extent for `try_extend`. A chain of static fragments can still be read in
place or copied by `coalesce()`.

## Let the allocator keep its own release protocol

Choose the boundary where storage enters the program.

- An existing owner can carry a cache pin, an arena allocation or a receive
  lease. `from_owner` moves it into shared storage before evaluating the
  projection once. This also works for inline payloads whose address changes
  on move. The last slice destroys the owner. For a raw span and a release
  operation, `adopt` arms the callback before allocating its control block.
  If allocation fails, the callback still runs once.
- [Ordinary allocations](../src/buffer.cc) place the control block before
  the payload in a single allocation. With a `std::pmr::memory_resource`,
  the payload starts at the requested alignment and the block follows it.
  This limits internal padding to the alignment of the block even for
  page-aligned payloads. The resource receives the original base, total
  size and alignment on the final release. Pool bookkeeping and chain
  descriptors use their own storage.
- A [pool](../src/pool.cc) consumes one uncommitted `bytes_mut` slab.
  Each slot has a permanent control block and a free-list link. This
  spends metadata for every slot up front and keeps acquisition and
  return allocation-free. To preserve alignment, align the slab and
  choose a slot size that is a multiple of the alignment.

The pool mutex protects the free list and the available count. Taking a
slot sets its count to one and gives it one strong reference to the pool.
The last release moves that reference into a local handle, puts the slot
back on the free list, unlocks the mutex and then drops the handle. Idle
slots hold no reference to the pool. A thread can acquire the slot again
as soon as the lock is released, so the returning thread finishes all
access to the slot before unlocking.

## Module boundaries and name lookup

A parser over borrowed data only needs the cursor protocol. The owning
buffers can also be used independently of the parser. The
[primary interface](../src/mbytes.cppm) re-exports four partitions so
consumers can use both through `import mbytes;`.

| Partition | Responsibility | Direct partition imports |
| --- | --- | --- |
| [`:span`](../src/span.cppm) | Byte spans and contiguous ranges | None |
| [`:protocol`](../src/protocol.cppm) | Cursor and sink concepts, adapters and algorithms | `:span` |
| [`:buffer`](../src/buffer.cppm) | Ownership, mutable and immutable buffers, pool API | `:span` |
| [`:chain`](../src/chain.cppm) | Buffer chains and cursors over owned storage | `:span`, `:buffer`, `:protocol` |

Each implementation partition imports the declarations it uses. For
example, [the pool](../src/pool.cc) imports `:buffer`. Editing a parser
algorithm leaves the pool's compile inputs unchanged.

Public declarations carry `export` inside `namespace mbytes`. Importers
can use the cursor returned by `from_chunks` through `auto` even though
its concrete type name is internal. Keeping that type in `mbytes` lets
argument-dependent lookup find `read_be` and `take_prefix`. When calling
these algorithms on a transport's own cursor, qualify them with `mbytes::`.
The cursor's associated namespaces depend on its type.

Each unit that uses standard library names imports `std` privately.
[The POSIX module](../src/posix.cppm) includes `<sys/uio.h>` in its global
module fragment and re-exports `mbytes` alongside the send adapter.
[Third-party examples](../examples/interop/README.md) import the public
module from ordinary translation units so the application's choice of
transport stays outside the library.
