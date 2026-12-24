# Firmware C/C++

## Building with Nix Flake (Recommended)

Make sure submodules are initialized:

```bash
git submodule update --init --recursive
```

Start the firmware dev shell (ARM toolchain, Pico SDK with submodules, `picotool`, and CMake):

```bash
nix develop
# or explicitly: nix develop .#firmware
```

From inside the shell:

### Build for Pico 2 W:
```bash
mkdir -p firmware_c/rain_radar_app/build_pico2_w
cd firmware_c/rain_radar_app/build_pico2_w
cmake ..
make -j$(nproc)
```

### Build for Pico W:
```bash
mkdir -p firmware_c/rain_radar_app/build_pico_w
cd firmware_c/rain_radar_app/build_pico_w
cmake ..
make -j$(nproc)
```

Single-command build without entering an interactive shell:
```bash
nix develop --command bash -c 'cd firmware_c/rain_radar_app && mkdir -p build_pico2_w && cd build_pico2_w && cmake .. && make -j$(nproc)'
```

The output `.uf2` file will be at:
- `firmware_c/rain_radar_app/build_pico2_w/rain_radar_pico2_w.uf2`
- `firmware_c/rain_radar_app/build_pico_w/rain_radar_pico_w.uf2`

## Building with Docker (Alternative)
- Start container with `docker compose up --detach` in `firmware_c/`.

### misc
https://www.raspberrypi.com/documentation/pico-sdk/

Note that the pico wireless example isnt an example of using the rasp pi pico w to connect to the internt.
It's for this board which uses an esp32: https://shop.pimoroni.com/products/pico-wireless-pack
See this:
https://datasheets.raspberrypi.com/picow/connecting-to-the-internet-with-pico-w.pdf
