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
| `byte_cursor` | The current chunk stays valid while the source is stable. Advancing past the end fails and preserves the position. | `copy_to` can consume a single position as the sink accepts data. |
| `forward_byte_cursor` | Copies traverse the same bytes independently. | `compare`, `take_prefix` and `fill_iov` can work on a copy. |
| `sized_byte_cursor` | `remaining()` is the exact unread byte count. | `read_exact` can check capacity before writing any bytes. |
| `byte_sink` | Only a successful `commit(n)` publishes the first `n` writable bytes. | A short copy can resume at the first uncommitted input byte. |

Size and independent traversal are separate capabilities. For example,
`from_chunks` can copy a forward iterator cheaply even when computing the
total byte count would require visiting the whole sequence. The adapter
leaves the size unknown. A `bytes_view` over the same cursor knows its exact
length because its creator already checked that the prefix fits.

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
  descriptor array and continue with the next batch.
- `reader_ref` gives a non-template parser one borrowed read position.
  It stores a cursor pointer and a pointer to operations for that cursor
  type. The constructor takes a live forward cursor so the concrete type
  can implement exact reads. The erased handle cannot promise an independent
  copy, so operations such as `take_prefix` stay on the typed side.

Use a typed cursor where the concrete type is available. Pass a
`reader_ref` when one parser implementation must serve many cursor types.
Each erased operation uses an indirect call. An exact read dispatches once
and runs its fragment loop on the concrete cursor.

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
requires contiguous storage, `coalesce()` shares the single segment or
copies multiple segments into one allocation.

The transport decides when hardware or an asynchronous operation has
finished using memory. A cursor, a `bytes_view` and a POSIX `iovec` all
borrow that memory. Keep the owner and any registration alive until the
transport permits reuse. The [adapter guide](adapters.md) covers external
owners, partial writes and completion callbacks.

The primary module re-exports the protocol partition. `import mbytes;`
provides the algorithms and owning buffers together. `import mbytes.posix;`
adds the platform-specific send adapter. [Third-party examples](../examples/interop/README.md)
import the public module from ordinary translation units so the application's
choice of transport stays outside the library.
