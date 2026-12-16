
function(dojio_add_library target_name)
    set(options)
    set(oneValueArgs)
    set(multiValueArgs SOURCES HEADERS PUBLIC_LIBS PRIVATE_LIBS)
    cmake_parse_arguments(LIB "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    # the library is always built as a static library so it can be linked
    # directly into high performance I/O and network applications
    add_library(${target_name} STATIC)
    target_sources(${target_name} PRIVATE ${LIB_SOURCES} ${LIB_HEADERS})

    # public headers live in include/dojio (installed); private headers (the
    # io_uring ring internals) stay in src and are only visible to the library
    target_include_directories(${target_name}
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
    )

    # tl::expected is header-only and its header is installed next to dojio's;
    # fmt is used in header-only mode inside the library, so the installed static
    # library is self-contained and neither dependency appears in the install interface
    target_link_libraries(${target_name} PUBLIC $<BUILD_INTERFACE:tl::expected> ${LIB_PUBLIC_LIBS} ${DOJIO_COMMON_LINK_FLAGS})
    target_link_libraries(${target_name} PRIVATE $<BUILD_INTERFACE:fmt::fmt> ${LIB_PRIVATE_LIBS})

    # DOJIO_COMMON_FLAGS holds C++-only flags: GCC/Clang reject them on the .S
    # context-switch files and warn on plain C files, so they are restricted with
    # generator expressions; sanitizer flags also apply to C sources (so the C ABI
    # test helper is instrumented cleanly)
    target_compile_options(${target_name} PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:${DOJIO_COMMON_FLAGS}>
        $<$<COMPILE_LANGUAGE:C>:-Wall;-Wextra;-fno-omit-frame-pointer>
        $<$<COMPILE_LANGUAGE:C>:${DOJIO_SANITIZER_FLAGS}>
    )

    # opt-in low-level syscall tracing (see src/dojio/debug.hpp); OFF by default
    if(DOJIO_SYS_DEBUGGING)
        target_compile_definitions(${target_name} PRIVATE DOJIO_SYS_DEBUGGING)
    endif()
endfunction()

function(dojio_add_test target_name)
    set(options)
    set(oneValueArgs)
    set(multiValueArgs SOURCES LIBS DEFINITIONS)
    cmake_parse_arguments(TEST "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    add_executable(${target_name})
    target_sources(${target_name} PRIVATE ${TEST_SOURCES})
    target_link_libraries(${target_name} PUBLIC doctest ${TEST_LIBS} ${DOJIO_COMMON_LINK_FLAGS})
    # same language-restricted flags as the library (the test target also compiles
    # the plain C helper c_compat_helper.c)
    target_compile_options(${target_name} PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:${DOJIO_COMMON_FLAGS}>
        $<$<COMPILE_LANGUAGE:C>:-Wall;-Wextra;-fno-omit-frame-pointer>
        $<$<COMPILE_LANGUAGE:C>:${DOJIO_SANITIZER_FLAGS}>
    )
    target_compile_definitions(${target_name} PRIVATE ${TEST_DEFINITIONS})
    add_test(NAME ${target_name}_exe COMMAND ${target_name})
endfunction()

function(dojio_add_bench target_name)
    set(options)
    set(oneValueArgs)
    set(multiValueArgs SOURCES LIBS)
    cmake_parse_arguments(BENCH "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    add_executable(${target_name})
    target_sources(${target_name} PRIVATE ${BENCH_SOURCES})
    target_link_libraries(${target_name} PRIVATE nanobench::nanobench ${BENCH_LIBS} ${DOJIO_COMMON_LINK_FLAGS})
    target_compile_options(${target_name} PRIVATE ${DOJIO_COMMON_FLAGS})
endfunction()

function(dojio_add_demo target_name)
    set(options)
    set(oneValueArgs)
    set(multiValueArgs SOURCES LIBS)
    cmake_parse_arguments(DEMO "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    add_executable(${target_name})
    target_sources(${target_name} PRIVATE ${DEMO_SOURCES})
    target_link_libraries(${target_name} PRIVATE cxxopts::cxxopts ${DEMO_LIBS} Threads::Threads ${DOJIO_COMMON_LINK_FLAGS})
    target_compile_options(${target_name} PRIVATE ${DOJIO_COMMON_FLAGS})
endfunction()

# dojio static library (private header: ring.hpp holds the io_uring internals)
#
# io_uring is Linux-only: on every other POSIX system the RingEngine is replaced by a
# stub that reports NotSupported. The registered memory pool is built on every
# platform: it only performs the io_uring fixed-buffer registration on Linux with a
# kernel that exposes it (see memory_pool.cpp).
set(DOJIO_PLATFORM_SOURCES "dojio/memory_pool.cpp")
set(DOJIO_PLATFORM_HEADERS)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND DOJIO_PLATFORM_SOURCES "dojio/ring.cpp" "dojio/ring_engine.cpp" "dojio/dir.cpp" "dojio/multi_mailbox.cpp"
                                         "dojio/limiter.cpp")
    list(APPEND DOJIO_PLATFORM_HEADERS "dojio/ring.hpp")
else()
    list(APPEND DOJIO_PLATFORM_SOURCES "dojio/ring_engine_stub.cpp")
    list(APPEND DOJIO_PLATFORM_HEADERS "dojio/io_uring_stub.hpp")
endif()

# context-switch backend for the effect/fiber runtime (see effect_context.hpp):
# hand-written assembly on Linux x86_64 / aarch64, ucontext fallback elsewhere
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    set(DOJIO_CONTEXT_SOURCE "dojio/context_x86_64.S")
    set(DOJIO_CONTEXT_ASM ON)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(DOJIO_CONTEXT_SOURCE "dojio/context_aarch64.S")
    set(DOJIO_CONTEXT_ASM ON)
else()
    set(DOJIO_CONTEXT_SOURCE "dojio/context_ucontext.cpp")
    set(DOJIO_CONTEXT_ASM OFF)
endif()

# the effect/fiber runtime: stack pool + context switch + effect handlers + fiber
# scheduler, part of libdojio.a
set(DOJIO_EFFECT_SOURCES "dojio/stack_pool.cpp" ${DOJIO_CONTEXT_SOURCE} "dojio/effect.cpp" "dojio/fiber.cpp")

# the CMake project version is baked into the private version header so
# that dojio_version() reports the packaged version without any runtime lookup
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/dojio/version_config.hpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/dojio/version_config.hpp"
    @ONLY
)

dojio_add_library(dojio
    SOURCES "dojio/contracts.cpp" "dojio/ops.cpp" "dojio/result.cpp" "dojio/socket.cpp" "dojio/version.cpp"
            "dojio/blocking.cpp" "dojio/io_flags.cpp"
            ${DOJIO_PLATFORM_SOURCES} ${DOJIO_EFFECT_SOURCES}
    HEADERS ${DOJIO_PLATFORM_HEADERS}
    PUBLIC_LIBS Threads::Threads
)
target_include_directories(dojio PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
if(NOT DOJIO_CONTEXT_ASM)
    target_compile_definitions(dojio PRIVATE DOJIO_CONTEXT_USE_UCONTEXT=1)
endif()

# unit tests (doctest) — public API only
# the directory operations are Linux-only (getdents64), so their tests are too
set(DOJIO_DIR_TEST_SOURCES)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(DOJIO_DIR_TEST_SOURCES "tests/test_dir.cpp" "tests/test_readdir_recursive.cpp" "tests/test_io_flags.cpp")
endif()

dojio_add_test(dojio_unit_tests
    SOURCES "tests/entry_point_unit_test.cpp" "tests/test_contracts.cpp" "tests/test_result.cpp"
            "tests/test_box_ptr.cpp" "tests/test_shared_value.cpp" "tests/test_atomic_shared_value.cpp"
            "tests/test_fd_timer.cpp" "tests/test_memory_pool.cpp" "tests/test_operations.cpp"
            "tests/test_ring_engine.cpp" "tests/test_slot_table.cpp" "tests/test_ops_file.cpp" "tests/test_ops_socket.cpp"
            "tests/test_ops_pipe.cpp" "tests/test_socket.cpp" "tests/test_timer.cpp" "tests/test_version.cpp"
            "tests/test_mkdir_recursive.cpp" "tests/test_udp_sendto_recvfrom.cpp" "tests/test_blocking.cpp"
            "tests/test_bitset.cpp" "tests/test_flag.cpp"
            # effect/fiber runtime: C ABI helper (compiled as C) + context switch + effects
            "tests/c_compat_helper.c" "tests/test_context.cpp" "tests/test_effect.cpp"
            "tests/test_generator.cpp" "tests/test_sha256.cpp" ${DOJIO_DIR_TEST_SOURCES}
    LIBS dojio fmt::fmt
)

# fiber I/O and structured-concurrency tests need a working io_uring RingEngine
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    dojio_add_test(dojio_fiber_tests
        SOURCES "tests/entry_point_unit_test.cpp" "tests/test_fiber_io.cpp" "tests/test_fiber_concurrency.cpp"
                "tests/c_compat_helper.c"
        LIBS dojio fmt::fmt
    )
endif()

# the syscall-backed ops (bind/listen, ftruncate, pipe, mkdirat, unlinkat) are
# dispatched to io_uring when the running kernel exposes their opcode and executed inline otherwise. On a recent
# kernel the inline path would never run, so this target builds its test translation
# unit with DOJIO_FORCE_LINUX_OLD_KERNEL, which fakes an old kernel and forces the
# inline path. io_uring is Linux-only, so the target is only meaningful there.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    dojio_add_test(dojio_old_linux_compat_tests
        SOURCES "tests/entry_point_unit_test.cpp" "tests/test_old_linux_compat.cpp"
        LIBS dojio fmt::fmt
        DEFINITIONS DOJIO_FORCE_LINUX_OLD_KERNEL
    )

    # the mailboxes are built on eventfd and on the ring engine, so their tests are
    # Linux-only
    dojio_add_test(dojio_multi_mailbox_tests
        SOURCES "tests/entry_point_unit_test.cpp" "tests/test_multi_mailbox.cpp"
        LIBS dojio fmt::fmt Threads::Threads
    )

    # the limiter is built on eventfd and on the ring engine, so its tests are
    # Linux-only
    dojio_add_test(dojio_limiter_tests
        SOURCES "tests/entry_point_unit_test.cpp" "tests/test_limiter.cpp"
        LIBS dojio fmt::fmt Threads::Threads
    )

    # MailBox (MPSC) exercises the mailbox drain through register_mailbox, and the
    # MultiActor tests exercise the worker team and reply mailboxes; both need a working
    # eventfd and ring engine
    dojio_add_test(dojio_mailbox_tests
        SOURCES "tests/entry_point_unit_test.cpp" "tests/test_mailbox.cpp"
        LIBS dojio fmt::fmt Threads::Threads
    )

    dojio_add_test(dojio_multi_actor_tests
        SOURCES "tests/entry_point_unit_test.cpp" "tests/test_multi_actor.cpp"
        LIBS dojio fmt::fmt Threads::Threads
    )

    # the pool resources are shared between threads by design, so their target needs the
    # thread library
    dojio_add_test(dojio_pool_resource_tests
        SOURCES "tests/entry_point_unit_test.cpp" "tests/test_pool_resource.cpp"
        LIBS dojio fmt::fmt Threads::Threads
    )

    # multi mailbox transfer benchmark (plain main: it measures a threaded end-to-end
    # run, so it does not use nanobench)
    add_executable(bench_multi_mailbox "benches/bench_multi_mailbox.cpp")
    target_link_libraries(bench_multi_mailbox PRIVATE dojio fmt::fmt Threads::Threads ${DOJIO_COMMON_LINK_FLAGS})
    target_compile_options(bench_multi_mailbox PRIVATE ${DOJIO_COMMON_FLAGS})
endif()

# benches (nanobench)
dojio_add_bench(nanobench_ring_engine
    SOURCES "benches/nanobench_ring_engine.cpp"
    LIBS dojio
)
dojio_add_bench(nanobench_memory_pool
    SOURCES "benches/nanobench_memory_pool.cpp"
    LIBS dojio
)
dojio_add_bench(nanobench_effect
    SOURCES "benches/nanobench_effect.cpp"
    LIBS dojio
)

# demos
dojio_add_demo(demo_async_udp_pingpong
    SOURCES "demos/async_udp_pingpong.cpp"
    LIBS dojio fmt::fmt
)
dojio_add_demo(demo_async_tcp_hello
    SOURCES "demos/async_tcp_hello.cpp"
    LIBS dojio fmt::fmt
)
dojio_add_demo(demo_async_file_rw
    SOURCES "demos/async_file_rw.cpp"
    LIBS dojio fmt::fmt
)
# the directory operations are Linux-only (getdents64), so is their demo
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    dojio_add_demo(demo_async_find
        SOURCES "demos/async_find.cpp"
        LIBS dojio fmt::fmt
    )
    # asynchronous recursive SHA-256: RingEngine streaming + MultiActor checksum pool
    dojio_add_demo(demo_async_sha256
        SOURCES "demos/async_sha256.cpp"
        LIBS dojio fmt::fmt
    )
endif()

# effio copies of the four demos (dojio::effio rewrites), Linux-only
# because they need a working io_uring RingEngine
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    dojio_add_demo(demo_effio_file_rw
        SOURCES "demos/effio_file_rw.cpp"
        LIBS dojio fmt::fmt
    )
    dojio_add_demo(demo_effio_udp_pingpong
        SOURCES "demos/effio_udp_pingpong.cpp"
        LIBS dojio fmt::fmt
    )
    dojio_add_demo(demo_effio_tcp_hello
        SOURCES "demos/effio_tcp_hello.cpp"
        LIBS dojio fmt::fmt
    )
    dojio_add_demo(demo_effio_find
        SOURCES "demos/effio_find.cpp"
        LIBS dojio fmt::fmt
    )
    # two effio::run schedulers on two threads ping-pong through mailboxes
    dojio_add_demo(effio_demo_interthread
        SOURCES "demos/effio_demo_interthread.cpp"
        LIBS dojio fmt::fmt
    )
    dojio_add_demo(demo_effio_sha256
        SOURCES "demos/effio_sha256.cpp"
        LIBS dojio fmt::fmt
    )
endif()

# the demos are end-to-end programs: running them through CTest exercises the whole
# io_uring path. They require io_uring, so the tests are limited to Linux; a test
# passes when the demo exits with status 0.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME demo_async_udp_pingpong_test COMMAND demo_async_udp_pingpong 200 64)
    add_test(NAME demo_async_tcp_hello_test COMMAND demo_async_tcp_hello 2 500 42123)
    add_test(NAME demo_async_file_rw_test COMMAND demo_async_file_rw "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME demo_async_find_test COMMAND demo_async_find "${CMAKE_CURRENT_BINARY_DIR}" --maxdepth 2)
    # Cap the worker count and the registered chunk pool explicitly: the demos otherwise
    # size both from the detected core count, which asks for hundreds of MiB of pinned
    # fixed buffers on a many-core CI runner and can fail the pool allocation (io_uring
    # charges registered buffers against RLIMIT_MEMLOCK and returns ENOMEM past it).
    add_test(NAME demo_async_sha256_test COMMAND demo_async_sha256 --jobs 2 --pool-size 4 "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    # effio copies (distinct port for the effio TCP demo)
    add_test(NAME demo_effio_udp_pingpong_test COMMAND demo_effio_udp_pingpong 200 64)
    add_test(NAME demo_effio_tcp_hello_test COMMAND demo_effio_tcp_hello 2 500 42124)
    add_test(NAME demo_effio_file_rw_test COMMAND demo_effio_file_rw "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME demo_effio_find_test COMMAND demo_effio_find "${CMAKE_CURRENT_BINARY_DIR}" --maxdepth 2)
    add_test(NAME effio_demo_interthread_test COMMAND effio_demo_interthread 2000 100)
    add_test(NAME demo_effio_sha256_test COMMAND demo_effio_sha256 --jobs 2 --pool-size 4 "${CMAKE_CURRENT_SOURCE_DIR}/tests")

    # the demos use fixed ports and write large files: keep them from running
    # concurrently with each other or with a parallel `ctest -j`
    set_tests_properties(
        demo_async_udp_pingpong_test demo_async_tcp_hello_test demo_async_file_rw_test demo_async_find_test demo_async_sha256_test
        demo_effio_udp_pingpong_test demo_effio_tcp_hello_test demo_effio_file_rw_test demo_effio_find_test
        demo_effio_sha256_test effio_demo_interthread_test
        PROPERTIES
            LABELS "demo"
            RUN_SERIAL TRUE
            TIMEOUT 300
    )
endif()
