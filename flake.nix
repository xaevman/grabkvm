{
  description = "grabkvm: share a Linux (COSMIC/Wayland) keyboard, mouse and clipboard with a Mac";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" "aarch64-darwin" "x86_64-darwin" ];
      forAll = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
    in
    {
      devShells = forAll (pkgs: {
        default = pkgs.mkShell {
          packages = [
            pkgs.gnumake
            pkgs.pkg-config
            pkgs.monocypher
          ] ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux [
            pkgs.wl-clipboard # server shells out to wl-paste / wl-copy
            pkgs.evtest       # handy for checking which /dev/input devices are which
          ];
        };
      });
    };
}
