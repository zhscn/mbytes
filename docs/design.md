# Architecture and Design Notes

## Byte access and storage

A two-byte frame length can straddle two packets. If a parser accepts
only a contiguous span, each caller has to assemble the field before
parsing it. With a common cursor interface, `read_be` handles both the
contiguous and split cases while the transport keeps its original buffers.

**Codecs depend on access guarantees.** Choose the simplest
[concept](adapters.md#protocol-concepts-and-semantic-contracts) that
supports the operation. A streaming copy can consume a `byte_input` one
chunk at a time. A parser can try decoding a frame on a copy of a
`forward_byte_cursor` and update the original position only on success.
An encoder uses a `byte_sink` to obtain writable space and publish the
bytes it initialized.

**Storage implementations own the memory policy.** The built-in
`bytes`, `bytes_mut`, and `buffer_chain` provide shared slices, exclusive
writable storage, and a growable sequence of segments. A transport can
implement the same access contracts over its own buffers and keep control
of allocation, reuse, and the lifetime of outstanding I/O.

### Where an operation belongs

An operation belongs in the generic algorithms when its behavior can be
specified using the access contracts alone. For example, `copy_to` can
copy from any `byte_input` into any `byte_sink` and advance the input by
the number of bytes the sink accepted. Attaching an existing payload
requires an ownership decision. An encoder that knows its destination
is a `buffer_chain` can call `append(bytes)` to share the payload.

The same distinction guides optimization. Every cursor exposes a
contiguous chunk, so `read_exact` can use a single copy when the field
fits. The `buffer_chain` implementation knows when it can extend its last
segment or reuse descriptor slots after a split. The transport decides
how to batch I/O and when to recycle a receive buffer.

The [Folly and Asio example](../examples/interop/folly_asio.cc) keeps
these responsibilities separate. `from_chunks` exposes a Folly `IOBuf`
chain to the parser. The Asio completion handler holds the owner until
the send finishes. On receive, a sink adapter maps `prepare` and `commit`
to `IOBufQueue::preallocate` and `IOBufQueue::postallocate`, so Asio
writes directly into the queue.

---

## 1. Chunk-Oriented Traversal (`src/protocol.cppm`)

### Why Cursors Expose Spans Instead of Byte Iterators

A single `std::span<const std::byte>` cannot represent discontiguous fragments
without copying. Conversely, a byte-by-byte iterator hides contiguity: bulk
operations degrade from `memcpy` / `memcmp` loops, and scatter-gather callers
(`writev`, Asio buffer sequences) lose the contiguous extents they need.

In [`src/protocol.cppm`](../src/protocol.cppm), a cursor exposes its current
contiguous prefix via `chunk() -> byte_span` and consumes bytes via
`advance(n) -> bool` (or single-chunk `consume(n)` for `byte_input`):

- **Unambiguous EOF**: Adapters skip empty fragments on construction and after
  advancing, so `chunk().empty()` always signals end of input.
- **Byte-accurate resumption**: Partial copies or short `writev` sends can stop
  in the middle of a fragment; advancing by the exact byte count leaves the
  remaining subspan ready for the next call.

### Orthogonal Input Capabilities

`mbytes` separates single-pass streaming, multi-pass rollback, and O(1) total
length queries into independent concepts so adapters never pay for guarantees
their source cannot cheaply provide:

- **Forward ranges (`chunk_cursor`)**: When `from_chunks` wraps a
  `std::ranges::forward_range`, `chunk_cursor` projects and caches the current
  non-empty `byte_span` *before* incrementing its iterator (supporting iterators
  that store the current descriptor inside the iterator object itself). A small
  `copyable_box` stores `std::copyable` projections directly with
  `[[no_unique_address]]` (zero extra size) and wraps copy-constructible
  projections that delete `operator=` (such as capturing lambdas) in
  `std::optional` emplacement so the cursor still satisfies `std::copyable`.
  Copying the cursor is O(1) and does not scan remaining fragments to precompute
  total byte length, so `chunk_cursor` models `forward_byte_cursor` without
  `sized_byte_cursor`.
- **Single-pass ranges (`input_chunks`)**: An `input_iterator` (such as
  `std::views::istream`) may overwrite its internal buffer on `++it`.
  `input_chunks` is move-only, keeps its iterator parked on the current element
  with an intra-chunk `offset_`, and increments the iterator only when the last
  byte of that chunk is consumed.
- **Bounded frame views (`bytes_view<C>`)**: `take_prefix(input, n)` saves a
  copy of a `forward_byte_cursor`, advances `input` by `n` bytes, and wraps the
  saved position in `bytes_view<C>` with `left_ = n`:

  ```text
  Fragments:  [00]  []  [03  a]  [b  c  n  e  x  t]
                             └───────┘  ▲
                            bytes_view  input (next frame)
  ```

  `bytes_view::chunk()` clips the underlying span to `min(left_, part.size())`,
  preventing sub-parsers from reading into `"next"`. Because `take_prefix` has
  already verified that `n` bytes exist, `bytes_view<C>` satisfies
  `sized_byte_cursor` (`remaining() == left_`) even when `C` itself is unsized.

### Exact reads across chunks

A short read must leave both the cursor and the destination unchanged.
When the requested bytes fit in the current chunk, `read_exact` copies
them directly and advances the cursor once. For a field spanning chunks,
it checks availability with `can_advance` before calling `read_at_most`.

A sized cursor reports the total number of remaining bytes in constant
time. For an unsized forward cursor, `can_advance` checks the current
chunk first. If the chunk is too short, it advances a copy of the cursor
only as far as the requested prefix.

Integer readers use `read_exact` to copy into a local integer, so the
input can start at an unaligned address. Integer writers pass the encoded
value to `write_exact` for a single commit. On little- and big-endian
hosts, the compiler determines whether to reverse the bytes from the
host and wire byte orders.

### Two-Pointer Type Erasure (`reader_ref` and `writer_ref`)

Templating small helpers gives full inlining, while large protocol parsers and
encoders often benefit from non-template translation-unit boundaries.
`reader_ref` and `writer_ref` erase concrete cursor and sink types without heap
allocation or virtual base classes:

- Each handle stores `{ void* state_; const operations* ops_; }`, where `ops_`
  points to a `static constexpr` function-pointer table instantiated for the
  concrete type.
- `reader_ref::read_exact` dispatches through `ops_->read` once and runs the
  chunk-copy loop directly on the concrete `forward_byte_cursor`.
- Both handles are move-only and borrow an lvalue. Because `reader_ref` aliases
  one caller-owned cursor instance, it cannot synthesize independent cursor
  copies—operations like `take_prefix` remain on typed `forward_byte_cursor`
  values at the framing boundary.

Similarly, on the write side, `mbytes::prepare(sink, minimum)` dispatches at
compile time to `sink.prepare(minimum)` if present (allowing growable queues to
reserve a contiguous field) and otherwise checks `sink.writable_tail()`. Atomic
field writers (`write_exact`, `write_be<T>`, `write_le<T>`) reserve their full
width through `prepare` before committing, whereas `copy_to` requests
`prepare(output, 1)` per iteration so even small fixed-window sinks make full
progress.

---

## 2. Intrusive Ownership and Memory Layouts (`src/buffer.cppm`, `src/buffer.cc`)

### Compact Handle Footprints and Reference Counting

Owning handles keep their hot data inline and share a minimal two-word
[`control_block`](../src/buffer.cppm):

- `bytes` (3 words): `byte_span view_` + `owner_ref owner_`.
- `bytes_mut` (4 words): `mutable_byte_span space_` + `std::size_t size_` +
  `owner_ref owner_`.
- `control_block` (2 words): `std::atomic<std::size_t> refs` +
  `void (*dispose)(control_block*) noexcept`.

Using an explicit `dispose` function pointer instead of virtual functions or
`std::shared_ptr` eliminates vtable pointers and unused weak-reference counts
while letting heap buffers, PMR buffers and external C++ owners
each define their own teardown routine:

- **Copying / slicing**: Non-empty copies and slices increment `refs` with
  `std::memory_order_relaxed` (a live reference is already held by the copying
  thread; overflow at `SIZE_MAX` aborts).
- **Destruction**: Dropping an `owner_ref` decrements `refs` with
  `std::memory_order_acq_rel`, ensuring all prior reads and writes across
  threads happen-before `dispose(block)` runs on the final release.
- **Zero-allocation cases**: Empty slices and `bytes::from_static` (validated at
  compile time via a `consteval` `static_region` constructor that rejects
  pointers into automatic storage) carry `block_ == nullptr` and perform no
  atomic operations.

### Preserving Ownership Across a C ABI

If a foreign caller returns a slice through `bytes::adopt` on every trip,
each call allocates a control block and wraps the previous release callback.
Even adjacent slices can end up with different owners, so `try_extend` can
no longer identify them as parts of one allocation.

The [C tokens](../include/mbytes/ffi.h) carry the original control block
pointer in an opaque `owner` field. `into_raw()` detaches the reference from
the C++ handle and writes the current range into the token. `from_raw()`
consumes the token and places that reference back in an `owner_ref`. Moving
a live range between representations touches neither the payload nor the
reference count. The C fields define the ABI independently of the C++ span
layout.

For example, a C++ parser can keep the header of a packet and send
the body to a foreign worker. The following counts assume a single allocation
with no other references.

| Operation | Live references to the allocation |
| --- | --- |
| Freeze the packet and split off its header | 2 — header and body |
| Transfer the body with `into_raw()` | 2 — header and body token |
| Clone the body token for a second reader | 3 — header and two tokens |
| Drop the second reader and restore the body with `from_raw()` | 2 — header and body |
| Extend the header with the adjacent body | 2 — extended header and body |
| Destroy both handles | 0 — the disposer runs |

The same control block can also back disjoint writable regions after
`bytes_mut::split_off`. Each writable token transfers exclusive access to
its own region. Only freezing the initialized prefix makes it available
for immutable cloning. See the [C ABI guide](adapters.md#9-transfer-ownership-across-a-c-abi)
for the handoff and cleanup rules.

### Three Backing Storage Layouts

[`src/buffer.cc`](../src/buffer.cc) and [`src/buffer.cppm`](../src/buffer.cppm)
choose the control-block layout to match the allocator:

```text
1. Default heap: bytes_mut::allocate(capacity)
   ┌───────────────┬──────────────────────┬──────────────────────────┐
   │ control_block │ pad to max_align_t   │ payload (capacity bytes) │
   └───────────────┴──────────────────────┴──────────────────────────┘
   ▲ single ::operator new

2. PMR allocator: bytes_mut::allocate(capacity, resource, alignment)
   ┌──────────────────────────────────────┬─────────┬────────────────┐
   │ payload (aligned to >= alignment)    │ padding │ resource_block │
   └──────────────────────────────────────┴─────────┴────────────────┘
   ▲ single resource.allocate(total, align)

3. External owner / callback: from_owner(owner, project) & adopt(span, release)
   ┌───────────────────────────────┐        ┌────────────────────────┐
   │ owner_block<T> (heap)         │ ─────▶ │ external payload       │
   │ control_block + stored T      │        └────────────────────────┘
   └───────────────────────────────┘
```

1. **Default heap**: Places `control_block` at the base address so `dispose` can
   destroy and `::operator delete(block)` directly.
2. **PMR (`resource_block`)**: Places the payload *first* at
   `max(alignment, alignof(resource_block))` and puts `resource_block` *after*
   the payload. When a caller requests page alignment (e.g., `alignment = 4096`),
   putting the header first would waste nearly an entire page of padding;
   putting the header last limits internal padding to at most
   `alignof(resource_block) - 1` bytes. `resource_block` records `(resource,
   base, total, alignment)` so `resource.deallocate` receives the exact values
   returned at allocation time.
3. **External owners (`owner_block<T>`)**:
   - `from_owner` moves `T` into `owner_block<T>::value` (`[[no_unique_address]]`)
     *before* invoking `project(block->value)`, guaranteeing stability even if
     `T` stores inline bytes (such as `std::array`) whose address changes when
     moved.
   - `adopt` wraps the raw pointer and `release` callback in a local
     `std::unique_ptr` deleter *before* calling `new owner_block`, guaranteeing
     that `release()` still runs once if `new` throws `std::bad_alloc`.

---

## 3. Growing a Chain During Encoding

An encoder often writes a few fields, attaches a large payload and then
writes a trailer. Allocating a block per field wastes space. Appending the
trailer directly to the payload would require write access to storage
that another reader may own.

`buffer_chain` tracks the logical sequence of immutable `bytes` separately
from the unused suffix of its current write block. In this example the
header and trailer occupy adjacent ranges of block A. The chain keeps the
payload in its original block B.

```text
Block A     [ header | trailer | writable suffix ]
Block B     [ payload ]
Wire order  [ A:header ] [ B:payload ] [ A:trailer ]
```

### Reserve space before publishing a field

`prepare(minimum)` reserves both a contiguous window and any descriptor
needed to publish it. It first tries the current block. New blocks start
at 512 bytes and normally double up to 128 KiB. A larger contiguous
request gets at least its requested size. Streaming copies use
`prepare(1)` to fill the remaining space before growing. Existing payloads
stay at their original addresses.

`commit(n)` extends the last descriptor only when it shares the write
block and ends at the start of the window. The chain caches this condition
and checks it again after attaching or replacing segments. Taking a prefix
leaves the last segment's end unchanged. Successive commits update the
descriptor length and total size immediately while preserving the lengths
of previously copied handles.
Consecutive fields in the same segment incur no per-field reference count
updates. After an external attachment, the next write starts a new segment
in the reserved descriptor. The write window releases its reference when
the block fills, so a split can transfer the last owner of a full block.

### Splitting and allocation policy

A partial `split_to(n)` keeps the writable suffix in the source. Taking all
non-empty content moves the entire chain, including its write window.
Splitting off zero bytes leaves the source unchanged. Both results use the
same memory resource for future payload allocations. The descriptor vector
uses its own standard allocator. An explicit `coalesce(resource)` selects
the destination of that copy alone.

---

## 4. Buffer Chains and Safe Zero-Copy Coalescing (`src/chain.cppm`, `src/chain.cc`)

`buffer_chain` queues non-empty `bytes` handles without copying payloads:

- **Small-buffer optimization**: Up to 4 `bytes` descriptors live inline in
  `std::array<bytes, 4> local_`. Appending or prepending a 5th segment promotes
  descriptors to `std::vector<bytes> heap_`. Empty `bytes` handles are ignored
  on insertion so every segment in `segments()` is guaranteed non-empty.
- **Strong split safety**: `buffer_chain::split_to(n)` reserves descriptor
  storage in the returned prefix chain *before* moving whole segments or
  splitting the boundary segment in the source chain.

### Moving or sharing a sequence of segments

Repeatedly shifting the unread suffix on each split would make draining a
queue of single-segment frames quadratic. A split moves only the extracted
descriptors and advances the index of the first live slot. The live range
remains contiguous. When an append runs out of slots, the vector compacts
if the consumed prefix is at least as large as the live range. Otherwise
it can grow at the back. Inline storage can compact on any such append
because it holds at most four descriptors.

Inserting a chain reserves room for all incoming descriptors in one step.
Prepending reuses vacant leading slots when the whole prefix fits. Otherwise
it opens a gap at the front and fills it in source order.
If the length check or allocation fails, both chains retain their original
segments. Moving a heap-backed sequence into an empty destination can transfer
the descriptor vector directly.

An lvalue source keeps its descriptors and shares their immutable ranges.
A non-empty rvalue source transfers the descriptors and releases its unused
write window. This lets the destination reuse its own write block for a
trailer and prevents the emptied source from pinning the transferred data.
Each chain keeps its selected resource for future allocations.

### Why `try_extend` Checks Control-Block Identity

`left.try_extend(right)` and `chain.coalesce()` merge adjacent slices without
copying when possible, but virtual address adjacency (`left.data() + left.size()
== right.data()`) is **not** sufficient on its own:

- Two distinct `static` objects (`bytes::from_static`) can be placed next to
  each other by the linker.
- Two separately `adopt`ed spans can cover adjacent halves of an external array
  with independent release callbacks.

If `left.try_extend(right)` accepted adjacent ranges with separate owners,
dropping `right` could release the second half while `left` still reads it.
Checking `owner_.get() != nullptr && owner_.get() ==
suffix.owner_.get()` alongside pointer adjacency proves that both slices share
the exact same control block and lifetime domain. When any pair in a
`buffer_chain` fails `try_extend`, `coalesce()` allocates one fresh buffer and
copies all segments into it.

---

## 5. C++20 Module Architecture (`src/*.cppm`, `src/*.cc`)

The primary module [`src/mbytes.cppm`](../src/mbytes.cppm) re-exports four
interface partitions so consumers simply write `import mbytes;`, while internal
implementation units import only the partitions they depend on:

| Unit | Kind | Responsibility | Direct Module Imports |
| --- | --- | --- | --- |
| [`src/span.cppm`](../src/span.cppm) | Interface (`mbytes:span`) | `byte_span`, `mutable_byte_span`, `byte_range`, `as_byte_span` | `std` |
| [`src/protocol.cppm`](../src/protocol.cppm) | Interface (`mbytes:protocol`) | Cursor/sink concepts, `from_chunks`, `bytes_view`, `reader_ref`, `writer_ref`, algorithms | `std`, `:span` |
| [`src/buffer.cppm`](../src/buffer.cppm) | Interface (`mbytes:buffer`) | `bytes`, `bytes_mut`, intrusive control blocks | `std`, `:span` |
| [`src/chain.cppm`](../src/chain.cppm) | Interface (`mbytes:chain`) | `buffer_chain`, `cursor`, `make_cursor` | `std`, `:span`, `:buffer`, `:protocol` |
| [`src/buffer.cc`](../src/buffer.cc) | Impl (`mbytes:buffer.impl`) | Allocation layouts, slicing, splitting, freezing | `std`, `:span`, `:buffer` |
| [`src/chain.cc`](../src/chain.cc) | Impl (`mbytes:chain.impl`) | Chain growth, splitting, coalescing, `cursor` stepping | `std`, `:span`, `:buffer`, `:protocol`, `:chain` |
| [`src/posix.cppm`](../src/posix.cppm) | Interface (`mbytes.posix`) | Re-exports `mbytes`; provides `iov_batch` and `fill_iov` (`<sys/uio.h>` in GMF) | `std`, `mbytes` |

### Rebuild Isolation and Name Lookup (ADL)

- **Narrow rebuilds**: Because `buffer.cc` does not import
  `:protocol` or `:chain`, modifying parser templates in `src/protocol.cppm`
  does not recompile the buffer implementation unit.
- **Private `import std;`**: Every unit imports `std` privately rather than
  `export import std;`, keeping standard library exports decoupled from
  `mbytes`.
- **Internal adapter types and ADL**: Only public API declarations carry
  `export` inside `namespace mbytes`. Helper cursor types such as `chunk_cursor`
  and `input_chunks` remain unexported (callers bind them with `auto`), yet
  residing in `namespace mbytes` allows unqualified argument-dependent lookup
  (`read_be<std::uint16_t>(input)`, `take_prefix(input, n)`) to find `mbytes`
  algorithms automatically. Custom cursors defined in a consumer's own namespace
  should qualify calls with `mbytes::`.
