{
  description = "Linux development shell for the Windows meeting recorder";
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { nixpkgs, ... }:
    let
      pkgs = nixpkgs.legacyPackages.x86_64-linux;
      windows = pkgs.pkgsCross.mingwW64;
    in
    {
      devShells.x86_64-linux.default = pkgs.mkShell {
        packages = [
          pkgs.mise
          pkgs.clang-tools
          pkgs.python3
          windows.stdenv.cc.bintools
          windows.stdenv.cc
        ];
        NIX_LDFLAGS_x86_64_w64_mingw32 = "-L${windows.windows.pthreads}/lib";
      };
    };
}
