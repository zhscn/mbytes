# Third-Party Interop Examples

These standalone C++20 programs use the same read and write contracts
with different owners. Choose an example by the integration problem you
need to solve. Configure `examples/interop` separately with
`-DMBYTES_EXAMPLE=<name>`. The core library builds independently of
these third-party dependencies.

| Example (`MBYTES_EXAMPLE`) | What the library supplies | What the adapter does |
| --- | --- | --- |
| [`folly_asio`](folly_asio.cc) | Folly `IOBuf` and `IOBufQueue`, standalone Asio | Borrow fragments with `from_chunks`, keep the owner through send completion and receive into the queue through a `byte_sink`. |
| [`scylla`](scylla.cc) | ScyllaDB `fragmented_temporary_buffer`, Seastar headers | Wrap a native view as a copyable cursor with a known length. |
| [`rocksdb_cord`](rocksdb_cord.cc) | RocksDB `PinnableSlice`, Abseil `Cord` and `CordBuffer` | Hold a cache pin across slices and copy data through fixed windows and a single-pass input. |
| [`hf3fs`](hf3fs.cc) | 3FS `DownwardBytes`, jemalloc arena, Folly logging | Move the owner into `bytes` and expose only its initialized suffix. |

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

The example requires the whole body to fit in one array of 16 send
descriptors. For larger batches or partial completions, follow the
[cursor resumption rules](../../docs/adapters.md#asynchronous-sends-and-registered-memory).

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
- [Seastar sources](https://github.com/scylladb/seastar/tree/78f64e2317b19c7e34ba61f5e8ea85f083eca1da)
  and a matching CMake build directory containing `seastar.pc`.
  Install the dependencies needed to configure Seastar, plus `pkg-config`
  and development headers for `fmt`, Boost, and xxHash.

The example compiles the selected headers in C++20 mode. Seastar
revisions that use `std::byteswap` in `seastar/core/byteorder.hh`
require C++23. Use the linked revision for this example. Configuring
Seastar generates the package metadata needed by the view adapter.
If you already have a matching build, set `seastar_build` to its
directory and skip the configure step.

```sh
seastar_build="$PWD/build/interop/seastar-${cc##*/}"
cmake -S "$deps/seastar" -B "$seastar_build" -G Ninja \
    -DCMAKE_CXX_COMPILER="$cxx" -DCMAKE_CXX_STANDARD=20 \
    -DSeastar_TESTING=OFF -DSeastar_APPS=OFF \
    -DSeastar_DEMOS=OFF -DSeastar_DOCS=OFF
```

### Build and Test

```sh
export PKG_CONFIG_PATH="$seastar_build${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --variable=pcfiledir seastar

build="build/interop/scylla-${cc##*/}"
cmake -S examples/interop -B "$build" -G Ninja \
    -DMBYTES_EXAMPLE=scylla \
    -DCMAKE_CXX_COMPILER="$cxx" \
    -DSCYLLA_SOURCE_DIR="$deps/scylladb"
cmake --build "$build" --target scylla -j 4
ctest --test-dir "$build" --output-on-failure
```

Check that `pkg-config` reports the expected directory. When switching
Seastar builds, choose a fresh example build directory so CMake picks up
the new include paths. The example uses Seastar's headers and `-D` flags
and discards unused I/O symbols with `--gc-sections`. Applications that
run Seastar futures also need the runtime and its link flags.

---

## 3. RocksDB `PinnableSlice` and Abseil `Cord` (`rocksdb_cord`)

[rocksdb_cord.cc](rocksdb_cord.cc) wraps a 64 KiB `rocksdb::PinnableSlice`
with `bytes::from_owner`. A slice keeps the pin alive after the original
handle is dropped. The example skips a 7-byte header and copies the
remaining bytes into successive `absl::CordBuffer` windows through
`reader_ref` and `writer_ref`. It then reads `Cord::Chunks()` through
`from_chunks` and checks that the final slice releases the pin once.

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
