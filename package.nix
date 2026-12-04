# Build recipe for dojio (see misc/PACKAGING_GUIDELINES.md).
#
# Every dependency is a lambda parameter and no dependency version or repository
# address appears here: dependencies are resolved by dependencies.nix (non-flake
# builds) or by the flake, which then calls nixpkgs' callPackage on this file.
{
  lib,
  stdenv,
  cmake,
  ninja,
  # source trees of the CMake FetchContent dependencies (see dependencies.nix)
  fmt_source,
  doctest_source,
  tl_expected_source,
  nanobench_source,
  cxxopts_source,
  # CMake options (CMakeLists.txt) exposed as build knobs
  dojio_lto ? true,
  dojio_sys_debugging ? false,
  dojio_static_build ? false,
  dojio_sanitizer_address ? false,
  dojio_sanitizer_undefined ? false,
  # run the nanobench benchmarks in addition to the test suite (see the
  # dojio-bench packages of flake.nix; they are not part of the package)
  dojio_benchmarks ? false,
}:
let
  # The version is declared once in dojio.pc.in, the same field CMake parses to
  # set the project version and to generate dojio/version.hpp.
  version =
    let
      lines = lib.splitString "\n" (builtins.readFile ./dojio.pc.in);
      version_line = lib.findFirst (line: lib.hasPrefix "Version:" line) null lines;
      parsed = builtins.match "Version:[[:space:]]*([0-9]+\\.[0-9]+\\.[0-9]+)[[:space:]]*" version_line;
    in
    if parsed == null then
      throw "dojio.pc.in must declare a x.y.z Version field"
    else
      builtins.head parsed;

  # point a FetchContent dependency at the source tree resolved by nixpkgs
  fetch_content_source =
    name: source: lib.cmakeFeature "FETCHCONTENT_SOURCE_DIR_${name}" (toString source);

  # the objects of an LTO static library need an LTO-aware ar/ranlib, otherwise
  # the archive index is unusable; only GCC ships those wrappers in its output.
  # With any other toolchain (clang, ...) CMake keeps the compiler defaults.
  lto_tools = lib.optionals (dojio_lto && stdenv.cc.isGNU) [
    (lib.cmakeFeature "CMAKE_AR" "${stdenv.cc.cc}/bin/gcc-ar")
    (lib.cmakeFeature "CMAKE_RANLIB" "${stdenv.cc.cc}/bin/gcc-ranlib")
  ];
in
stdenv.mkDerivation {
  pname = "dojio";
  inherit version;

  # the build/ and build-agent/ trees of the working directory are not sources
  src = lib.cleanSourceWith {
    src = ./.;
    filter =
      path: type:
      lib.cleanSourceFilter path type
      && !(builtins.elem (baseNameOf path) [
        "build"
        "build-agent"
        "result"
      ]);
  };

  nativeBuildInputs = [
    cmake
    ninja
  ];

  cmakeFlags = [
    # nixpkgs' cmake hook passes absolute install directories, which the
    # relocatable dojio.pc.in cannot express; keep the GNUInstallDirs defaults
    "-DCMAKE_INSTALL_LIBDIR=lib"
    "-DCMAKE_INSTALL_INCLUDEDIR=include"
    (lib.cmakeBool "DOJIO_LTO_OPT" dojio_lto)
    (lib.cmakeBool "DOJIO_SYS_DEBUGGING" dojio_sys_debugging)
    (lib.cmakeBool "DOJIO_STATIC_BUILD" dojio_static_build)
    (lib.cmakeBool "DOJIO_SANITIZER_ADDRESS" dojio_sanitizer_address)
    (lib.cmakeBool "DOJIO_SANITIZER_UNDEFINED" dojio_sanitizer_undefined)
    (fetch_content_source "FMT" fmt_source)
    (fetch_content_source "DOCTEST" doctest_source)
    (fetch_content_source "TL_EXPECTED" tl_expected_source)
    (fetch_content_source "NANOBENCH" nanobench_source)
    (fetch_content_source "CXXOPTS" cxxopts_source)
    # every embedded dependency is provided above: the build must not download
    (lib.cmakeBool "FETCHCONTENT_FULLY_DISCONNECTED" true)
  ]
  ++ lto_tools;

  # the unit tests and the demos exercise the io_uring engine end-to-end
  doCheck = true;
  enableParallelBuilding = true;

  # same runtime options as scripts/run-sanitizer.sh: every detected problem
  # aborts the test suite
  preCheck =
    lib.optionalString dojio_sanitizer_address ''
      export ASAN_OPTIONS=detect_leaks=1:detect_stack_use_after_return=1:strict_string_checks=1:check_initialization_order=1:strict_init_order=1
    ''
    + lib.optionalString dojio_sanitizer_undefined ''
      export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
    '';

  # the benchmarks are shipped as their own packages (dojio-bench, ...) and
  # run here when this variant asks for it
  postCheck = lib.optionalString dojio_benchmarks ''
    ./src/nanobench_ring_engine
    ./src/nanobench_memory_pool
  '';

  # With DOJIO_LTO_OPT the objects of libdojio.a are LTO bytecode: stripping the
  # archive rebuilds its symbol index without the LTO plugin and the library
  # then fails to link in consumers. Keep the index written by gcc-ar.
  dontStrip = dojio_lto;

  # dojio's public headers include <tl/expected.hpp>: the tl-expected install
  # rules ship that header next to dojio's headers, which keeps the install tree
  # self-contained.
  meta = {
    description = "A io_uring interface for modern C++20";
    homepage = "https://github.com/adevress/dojio";
    license = lib.licenses.bsl11;
    platforms = lib.platforms.linux;
  };
}
