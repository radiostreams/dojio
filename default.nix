# Non-flake entry point for dojio (see misc/PACKAGING_GUIDELINES.md).
#
#   nix-build . -A dojio
#   nix build -f . dojio
#
# It returns the nixpkgs package collection with the locally defined packages
# added on top, so every nixpkgs package stays reachable from the same entry
# point (`nix-build . -A hello` also works).
#
# `nixpkgs` is optional: dependencies.nix falls back to its pinned nixpkgs when
# it is omitted. Pass `pkgs` (an already imported package set) to keep the
# caller's overlays and configuration.
{
  nixpkgs ? null,
  system ? builtins.currentSystem,
  pkgs ? null,
}:
let
  args = {
    inherit system;
  }
  // (if nixpkgs == null then { } else { inherit nixpkgs; })
  // (if pkgs == null then { } else { inherit pkgs; });

  dependencies = import ./dependencies.nix args;

  dojio = dependencies.pkgs.callPackage ./package.nix dependencies.fetch_content_sources;
in
dependencies.pkgs
// {
  inherit dojio;
  default = dojio;
}
