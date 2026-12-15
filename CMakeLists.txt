cmake_minimum_required(VERSION 3.22)

# The version is declared once in the VERSION file and propagated to CMake,
# the pkg-config file and the version header returned by dojio::dojio_version().
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" DOJIO_VERSION LIMIT_COUNT 1)
if(NOT DOJIO_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "VERSION must contain a single x.y.z string")
endif()

# C is needed to compile the C-ABI test helper (src/tests/c_compat_helper.c) with
# the real C compiler, and ASM to assemble the context-switch .S files
project(dojio VERSION ${DOJIO_VERSION} LANGUAGES C CXX ASM)

set(DOJIO_VERSION_MAJOR ${PROJECT_VERSION_MAJOR})
set(DOJIO_VERSION_MINOR ${PROJECT_VERSION_MINOR})
set(DOJIO_VERSION_PATCH ${PROJECT_VERSION_PATCH})

include(CTest)

# GNUInstallDirs derives the library directory from the host distribution and
# falls back to lib64 on 64-bit Linux systems it does not recognize as Debian
# (this is what the nix CMake used by the CI does). The generated dojio.pc and
# the install smoke test assume the conventional <prefix>/lib layout, so pin the
# default to lib; an explicit -DCMAKE_INSTALL_LIBDIR=... still takes precedence.
if(NOT DEFINED CMAKE_INSTALL_LIBDIR)
    set(CMAKE_INSTALL_LIBDIR "lib" CACHE PATH "Object code libraries")
endif()
include(GNUInstallDirs)

option(DOJIO_COVERAGE "Enable Dojio code coverage" OFF)
option(DOJIO_SANITIZER_ADDRESS "Enable AddressSanitizer for testing and debug" OFF)
option(DOJIO_SANITIZER_MEMORY "Enable MemorySanitizer for testing and debug (clang + instrumented libc++)" OFF)
option(DOJIO_SANITIZER_UNDEFINED "Enable UndefinedBehaviorSanitizer for testing and debug" OFF)
option(DOJIO_LTO_OPT "Enable LTO optimization" OFF)
option(DOJIO_STATIC_BUILD "Produce static binaries" OFF)
option(DOJIO_SYS_DEBUGGING "Enable low-level syscall debugging logs (detail::dojio_debug)" OFF)

# the Address and Memory sanitizers install incompatible runtimes and cannot be
# linked into the same binary
if(DOJIO_SANITIZER_ADDRESS AND DOJIO_SANITIZER_MEMORY)
message(FATAL_ERROR
    "DOJIO_SANITIZER_ADDRESS and DOJIO_SANITIZER_MEMORY cannot be enabled together: "
    "the AddressSanitizer and MemorySanitizer runtimes are mutually exclusive")
endif()

# MemorySanitizer only exists in clang
if(DOJIO_SANITIZER_MEMORY AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
message(FATAL_ERROR "DOJIO_SANITIZER_MEMORY requires clang")
endif()

set(DOJIO_ANY_SANITIZER OFF)
if(DOJIO_SANITIZER_ADDRESS OR DOJIO_SANITIZER_MEMORY OR DOJIO_SANITIZER_UNDEFINED)
set(DOJIO_ANY_SANITIZER ON)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)

if(NOT CMAKE_BUILD_TYPE)
set(CMAKE_BUILD_TYPE "RelWithDebInfo")
endif()

list(APPEND DOJIO_COMMON_FLAGS
    "-Wall"
    "-Wextra"
    "-Wno-missing-field-initializers"
    "-Werror=conversion"
    "-Wformat-security"
    "-Wshadow"
    "-fno-omit-frame-pointer"
    "-fwrapv"
)

if(DOJIO_STATIC_BUILD)
list(APPEND DOJIO_COMMON_LINK_FLAGS
    "-static"
)
endif()

# Link-time optimization is disabled while a sanitizer is enabled: the two work
# together on recent toolchains, but mixing them makes the sanitizer reports much
# harder to read and is not worth the risk on a debug/testing build.
if(DOJIO_LTO_OPT AND DOJIO_ANY_SANITIZER)
message(STATUS "LTO disabled because a sanitizer is enabled")
elseif(DOJIO_LTO_OPT)
list(APPEND DOJIO_COMMON_FLAGS
    "-flto"
)
endif()

