{
  description = "Inky Frame Rain Radar - Server and Pico C/C++ Firmware";

  inputs = {
    nixpkgs.url = "github:nixos/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs }:
    let
      supportedSystems = [
        "x86_64-linux"
        "aarch64-linux"
        "x86_64-darwin"
        "aarch64-darwin"
      ];
      forEachSupportedSystem = f: nixpkgs.lib.genAttrs supportedSystems (system: f {
        pkgs = import nixpkgs { inherit system; };
      });
    in
    {
      packages = forEachSupportedSystem ({ pkgs }:
        let
          serverPython = pkgs.python3.withPackages (ps: with ps; [
            numpy
            pillow
            qrcode
            requests
            boto3
            ipdb
            ipython
          ]);
        in
        {
          server = serverPython;
          default = serverPython;
        }
      );

      devShells = forEachSupportedSystem ({ pkgs }:
        let
          pico-sdk-full = pkgs.pico-sdk.override { withSubmodules = true; };

          firmwareShell = pkgs.mkShell {
            name = "rain-radar-firmware";

            packages = with pkgs; [
              # Pico / ARM toolchain
              gcc-arm-embedded-13
              picotool
              pico-sdk-full

              # Build tools
              cmake
              ninja
              gnumake
              pkg-config

              # Python & utilities
              python3
              git
            ];

            shellHook = ''
              REPO_ROOT="$(git rev-parse --show-toplevel 2>/dev/null || pwd)"
              export PICO_SDK_PATH="${pico-sdk-full}/lib/pico-sdk"
              export PIMORONI_PICO_PATH="$REPO_ROOT/firmware_c/pimoroni-pico"

              echo "========================================="
              echo " Rain Radar Pico Firmware Dev Environment"
              echo "========================================="
              echo " PICO_SDK_PATH     : $PICO_SDK_PATH"
              echo " PIMORONI_PICO_PATH: $PIMORONI_PICO_PATH"
              echo " GCC Version       : $(arm-none-eabi-gcc --version | head -n 1)"
              echo " Picotool Version  : $(picotool version 2>/dev/null || echo 'available')"
              echo "========================================="
            '';
          };

          serverShell = pkgs.mkShell {
            name = "rain-radar-server";
            packages = [
              self.packages.${pkgs.system}.server
            ];
          };
        in
        {
          firmware = firmwareShell;
          server = serverShell;
          default = firmwareShell;
        }
      );
    };
}
