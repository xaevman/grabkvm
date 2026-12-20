{
  description = "grabkvm: share one machine's keyboard, mouse and clipboard with others over the network";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" "aarch64-darwin" "x86_64-darwin" ];
      forAll = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});

      # nixpkgs marks monocypher Linux-only because its makefile links the shared library
      # with GNU ld's -soname. On macOS build and install only the static library.
      monocypherFor = pkgs:
        if pkgs.stdenv.hostPlatform.isDarwin then
          pkgs.monocypher.overrideAttrs (old: {
            postPatch = (old.postPatch or "") + ''
              substituteInPlace makefile \
                --replace-fail 'library: static-library dynamic-library' 'library: static-library' \
                --replace-fail 'lib/libmonocypher.a lib/libmonocypher.so*' 'lib/libmonocypher.a'
            '';
            meta = old.meta // { platforms = pkgs.lib.platforms.unix; };
          })
        else
          pkgs.monocypher;
    in
    {
      # Linux gets grabkvm-server, macOS gets grabkvm-client; both get grabkvm-dump.
      packages = forAll (pkgs: {
        default = pkgs.stdenv.mkDerivation {
          pname = "grabkvm";
          version = nixpkgs.lib.fileContents ./VERSION;
          src = self;
          nativeBuildInputs = [ pkgs.pkg-config ];
          buildInputs = [ (monocypherFor pkgs) ];
          # The commit this build is from, for `grabkvm-* version` and the startup log.
          makeFlags = [ "PREFIX=${placeholder "out"}" "GIT_REV=${self.shortRev or self.dirtyShortRev or "unknown"}" ]
            ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux [
              "WL_PASTE=${pkgs.wl-clipboard}/bin/wl-paste"
              "WL_COPY=${pkgs.wl-clipboard}/bin/wl-copy"
              "BASE64=${pkgs.coreutils}/bin/base64"
            ];
          meta.mainProgram = if pkgs.stdenv.hostPlatform.isLinux then "grabkvm-server" else "grabkvm-client";
        };
      });

      devShells = forAll (pkgs: {
        default = pkgs.mkShell {
          packages = [
            pkgs.gnumake
            pkgs.pkg-config
            (monocypherFor pkgs)
            pkgs.cppcheck       # make analyze
            pkgs.clang-analyzer # make analyze (scan-build)
            pkgs.clang-tools    # make format / make lint (clang-format, clang-tidy)
          ] ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux [
            pkgs.wl-clipboard # server shells out to wl-paste / wl-copy
            pkgs.evtest       # handy for checking which /dev/input devices are which
            pkgs.valgrind     # make check-heap
          ];
        };

        # infra/ (the GitHub repo itself, managed with Terraform). Its own shell so
        # the build shell above never pulls in Terraform.
        infra =
          let
            # HashiCorp relicensed Terraform to BUSL in 1.6, so nixpkgs marks it
            # unfree. Allowed for this shell only rather than globally.
            tfPkgs = import nixpkgs {
              inherit (pkgs.stdenv.hostPlatform) system;
              config.allowUnfreePredicate = pkg: builtins.elem (nixpkgs.lib.getName pkg) [ "terraform" ];
            };
          in
          tfPkgs.mkShellNoCC {
            packages = [ tfPkgs.terraform tfPkgs.gh tfPkgs.git tfPkgs.jq ];
            # The github provider reads GITHUB_TOKEN from the environment, never
            # from a Terraform variable, so no token can land in tfvars or a plan.
            shellHook = ''
              if [ -z "''${GITHUB_TOKEN:-}" ] && gh auth status >/dev/null 2>&1; then
                export GITHUB_TOKEN="$(gh auth token)"
              fi
            '';
          };
      });
    };
}
