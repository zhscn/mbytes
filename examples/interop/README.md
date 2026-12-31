# Run the interop examples

Each program is a standalone C++20 consumer. Configure this directory from
the [mbytes checkout](../../README.md) to build one example and its dependencies.
The root CMake and Buck2 builds skip this directory. Each program exits
with status zero on success.

## Prerequisites

Use Linux, Ninja 1.11 or newer, CMake 4.5 or newer and a
[toolchain that supports `import std;` in C++20](../../README.md#toolchain-requirements).
The commands use the system libstdc++ and its module sources so the
examples can link to the distribution's C++ libraries. Set `deps` to
the directory containing the checkouts for the example you want to run.
Only that example's dependencies are required.

Run these commands from the repository root. Select a matching C and C++
compiler pair because Folly uses both languages for its platform checks.

```sh
deps="$HOME/project"
cc=/usr/bin/clang
cxx=/usr/bin/clang++
```

For GCC, set `cc=/usr/bin/gcc` and `cxx=/usr/bin/g++` instead. The directory
names below keep the compilers' module artifacts separate.

## Folly IOBuf and standalone Asio

[folly_asio.cc](folly_asio.cc) reads a length split across two buffers and
sends just the five bytes `abcde` over a local socket pair. It checks the
Asio descriptors before sending and the received bytes after completion.
The next frame's bytes remain outside the send. A queue adapter calls
`IOBufQueue::preallocate` to reserve one field and `postallocate` to publish
the count returned by Asio.

Provide a [Folly checkout](https://github.com/facebook/folly/tree/b9995eebe4c8c863a892e3b74bc6f5252466fbe6)
with the `Folly::folly_io_iobuf` target and
[standalone Asio](https://github.com/chriskohlhoff/asio/tree/asio-1-38-2)
headers. `ASIO_INCLUDE_DIR` must contain `asio/io_context.hpp`. Install
[Folly's build dependencies](https://github.com/facebook/folly/blob/b9995eebe4c8c863a892e3b74bc6f5252466fbe6/README.md#build-notes)
locally, including the development files for fmt, glog, gflags, libevent
and OpenSSL. The example disables FetchContent downloads and builds the
IOBuf component from source. Set `CMAKE_PREFIX_PATH` for packages installed
outside the system search paths.

```sh
build="build/interop/folly-${cc##*/}"
cmake -S examples/interop -B "$build" -G Ninja \
    -DMBYTES_EXAMPLE=folly_asio \
    -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" \
    -DFOLLY_SOURCE_DIR="$deps/folly" \
    -DASIO_INCLUDE_DIR="$deps/asio/include"
cmake --build "$build" --target folly_asio -j 4
ctest --test-dir "$build" --output-on-failure
```

If Folly reports an unsupported architecture during configuration, check
the C compiler in `CMakeCache.txt` and the failed probe in
`CMakeFiles/CMakeConfigureLog.yaml`. A Clang warning flag passed to GCC can
cause the architecture check to fail. After correcting the pair, rerun the
configure command with `--fresh`.

## ScyllaDB fragmented view

[scylla.cc](scylla.cc) builds a `fragmented_temporary_buffer` containing
empty and nonempty fragments. It reads a three-byte prefix `abc` from
`abcd` and checks that the cursor has one byte left.

Use a [ScyllaDB checkout](https://github.com/scylladb/scylladb/tree/b8cf075019ad0f3829319cb7ba99237efbc52a4e)
and a configured [Seastar tree](https://github.com/scylladb/seastar/tree/78f64e2317b19c7e34ba61f5e8ea85f083eca1da)
with generated headers and `seastar.pc`. Install pkg-config, fmt and the
development headers required by those trees, including Boost and xxHash.
The linked revisions identify a compatible set of internal headers.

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

If `seastar.pc` is elsewhere, put its containing directory on
`PKG_CONFIG_PATH` and check `pkg-config --cflags seastar` for the source and
generated include directories. This example uses just the include paths and
preprocessor definitions. The ELF linker drops unused I/O functions from
the headers. The example exercises the view in an ordinary process. A
program that runs Seastar tasks must link Seastar and use its runtime and
compiler settings.

## RocksDB pins and Abseil Cord

[rocksdb_cord.cc](rocksdb_cord.cc) uses a `PinnableSlice` with a cache
release callback. A slice keeps the block pinned while the example copies
the payload into successive `CordBuffer` objects through `writer_ref`.
It streams `Cord::Chunks()` back into a flat buffer, compares the bytes and
checks that the last slice releases the pin exactly once.

Install pkg-config and development packages providing `rocksdb` and
`absl_cord`. The example uses the `CordBuffer` append API and C++20
range-compatible chunk iterators, available in Abseil 20260526. The pin
uses the public RocksDB 11.1 `PinnableSlice` API.

```sh
pkg-config --modversion rocksdb absl_cord
build="build/interop/rocksdb_cord-${cc##*/}"
cmake -S examples/interop -B "$build" -G Ninja \
    -DMBYTES_EXAMPLE=rocksdb_cord -DCMAKE_CXX_COMPILER="$cxx"
cmake --build "$build" --target rocksdb_cord -j 4
ctest --test-dir "$build" --output-on-failure
```

## 3FS DownwardBytes and a jemalloc arena

[hf3fs.cc](hf3fs.cc) builds a message backwards in a dedicated arena.
The adapter moves the 3FS object into `bytes::from_owner` and projects
its occupied suffix. Slicing off the header retains the original storage.
The native destructor returns the allocation to jemalloc before the
example destroys the arena.

Use the [3FS source tree](https://github.com/deepseek-ai/3FS/tree/660f87dc04147f917dbcef58a751c99190271ff4)
with `src/common/utils/DownwardBytes.h`, the Folly checkout and dependencies
described above, and a pkg-config installation of jemalloc with its arena
API. The example uses the 3FS buffer header and Folly logging support.
It runs as a local process independent of a storage cluster.

```sh
build="build/interop/hf3fs-${cc##*/}"
cmake -S examples/interop -B "$build" -G Ninja \
    -DMBYTES_EXAMPLE=hf3fs \
    -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" \
    -DFOLLY_SOURCE_DIR="$deps/folly" -DHF3FS_SOURCE_DIR="$deps/3FS"
cmake --build "$build" --target hf3fs -j 4
ctest --test-dir "$build" --output-on-failure
```

See the [adapter guide](../../docs/adapters.md) for the lifetime and
traversal rules behind these examples.
