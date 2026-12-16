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

`Dojio` is an implementation of [effect handlers](https://en.wikipedia.org/wiki/Effect_system) in C++ targeting specifically asynchronous I/O, concurrency and generators. Dojio is a standalone library.

Dojio implementation is highly inspired from [OCaml Eio effect handler](https://ocaml.org/p/eio/latest/doc/index.html) system.

Effect handlers offer several advantages over the more conventional *coroutine*, *callback*, or *fiber* approach:

Effect handlers:
 - Do not suffer from  [function coloring](https://journal.stuffwithstuff.com/2015/02/01/what-color-is-your-function/) infecting your entire codebase like stackless coroutines
 - Avoid most of the lifetime traps inherent to callback based system (e.g the infamous boost.asio callback hell)
 - Offers more fine grain control on the scheduler contrary to stackful coroutine / fibers


Dojio differs from other Async I/O toolkit by being [value based](https://en.wikipedia.org/wiki/Value_semantics) and centered around a [share-nothing](https://en.wikipedia.org/wiki/Shared-nothing_architecture) per-thread architecture.
Dojio also specifically aims to integrate with the RDMA capabilities of modern NIC.

Dojio is architected from scratch around the [io_uring](https://en.wikipedia.org/wiki/Io_uring) and consequently supports full asynchronicity for file, socket, IPC and lock operations.


## Performance 

Dojio explicitly targets these use cases:
- High performance I/O in HPC applications.
- High throughput servers
- Real time applications 

On a single thread, Dojio can handle over 10 million operations per second.

## API

Dojio has two APIs: 
- The effio API: The high level effect handler based API (The one you should use by default)
- The async API: The under-the-hood low level callback based API (to squeeze the last bit of performance if needed)

## Examples

#### Read and print 100 files concurrently on a single thread
```cpp
// Start the effect handler section
const auto run_res = dojio::effio::run(dojio::effio::SchedulerOptions{.ring = {.entries = 256}}, [in_dir] (){
    // Switch : Concurrent section with a barrier at the end
    dojio::effio::Switch::run([in_dir, counters](dojio::effio::Switch& sw) {
        for (std::int32_t i = 0; i < k_file_count; ++i) {
            const std::string path = in_dir + file_name(i);

            sw.fork([counters, i, path] (){
                // Concurrent open, will yield during the open
                auto opened = dojio::effio::open(path, dojio::OpenFlag::read);
                if (!opened.has_value()) {
                    fmt::print(stderr, "open {}: {}\n", path, dojio::describe(opened.error()));
                    return;
                }
                // Concurrent read, will yield during the read
                auto read_res = dojio::effio::pread(opened.value(), 0, std::vector<std::byte>(static_cast<std::size_t>(1024)));
                if (!read_res.has_value()) {
                    fmt::print(stderr, "read {}: {}\n", path, dojio::describe(read_res.error()));
                }
                dojio::effio::close(fd);
            });
        }
    });
});
```

### List all files in all subdirectories, non-blocking, generator based

```cpp
// This will create a Result with a Generator inside
auto entries = dojio::effio::opendir_generator(dir_path);
if (!entries.has_value()) {
    fmt::print(stderr, "ls_recursive: {}: {}\n", dir_path, dojio::describe(entries.error()));
    return false;
}

for (const dojio::effio::DirEntryItem& item : *entries) {
    // every iteration will:
    //  - Pull the next entry in the directory, call the generator
    //  - Enter recursively in every subdirectory
    //  - Keep track of every position / item listed recursively
    //  - Do all of that concurrently: We never wait on a syscall or block the thread
    if (!item.entry.has_value()) {
        fmt::print(stderr, "ls_recursive: {}: {}\n", dir_path, dojio::describe(item.entry.error()));
        return false;
    }
    const dojio::DirEntry& e = item.entry.value();
    const std::string full_path = join_path(dir_path, std::string_view{e.name.data(), e.name.size()});
    fmt::print("{}{}\n", full_path, type_marker(e.type));
}
```

Demos exist under [the demo folder](./src/demos)

### Usage guideline

Read [Usage guideline](./misc/DOJIO_USAGE_GUIDELINE.md) for more information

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
