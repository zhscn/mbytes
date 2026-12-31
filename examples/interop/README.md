# Run the interop examples

Each program is a standalone C++20 consumer. Configure this directory from
the [mbytes checkout](../../README.md) to build one example and its dependencies.
The root CMake and Buck2 builds skip this directory. Both programs exit with
status zero on success and print no output.

## Prerequisites

Use Linux, Ninja 1.11 or newer, CMake 3.30 or newer, and a compiler with C++
module scanning. Clang needs its matching `clang-scan-deps`. The commands
use the system libstdc++ so the examples can link to the distribution's C++
libraries. Set `deps` to the directory containing the checkouts for the
example you want to run. Only that example's dependencies are required.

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
The next frame's bytes remain outside the send.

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

See the [adapter guide](../../docs/adapters.md) for the lifetime and
traversal rules behind both examples.
