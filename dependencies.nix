# Dependency listing for dojio (see misc/PACKAGING_GUIDELINES.md).
#
# External dependencies are taken from a nixpkgs collection. The pinned
# nixos-25.11 revision below is the default for non-flake consumers
# (`nix-build . -A dojio`); a `nixpkgs` passed in the lambda (flake input or
# path) takes precedence, and an already imported `pkgs` set is used as-is so
# that overlays and configuration of the caller are preserved.
{
  # nixpkgs source; ignored when `pkgs` is provided
  nixpkgs ? builtins.fetchTarball {
    # nixos-25.11 (2026-06-30), the release pinned by this repository
    url = "https://github.com/NixOS/nixpkgs/archive/b6018f87da91d19d0ab4cf979885689b469cdd41.tar.gz";
    sha256 = "sha256-twXPFqFsrrY5r28Zh7Homgcp2gUMBgQ6WDS98Q/3xFI=";
  },
  system ? builtins.currentSystem,
  # already imported package set (overlays, config, cross compilation); when it
  # is provided the caller is responsible for allowing the dojio license below
  pkgs ? import nixpkgs {
    inherit system;
    # the Boost Software License is classified as unfree by nixpkgs; allow it for
    # dojio only so that the plain `nix build .#dojio` works without any global
    # nix configuration
    config.allowUnfreePredicate = pkg: (pkg.pname or "") == "dojio";
  },
}:
let
  inherit (pkgs) lib;

  # Dependencies embedded by CMake FetchContent (see external/CMakeLists.txt):
  # doctest, nanobench and cxxopts are only used by the tests, the benchmarks
  # and the demos, and fmt is used header-only inside the library. The Nix build
  # hands their sources to FetchContent so that no download happens during the
  # build. A package from the caller's nixpkgs is preferred; the fallback is the
  # exact upstream tag pinned by external/CMakeLists.txt.
  embedded_source =
    name: fallback: if lib.hasAttr name pkgs then pkgs.${name}.src else pkgs.fetchFromGitHub fallback;
in
{
  inherit pkgs;

  # Build recipe dependencies: every dependency is resolved from nixpkgs, the
  # FetchContent ones are passed as their source tree.
  fetch_content_sources = {
    fmt_source = embedded_source "fmt" {
      owner = "fmtlib";
      repo = "fmt";
      tag = "12.1.0";
      sha256 = "17b1iwmmpd9cb1g3lzn5pjky73i3268kldmdqpjv6s8rzl73aqk6";
    };
    doctest_source = embedded_source "doctest" {
      owner = "doctest";
      repo = "doctest";
      tag = "v2.4.12";
      sha256 = "1bwywljm4lzgwl5mig0h4621z7lx3xz0lzhwq9ys71lxdh8ka6qp";
    };
    tl_expected_source = embedded_source "tl-expected" {
      owner = "TartanLlama";
      repo = "expected";
      tag = "v1.1.0";
      sha256 = "17akrv80h0n4cfmxwvlvbb8ycqza7y3qqygjyphv95rrabqm9r02";
    };
    nanobench_source = embedded_source "nanobench" {
      owner = "martinus";
      repo = "nanobench";
      tag = "v4.3.11";
      sha256 = "1fanh4lly0jl3jgvz8q9sbxs61zm87vzqjla44lqsdawgm9ibsp8";
    };
    cxxopts_source = embedded_source "cxxopts" {
      owner = "jarro2783";
      repo = "cxxopts";
      tag = "v3.3.1";
      sha256 = "1klmgh9yyydc3cg2ijsbnmv6mm2p2hjmz3qv5gmjgls3gw8km8vd";
    };
  };
}