# every sanitizer build aborts on the first error instead of recovering, so the
# test suite fails as soon as something is detected
if(DOJIO_ANY_SANITIZER)
list(APPEND DOJIO_COMMON_FLAGS
    "-fno-sanitize-recover=all"
)
endif()

# sanitizer instrumentation flags, kept in a separate list so they can also be
# passed to plain C sources (tests/c_compat_helper.c) without the C++-only flags
# of DOJIO_COMMON_FLAGS
set(DOJIO_SANITIZER_FLAGS)
if(DOJIO_ANY_SANITIZER)
list(APPEND DOJIO_SANITIZER_FLAGS
    "-fno-sanitize-recover=all"
)
endif()

# AddressSanitizer catches address and memory errors (out-of-bounds accesses,
# use-after-free, double-free, ...) and, on Linux, comes with the LeakSanitizer
# enabled by default so leaks are reported at exit as well. use-after-scope turns
# on the stack lifetime tracking that is off by default for performance reasons.
if(DOJIO_SANITIZER_ADDRESS)
list(APPEND DOJIO_COMMON_FLAGS
    "-fsanitize=address"
    "-fsanitize-address-use-after-scope"
)
list(APPEND DOJIO_SANITIZER_FLAGS
    "-fsanitize=address"
    "-fsanitize-address-use-after-scope"
)
list(APPEND DOJIO_COMMON_LINK_FLAGS
    "-fsanitize=address"
)
endif()

# MemorySanitizer catches reads of uninitialized memory. It is clang-only and
# requires every translation unit, including the C++ standard library, to be
# instrumented; track-origins keeps the allocation site that produced the
# uninitialized value in the report.
if(DOJIO_SANITIZER_MEMORY)
list(APPEND DOJIO_COMMON_FLAGS
    "-fsanitize=memory"
    "-fsanitize-memory-track-origins=2"
)
list(APPEND DOJIO_SANITIZER_FLAGS
    "-fsanitize=memory"
    "-fsanitize-memory-track-origins=2"
)
list(APPEND DOJIO_COMMON_LINK_FLAGS
    "-fsanitize=memory"
)
endif()

# UndefinedBehaviorSanitizer catches undefined behavior. It is configured to
# abort on the first offence so the test suite fails instead of silently
# continuing past the offending operation.
if(DOJIO_SANITIZER_UNDEFINED)
list(APPEND DOJIO_COMMON_FLAGS
    "-fsanitize=undefined"
)
list(APPEND DOJIO_SANITIZER_FLAGS
    "-fsanitize=undefined"
)
list(APPEND DOJIO_COMMON_LINK_FLAGS
    "-fsanitize=undefined"
)
endif()

if(DOJIO_COVERAGE)
list(APPEND DOJIO_COMMON_FLAGS
    "-fprofile-arcs"
    "-ftest-coverage"
)
list(APPEND DOJIO_COMMON_LINK_FLAGS
    "gcov"
)
endif()

find_package(Threads REQUIRED)

add_subdirectory(external)
add_subdirectory(src)

##
## install: public headers, static library and pkgconfig
##

# the tl::expected header is installed alongside the dojio headers (it is a
# header-only dependency); the build-tree target is not needed by consumers
install(TARGETS dojio
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
install(DIRECTORY ${PROJECT_SOURCE_DIR}/include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# the tl::expected header is installed alongside the dojio headers (it is a
# header-only dependency of the public API); the build-tree target is not needed
# by consumers
install(DIRECTORY ${tl_expected_SOURCE_DIR}/include/tl
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# ship the license text alongside the installed headers and library
install(FILES ${PROJECT_SOURCE_DIR}/LICENSE
    DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/licenses/${PROJECT_NAME}
)

# pkg-config is the only supported package metadata (no CMake package config)
configure_file(dojio.pc.in ${CMAKE_CURRENT_BINARY_DIR}/dojio.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/dojio.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)
