# Third-Party Interop Examples

Each program in this directory is a standalone C++20 executable demonstrating
how `mbytes` connects to an external networking or storage library without
modifying either side.

The root CMake and Buck2 builds intentionally skip this directory so `mbytes`
itself stays dependency-free. Configure `examples/interop` separately with
`-DMBYTES_EXAMPLE=<name>` to build and test one integration at a time—only the
selected example's dependencies are required.

| Example (`MBYTES_EXAMPLE`) | External Libraries | `mbytes` Mechanisms Exercised |
| --- | --- | --- |
| [`folly_asio`](folly_asio.cc) | Folly `IOBuf` / `IOBufQueue`, standalone Asio | `from_chunks` descriptor projection, `take_prefix`, `for_each_chunk_while` scatter-gather batching, `byte_sink::prepare` (`preallocate`/`postallocate`), `writer_ref` |
| [`scylla`](scylla.cc) | ScyllaDB `fragmented_temporary_buffer`, Seastar headers | Custom `sized_byte_cursor` wrapper over `FragmentedView`, `take_prefix`, `compare` |
| [`rocksdb_cord`](rocksdb_cord.cc) | RocksDB `PinnableSlice`, Abseil `Cord` / `CordBuffer` | `bytes::from_owner` cache pin retention, `reader_ref`/`writer_ref` streaming into `CordBuffer`, single-pass `byte_input` over `Cord::Chunks()` |
| [`hf3fs`](hf3fs.cc) | 3FS `DownwardBytes`, jemalloc arena, Folly logging | `bytes::from_owner` over backward-grown arena storage, zero-copy `slice`, deterministic arena release |

See the [adapter guide](../../docs/adapters.md) for the lifetime and traversal
contracts behind these patterns.

---

## Prerequisites and Common Setup

