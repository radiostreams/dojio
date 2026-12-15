# Flake entry point for dojio (see misc/PACKAGING_GUIDELINES.md).
#
#   nix build .#dojio
#   nix develop
#
# Dependency resolution lives in dependencies.nix and the build recipe in
# package.nix, both shared with the non-flake entry point (default.nix).
{
  description = "dojio - an io_uring interface for modern C++20";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-25.11";
  };

  outputs =
    { self, nixpkgs }:
    let
      # io_uring is a Linux API; the library builds on other POSIX systems
      # through its stub, but only Linux is exercised by the test suite
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      for_all_systems = f: nixpkgs.lib.genAttrs systems f;

      # the nixpkgs package collection with the dojio packages added on top;
      # the same union default.nix returns for non-flake consumers
      packages_for =
        system:
        import ./default.nix {
          nixpkgs = nixpkgs;
          inherit system;
        };

      # the targets this repository defines, added on top of nixpkgs
      variants =
        system:
        let
          all = packages_for system;
          base = all.dojio;
          clang = all.llvmPackages.stdenv;
        in
        {
          # the shipped package: default (GCC) toolchain, LTO disabled by
          # default (opt in with dojio_lto = true)
          dojio = base;
          default = base;

          # the same package built with clang
          dojio-clang = base.override {
            stdenv = clang;
            dojio_lto = false;
          };

          # test suite plus the nanobench benchmarks, as run by the CI; LTO is
          # off to keep the benchmark build time low
          dojio-bench = base.override {
            dojio_benchmarks = true;
            dojio_lto = false;
          };
          dojio-clang-bench = base.override {
            stdenv = clang;
            dojio_benchmarks = true;
            dojio_lto = false;
          };

          # the sanitizer runtimes need clang
          dojio-address-sanitizer = base.override {
            stdenv = clang;
            dojio_sanitizer_address = true;
          };
          dojio-undefined-sanitizer = base.override {
            stdenv = clang;
            dojio_sanitizer_undefined = true;
          };
        };

      dependencies_for =
        system:
        import ./dependencies.nix {
          nixpkgs = nixpkgs;
          inherit system;
        };
    in
    {
      # full inheritance: every nixpkgs package plus the dojio targets above,
      # e.g. `nix build .#legacyPackages.x86_64-linux.hello`
      legacyPackages = for_all_systems (system: packages_for system // variants system);

      # the local targets, e.g. `nix build .#dojio` or `nix build`
      packages = for_all_systems variants;

      checks = for_all_systems (system: removeAttrs (variants system) [ "default" ]);

      devShells = for_all_systems (
        system:
        let
          dependencies = dependencies_for system;
          inherit (dependencies) pkgs fetch_content_sources;
        in
        {
          # a plain `cmake ..` finds every FetchContent dependency offline
          default = pkgs.mkShell {
            packages = [
              pkgs.cmake
              pkgs.ninja
              pkgs.gcc
              # clang-format 18 is the formatting baseline of the C++ sources
              # (see .clang-format and the `format` task); newer clang-format
              # releases reformat the existing code
              pkgs.llvmPackages_18.clang-tools
              pkgs.git
              pkgs.go-task
              pkgs.pkg-config
            ];
            env = {
              FETCHCONTENT_SOURCE_DIR_FMT = toString fetch_content_sources.fmt_source;
              FETCHCONTENT_SOURCE_DIR_DOCTEST = toString fetch_content_sources.doctest_source;
              FETCHCONTENT_SOURCE_DIR_TL_EXPECTED = toString fetch_content_sources.tl_expected_source;
              FETCHCONTENT_SOURCE_DIR_NANOBENCH = toString fetch_content_sources.nanobench_source;
              FETCHCONTENT_SOURCE_DIR_CXXOPTS = toString fetch_content_sources.cxxopts_source;
            };
          };
        }
      );
    };
}
