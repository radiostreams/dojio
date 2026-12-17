<p align="center">
  <img src="misc/dojio-logo.png" alt="dojio logo" width="200">
</p>

<p align="center">Dojio - Bring value semantics to your async I/O in Modern C++</p>

[![gcc](https://img.shields.io/github/check-runs/adevress/dojio/main?nameFilter=gcc%20build%20%2B%20tests%20%2B%20benches&label=gcc)](https://github.com/adevress/dojio/actions/workflows/ci.yml)
[![clang](https://img.shields.io/github/check-runs/adevress/dojio/main?nameFilter=clang%20build%20%2B%20tests%20%2B%20benches&label=clang)](https://github.com/adevress/dojio/actions/workflows/ci.yml)
[![format](https://img.shields.io/github/check-runs/adevress/dojio/main?nameFilter=nix-format%20check&label=format)](https://github.com/adevress/dojio/actions/workflows/ci.yml)
[![asan](https://img.shields.io/github/check-runs/adevress/dojio/main?nameFilter=address%20sanitizer%20build%20%2B%20tests&label=asan)](https://github.com/adevress/dojio/actions/workflows/ci.yml)
[![ubsan](https://img.shields.io/github/check-runs/adevress/dojio/main?nameFilter=undefined%20sanitizer%20build%20%2B%20tests&label=ubsan)](https://github.com/adevress/dojio/actions/workflows/ci.yml)

## Summary

`Dojio` is a C++ library for Asynchronous I/O. Dojio has been built from the start around Linux `io_uring` capabilities and Modern C++ capabilities.

Dojio differs from other Async I/O toolkit by being *value based* and centered around a *share-nothing* per-thread architecture.
Dojio also specifically aims to integrate with the RDMA capabilities of modern NIC.

Dojio uses cases:
- High performance I/O in HPC applications.
- High throughput servers

## Why Dojio ?

For decades, the defacto standard for asynchronous I/O in C++ has been Boost.ASIO.

If Boost.Asio is still a widely used solution today, it comes with its fair share of issues:
- The API is large and complex and with a fair amount of foot guns in term of lifetime management.
- It has been designed in 2003, pre-C++11 and the introduction of move semantics in C++.
- The reference semantics + multi-thread architecture contains many death trap for performance.
- It has been designed first and foremost for the Windows pro-actor I/O interface.
- It is not *real* async I/O for filesystem operations.
- The Linux Kernel API for I/O has dramatically improved since 2003.

**Dojio** starts on something new:
- Value semantics makes lifetime one order of magnitude easier to manage
- It is smaller and lighter and a fraction of the API complexity.
- it focus on `io_uring` for truly async I/O even on file operations


## Feature support

- Asynchronous File I/O (open/read/write/fsync/close, mkdir, recursive mkdir, unlink/rmdir)
- Asynchronous Socket operations (socket,bind,listen,connect,send,recv)
- Interprocess (Unix domain socket, pipe)
- Mailboxes (inter-fiber, inter-thread and inter-ring communications)
- Zero Copy
- Low latency with Kernel polling
- Deterministic Latency (P99 < 6us )

## Details
 
The library ships as a static library, with tests built on
[doctest](https://github.com/doctest/doctest) and benchmarks built on
[nanobench](https://github.com/martinus/nanobench).

### Usage

#### Effect API (high level)

The Effect API (`dojio::effio`) is a direct-style layer built on an OCaml 5-style
algebraic-effect runtime. Inside a fiber you write ordinary sequential code
(`open`, `pread`, `send`, `sleep`, ...) as if it were blocking: the call to
`effio::perform()` hands the effect to the nearest installed handler, and the
`FiberScheduler` resumes the fiber as soon as the `RingEngine` completion
arrives. There is no callback nesting and no function coloring, and values keep
move semantics along the whole chain.

Operations that resolve a path against a directory take the parent
`dojio::FileDescriptor` as their first argument and carry an `_at` suffix
(`open_at`, `mkdir_at`, `unlink_at`, `rmdir_at`). The descriptor-less forms drop
the suffix and delegate to the `_at` variant with the current working directory:
`open`, `mkdir`, `unlink` and `rmdir`. The low-level `dojio::` operation
factories expose the same split.

The same mechanism carries user-defined effects: declare a struct with a
`result_type`, call `effio::perform(...)` from any call depth, and install a
handler with `effio::deep::try_with` / `effio::deep::match_with` (or the shallow
`effio::shallow::fiber` / `continue_with` variants).

```cpp
#include <fcntl.h>

#include <dojio/dojio.hpp>
#include <fmt/format.h>

#include <cstddef>
#include <string>
#include <vector>

int main() {
  const auto content = dojio::effio::run(dojio::effio::SchedulerOptions{.ring = {.entries = 256}}, [] {
    // Descriptor-less open() delegates to open_at(AT_FDCWD, path, ...).
    auto opened = dojio::effio::open("/etc/hostname", O_RDONLY);
    if (!opened.has_value()) {
      return std::string{"open failed"};
    }
    const dojio::FileDescriptor fd = opened->fd;

    auto read = dojio::effio::pread(fd, 0, std::vector<std::byte>(256));
    static_cast<void>(dojio::effio::close(fd));
    if (!read.has_value()) {
      return std::string{"read failed"};
    }
    return std::string{reinterpret_cast<const char*>(read->buffer.data()), read->size};
  });

  if (content.has_value()) {
    fmt::print("hostname: {}", content.value());
  }
}
```

Directory operations follow the same convention: `mkdir`, `unlink` and `rmdir`
act on the current working directory, while `mkdir_at`, `unlink_at` and
`rmdir_at` take the parent descriptor first:

```cpp
// Descriptor-less forms act on the current working directory.
dojio::effio::mkdir("scratch", 0755);
static_cast<void>(dojio::effio::rmdir("scratch"));

// _at forms take the parent descriptor first.
auto parent = dojio::effio::open("/tmp", O_RDONLY | O_DIRECTORY);
static_cast<void>(dojio::effio::mkdir_at(parent->fd, "scratch", 0755));
auto file = dojio::effio::open_at(parent->fd, "scratch/data.txt", O_CREAT | O_RDWR, 0644);
static_cast<void>(dojio::effio::unlink_at(parent->fd, "scratch/data.txt"));
static_cast<void>(dojio::effio::rmdir_at(parent->fd, "scratch"));
static_cast<void>(dojio::effio::close(parent->fd));
```

The demo programs prefixed with `demo_effio_` (`demo_effio_file_rw`, `demo_effio_find`,
`demo_effio_tcp_hello`, `demo_effio_udp_pingpong`, `demo_effio_sha256`) show the same API
on larger workloads, including a custom effect handler composed with fiber I/O. Their
low-level asynchronous API counterparts are prefixed with `demo_async_`
(`demo_async_file_rw`, `demo_async_find`, `demo_async_tcp_hello`,
`demo_async_udp_pingpong`, `demo_async_sha256`).

#### Async API (low level) 

Every I/O operation is a struct that carries its own buffer, so `submit()` takes only the
operation and its completion callback:

```cpp
const dojio::OperationId id =
    engine.submit(dojio::pread(fd, offset, std::vector<std::byte>(4096)),
                  [](dojio::RingEngine& ring, dojio::Result<dojio::PreadResult<std::vector<std::byte>>> r) {
                    if (!r.has_value()) {
                      // r.error() is the mapped I/O code or the cancellation code
                      return;
                    }
                    auto& buffer = r.value().buffer;
                    fmt::print("data : ", std::string_view(buffer.data(), buffer.size())
                  });
```

### Usage guideline

Read [Usage guideline](./misc/DOJIO_USAGE_GUIDELINE.md) for more information

### Performance

Platform: Nvidia Grace

TCP Demo: 
- Serve ~12 Millions rops/s 
- Server on single core
- Batch of 64 req with 4 concurrent clients
- Scale lineraly with the number of cores
 
```bash
./src/demo_async_tcp_hello -b 64 -c 4
  client 0: 200000 round trips in 0.066 s (3040361 rt/s, avg latency 0.33 us)
  client 1: 200000 round trips in 0.067 s (3003929 rt/s, avg latency 0.33 us)
  client 2: 200000 round trips in 0.066 s (3033701 rt/s, avg latency 0.33 us)
  client 3: 200000 round trips in 0.067 s (3001835 rt/s, avg latency 0.33 us)
dojio TCP hello-world: 1 server thread + 4 client threads x 200000 messages
  sqpoll off entries 1024 window 4 batch 64 (320 B buffers)
  total round trips: 800000 in 0.067 s
  throughput: 12007340 round trips/s (114.51 MiB/s payload)
  avg round-trip latency: 0.08 us
  server thread CPU: 0.067 s (1.00 core busy during the run)
  server throughput per server-CPU second: 12021947 round trips/s
```

UDP Demo:
- Serve 220K Rops/s
- Single core server and single core client
- Stable p99 latency at 6.2 us

```
./src/demo_async_udp_pingpong -w 1 
dojio UDP ping-pong: 10000 round trips, payload 64 bytes, window 1 (sqpoll off)
  round-trip latency (us): min 3.056  avg 4.393  p50 3.200  p99 6.224  max 124.033
  wall time: 0.044 s, throughput: 225803 round trips/s (27.56 MiB/s payload)
```

File I/Ops
- 4.31x sequential throughput for write and sync basic op
- Fully Async I/O on disk  

```
./src/demo_async_file_rw 
dojio file write demo
  base directory: /tmp/test_demo_file_rw
  payload: 40 files x 16 MiB from 40 random buffers
  serial (blocking open/write/fsync/close):      0.527 s  (  1215.1 MiB/s)
  async  (RingEngine, all files concurrent):     0.122 s  (  5233.2 MiB/s)
  speedup: 4.31x
  removed /tmp/test_demo_file_rw
```


## Compilation instructions



### Requirements

- Linux with a kernel supporting `io_uring` (5.1+; more recent kernels expose
  more of the supported operations).
- A C++20 compiler (the project also builds cleanly with clang and GCC).
- CMake >= 3.22, a generator such as Ninja, and a network connection for the
  first configure (dependencies are fetched via `FetchContent`).
- Dependencies are fetched automatically: `doctest`, `nanobench`, `tl::expected`,
  `fmt` (used in header-only mode) and `cxxopts` (used by the demos to parse their
  command line).

### Portability

Tested on Linux x86-64 and armv8

### Build

```sh
mkdir -p build-agent
cd build-agent
cmake -G Ninja ../
ninja -v
```

The default build type is `RelWithDebInfo`. Build artifacts:

- `libdojio.a` — the static library.
- `dojio_unit_tests` — the doctest unit-test binary.
- `nanobench_ring_engine`, `nanobench_memory_pool` — benchmarks.
- `demo_async_udp_pingpong`, `demo_async_tcp_hello`, `demo_async_file_rw` — demo programs.

### CMake options

| Option                       | Default | Description                                                          |
| ---------------------------- | ------- | -------------------------------------------------------------------- |
| `DOJIO_COVERAGE`             | `OFF`   | Enable code coverage instrumentation.                                |
| `DOJIO_SANITIZER_ADDRESS`    | `OFF`   | Enable AddressSanitizer (address/memory errors and leaks).           |
| `DOJIO_SANITIZER_MEMORY`     | `OFF`   | Enable MemorySanitizer (clang-only, needs an instrumented libc++).   |
| `DOJIO_SANITIZER_UNDEFINED`  | `OFF`   | Enable UndefinedBehaviorSanitizer (aborts on undefined behavior).    |
| `DOJIO_LTO_OPT`              | `OFF`   | Enable link-time optimization (ignored with a sanitizer).            |
| `DOJIO_STATIC_BUILD`         | `OFF`   | Produce fully static binaries.                                       |

Examples:

```sh
cmake -G Ninja -DDOJIO_SANITIZER_ADDRESS=ON ../
cmake -G Ninja -DDOJIO_SANITIZER_UNDEFINED=ON ../
cmake -G Ninja -DDOJIO_SANITIZER_MEMORY=ON ../
```

The sanitizer switches can be combined, except `DOJIO_SANITIZER_ADDRESS` and
`DOJIO_SANITIZER_MEMORY` whose runtimes are mutually exclusive. `MSan` only
produces reliable results when the C++ standard library (and every other
dependency) is instrumented with `-fsanitize=memory`; with an uninstrumented
`libc++`/`libstdc++` it reports false positives.

### Tests

```sh
cd build-agent
ctest -V
```

### Demos

```sh
cd <build_dir>

# UDP ping-pong: reports latency. Run with --help for the options.
# usage: demo_async_udp_pingpong [--iterations N] [--payload N] [--ipv6] [--sqpoll]
./demo_async_udp_pingpong

# TCP hello world: reports throughput. Run with --help for the options.
# usage: demo_async_tcp_hello [--clients N] [--messages N] [--port N] [--ipv6] [--sqpoll]
./demo_async_tcp_hello

# File write: blocking POSIX vs concurrent RingEngine, reports wall-clock time.
# usage: demo_async_file_rw [--base DIR]
./demo_async_file_rw
```

The demos accept the positional forms shown in their historical usage
(`demo_async_udp_pingpong 200 64`, `demo_async_tcp_hello 2 500 42123`,
`demo_async_file_rw /tmp`) as well as the named options above.

### Install

```sh
cd build-agent
cmake --install . --prefix /path/to/prefix
```

This installs the static library, the public headers and a pkg-config file
(`dojio.pc`). pkg-config is the only supported package metadata; there is no CMake
package config. The library version is declared in the `VERSION` file and is exposed at
runtime through `dojio::dojio_version()`, which returns the `(major, minor, patch)`
tuple of `std::uint8_t`.

Point `PKG_CONFIG_PATH` at the installed metadata to build a consumer:

```sh
export PKG_CONFIG_PATH=/path/to/prefix/lib/pkgconfig
c++ -std=c++20 $(pkg-config --cflags dojio) app.cpp $(pkg-config --libs dojio) -o app
```

### Formatting

```sh
task format
```

## License

Distributed under the [Boost Software License, Version 1.0](LICENSE).

Copyright (c) 2026, Adrien Devresse and Dojio contributors