- Linux with **CMake 4.5+**, **Ninja 1.11+**, and a
  [C++20 toolchain supporting `import std;`](../../README.md#requirements).
- These builds use the system `libstdc++` (and its module manifest) so the test
  binaries ABI-match distribution packages such as RocksDB, Abseil, `fmt`, and
  `glog`.
- Run all commands below from the **repository root**. Set `deps` to the parent
  directory holding your local source checkouts, and specify a matching C/C++
  compiler pair (Folly probes both C and C++ during configuration):

```sh
deps="$HOME/project"

# Clang (using system libstdc++):
cc=/usr/bin/clang
cxx=/usr/bin/clang++

# Or GCC:
# cc=/usr/bin/gcc
# cxx=/usr/bin/g++
```

The build directory names below include `${cc##*/}` so Clang and GCC module
artifacts stay isolated. Every example exits with status `0` on success.

---

## 1. Folly `IOBuf` and Standalone Asio (`folly_asio`)

[folly_asio.cc](folly_asio.cc) parses a length-prefixed frame whose two-byte
header crosses an `IOBuf` boundary, sends only the 5-byte frame body (`abcde`)
over a local UNIX stream socket pair while leaving trailing next-frame bytes
unsent, and receives into a `folly::IOBufQueue` via `writer_ref::prepare(5)` and
`commit(n)`.

### Dependencies

- [Folly source checkout](https://github.com/facebook/folly/tree/b9995eebe4c8c863a892e3b74bc6f5252466fbe6)
  providing `Folly::folly_io_iobuf`, plus its
  [local build dependencies](https://github.com/facebook/folly/blob/b9995eebe4c8c863a892e3b74bc6f5252466fbe6/README.md#build-notes)
  (`fmt`, `glog`, `gflags`, `libevent`, OpenSSL). `FetchContent` downloads are
  disabled (`FETCHCONTENT_FULLY_DISCONNECTED=ON`); set `CMAKE_PREFIX_PATH` if
  dependencies live outside system paths.
- [Standalone Asio headers](https://github.com/chriskohlhoff/asio/tree/asio-1-38-2)
  (`ASIO_INCLUDE_DIR` must contain `asio/io_context.hpp`).

### Build and Test

```sh
build="build/interop/folly-${cc##*/}"
cmake -S examples/interop -B "$build" -G Ninja \
    -DMBYTES_EXAMPLE=folly_asio \
    -DCMAKE_C_COMPILER="$cc" \
    -DCMAKE_CXX_COMPILER="$cxx" \
    -DFOLLY_SOURCE_DIR="$deps/folly" \
    -DASIO_INCLUDE_DIR="$deps/asio/include"
cmake --build "$build" --target folly_asio -j 4
ctest --test-dir "$build" --output-on-failure
```

> **Note:** If Folly fails an architecture check during configuration, verify
> `CMAKE_C_COMPILER` and `CMAKE_CXX_COMPILER` in `CMakeCache.txt` (and inspect
> `CMakeFiles/CMakeConfigureLog.yaml`). Mismatched C and C++ compilers can pass
> Clang-only flags to GCC; fix the pair and reconfigure with `--fresh`.

---

## 2. ScyllaDB `FragmentedView` (`scylla`)

[scylla.cc](scylla.cc) constructs a `fragmented_temporary_buffer` containing
interleaved empty and non-empty `seastar::temporary_buffer<char>` fragments,
wraps its view in `scylla_cursor`, extracts the 3-byte prefix `abc` from `abcd`,
and verifies that 1 unread byte remains.

### Dependencies

- [ScyllaDB source checkout](https://github.com/scylladb/scylladb/tree/b8cf075019ad0f3829319cb7ba99237efbc52a4e)
  containing `utils/fragmented_temporary_buffer.hh`.
- Configured [Seastar build tree](https://github.com/scylladb/seastar/tree/78f64e2317b19c7e34ba61f5e8ea85f083eca1da)
  providing generated headers and `seastar.pc`, plus `pkg-config` and
  development headers for `fmt`, Boost, and xxHash.

### Build and Test

```sh
export PKG_CONFIG_PATH="$deps/seastar/build${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --modversion seastar

build="build/interop/scylla-${cc##*/}"
cmake -S examples/interop -B "$build" -G Ninja \
    -DMBYTES_EXAMPLE=scylla \
    -DCMAKE_CXX_COMPILER="$cxx" \
    -DSCYLLA_SOURCE_DIR="$deps/scylladb"
cmake --build "$build" --target scylla -j 4
ctest --test-dir "$build" --output-on-failure
```

> **Note:** This example exercises the header-only view in a plain process using
> Seastar's include paths and `-D` flags while garbage-collecting unused Seastar
> I/O symbols (`--gc-sections`). Applications running actual Seastar futures
> must link the full Seastar library and runtime flags.

---

## 3. RocksDB `PinnableSlice` and Abseil `Cord` (`rocksdb_cord`)

[rocksdb_cord.cc](rocksdb_cord.cc) wraps a `rocksdb::PinnableSlice` (with a
custom cache-release hook) via `bytes::from_owner`, slices off a 7-byte header
while verifying the cache entry stays pinned, copies the 64 KiB payload into
successive `absl::CordBuffer` chunks through `reader_ref` and `writer_ref`,
streams `Cord::Chunks()` back as a single-pass `byte_input`, and confirms the
pin is released exactly once when the final slice drops.

### Dependencies

- `pkg-config` packages for `rocksdb` (tested with RocksDB 11.1 `PinnableSlice`)
  and `absl_cord` (tested with Abseil 20260526 `CordBuffer` and C++20
  range-compatible `Cord::Chunks()`).

### Build and Test

```sh
pkg-config --modversion rocksdb absl_cord

build="build/interop/rocksdb_cord-${cc##*/}"
cmake -S examples/interop -B "$build" -G Ninja \
    -DMBYTES_EXAMPLE=rocksdb_cord \
    -DCMAKE_CXX_COMPILER="$cxx"
cmake --build "$build" --target rocksdb_cord -j 4
ctest --test-dir "$build" --output-on-failure
```

---

## 4. 3FS `DownwardBytes` and jemalloc Arena (`hf3fs`)

[hf3fs.cc](hf3fs.cc) creates a dedicated jemalloc arena, builds a message
backwards (payload first, then header) in `hf3fs::DownwardBytes`, transfers
ownership into `bytes::from_owner` projecting the occupied suffix, drops the
original packet handle while keeping a body slice alive, and verifies that the
allocation returns to jemalloc cleanly before destroying the arena.

### Dependencies

- [3FS source checkout](https://github.com/deepseek-ai/3FS/tree/660f87dc04147f917dbcef58a751c99190271ff4)
  with `src/common/utils/DownwardBytes.h`.
- The Folly checkout and dependencies from [Section 1](#1-folly-iobuf-and-standalone-asio-folly_asio)
  (for `Folly::folly_logging_logging`).
- `pkg-config` installation of `jemalloc` with arena management (`mallctl`).

### Build and Test

```sh
build="build/interop/hf3fs-${cc##*/}"
cmake -S examples/interop -B "$build" -G Ninja \
    -DMBYTES_EXAMPLE=hf3fs \
    -DCMAKE_C_COMPILER="$cc" \
    -DCMAKE_CXX_COMPILER="$cxx" \
    -DFOLLY_SOURCE_DIR="$deps/folly" \
    -DHF3FS_SOURCE_DIR="$deps/3FS"
cmake --build "$build" --target hf3fs -j 4
ctest --test-dir "$build" --output-on-failure
```
