# Building leap-fw

How to build the host tools, the OpenLMC1 firmware and the RAM loader, run the tests, and get a
build onto the device. Everything here was run on Arch Linux (x86-64) with `arm-none-eabi-gcc`
16.2.0. What the firmware does is in the [README](README.md); the hardware findings behind it are
in `docs/research/`.

## 1. Packages

```sh
sudo pacman -S --needed base-devel git pkgconf libusb \
    arm-none-eabi-gcc arm-none-eabi-binutils arm-none-eabi-newlib uv
```

For the V4L2 tools also `v4l-utils` (`v4l2-ctl`), and for the experimental bridge the
`v4l2loopback` module (in the CachyOS kernel; elsewhere `v4l2loopback-dkms`).

On other distributions: a native `gcc`/`make`, `pkg-config`, the libusb-1.0 headers, an
`arm-none-eabi` GCC with newlib, and Python 3.12 (`uv` is optional but used below).

## 2. FX3 SDK (firmware builds only)

The firmware links Cypress's EZ-USB FX3 SDK 1.3.1. The SDK is not part of this repository and
is covered by its own licence (README, "Disclaimer"). Its official source is Infineon (which
acquired Cypress): the "EZ-USB FX3 Software Development Kit" on infineon.com, downloaded after
accepting their licence terms.

The pinned images were built with an **unofficial** third-party Linux packaging of 1.3.1,
[nickdademo/cypress-fx3-sdk-linux](https://github.com/nickdademo/cypress-fx3-sdk-linux) (commit
`b142a16`), cloned to `~/opt/fx3-sdk`; the steps below are for that tree. Other SDK versions or
packagings are untested and will not reproduce the pinned hashes. Both firmware makefiles look in
`~/opt/fx3-sdk` unless you set `FX3_INSTALL_PATH`.

```sh
git clone https://github.com/nickdademo/cypress-fx3-sdk-linux.git ~/opt/fx3-sdk
cd ~/opt/fx3-sdk

# elf2img (ELF -> FX3 boot image) ships as source only
gcc -O2 -Wall -o util/elf2img/elf2img util/elf2img/elf2img.c
```

The repo ships the SDK libraries' **source** but not the three the firmware links
(`cyfxapi.a`, `cyu3lpp.a`, `cyu3threadx.a`). They are built from
`FX3_SDK_1_3_1_SRC` with the system cross compiler, after two small fixes that modern GCC needs
(an implicit-`int` function and the ARMCC-only `__nop()` intrinsic):

```sh
cd ~/opt/fx3-sdk/FX3_SDK_1_3_1_SRC/sdk/firmware/src
# MyDebugSNPrint is declared without a return type; give it `int`
sed -i 's/^static MyDebugSNPrint (/static int MyDebugSNPrint (/' system/cyu3debug.c
# __nop() is an ARMCC intrinsic; use an inline-asm nop (two call sites)
sed -i 's/__nop ()/__asm__ volatile ("nop")/' usb/cyu3usb.c
cd ~/opt/fx3-sdk
make -C FX3_SDK_1_3_1_SRC/sdk/firmware/src CYCONFIG=fx3_release
ls firmware/u3p_firmware/lib/fx3_release    # cyfxapi.a, cyu3lpp.a, cyu3sport.a, cyu3threadx.a
```

The module makefiles copy each library into `firmware/u3p_firmware/lib/fx3_release` themselves.
`cyu3threadx.a` is not compiled: it ships prebuilt in `rtos/fx3_release` and is only copied.
The `make` then **ends with an error** in the last directory, `fxapp`. That is the SDK's sample
application, which links against the old bundled toolchain (`cannot find -lgcc`). The libraries
are already in place by then, so ignore it.

To check the result, build the firmware (§5) and compare its SHA-256 with the pinned image.

## 3. USB access (udev)

Every tool talks to the device through libusb and needs write access to it. Without this rule
they fail with `not found (or permission denied)` even though `lsusb` lists `f182:0003`.

```sh
sudo cp 70-leap-motion.rules /etc/udev/rules.d/
sudo udevadm control --reload && sudo udevadm trigger --subsystem-match=usb --attr-match=idVendor=f182
```

The rule covers every Leap vendor ID: the camera (`f182:0003`) and the OpenLMC1 RAM loader
(`f182:0b00`). If the Ultraleap service (`ultraleap-hand-tracking-service`) is installed, stop it
first: it claims the device and auto-flashes stock firmware.

## 4. Host tools

```sh
LIBUSB="$(pkg-config --cflags --libs libusb-1.0)"
gcc -O2 -Wall -Wextra -o leapcam/leapcam leapcam/leapcam.c $LIBUSB
gcc -O2 -Wall -Wextra -Ifirmware/common -o tools/fx3flash tools/fx3flash.c $LIBUSB
gcc -O2 -Wall -Wextra -Ifirmware/common -o tools/uvcflash tools/uvcflash.c $LIBUSB
```

| Binary | Use |
|---|---|
| `leapcam/leapcam` | Stream stereo IR frames, dump the factory calibration (`-C`), live controls (`-c`). |
| `tools/fx3flash` | RAM loading (`launch`, `ram --loader`) and the fast slot writer (`slot-flash`). |
| `tools/uvcflash` | `status` (serial, active slot, version). Flashing with it works only on stock firmware. |

## 5. Firmware

```sh
make -C firmware/custom     # -> firmware/custom/build/lmc1_fw.img (+ .elf, .map)
make -C firmware/loader     # -> firmware/loader/build/loader.img (RAM loader, f182:0b00)
```

- `usb_desc.c` (USB/UVC descriptors) is generated: edit `tools/gen_usb_desc.py`, then
  `.venv/bin/python tools/gen_usb_desc.py > firmware/custom/usb_desc.c`. The tests check that the
  file matches the generator.
- `TEST_ROLLBACK=1` (the default) builds in the boot guard and the 30 s watchdog (README,
  "Safety"). Don't flash a build without it.
- Set `FX3_INSTALL_PATH=/path/to/sdk` if the SDK is not in `~/opt/fx3-sdk`.
- The image running in Slot 1 is pinned in `firmware/custom/reference/resident_slot1.img.sha256`.
  An unchanged tree should reproduce it:
  `sha256sum firmware/custom/build/lmc1_fw.img`.

## 6. Tests and gates

```sh
uv venv --python 3.12 .venv
uv pip install --python .venv/bin/python pytest numpy opencv-python
.venv/bin/python -m pytest -q
```

The suite builds the firmware and host tools itself. Tests that need the ARM toolchain or the SDK
are skipped when those are missing. Before any build goes to flash, it must pass:

- **Gate A:** pre-guard code identical to the build that last booted from Slot 0:
  `.venv/bin/python tools/preguard_check.py firmware/custom/reference/proven_slot0.elf firmware/custom/build/lmc1_fw.elf`
  → `PASS: pre-guard code identical`.
- **Stage-1 check:** `.venv/bin/python tools/fx3img.py stage1 firmware/custom/build/lmc1_fw.img`.

Tests that need the decrypted stock image (`firmware/stock/`, not distributed) are skipped without it.

## 7. Getting a build onto the device

### RAM only (development, ~4 s, nothing written)

The resident firmware can hand over to the RAM loader, which runs a test build from RAM. A replug
brings back the firmware in Slot 1.

```sh
./tools/fx3flash launch firmware/loader/build/loader.img
./tools/fx3flash ram --loader firmware/custom/build/lmc1_fw.img
```

### Slot 0 test boot (flash)

Flash layout: sector 0 = stage-1 bootloader + serial, Slot 0 = blocks 1–7, Slot 1 = blocks 8–14,
sector 15 = factory calibration. `slot-flash` only ever writes the **inactive** slot, never sector
0 or 15, and verifies every byte before it marks the slot bootable.

```sh
./tools/fx3flash slot-flash firmware/custom/build/lmc1_fw.img --dry-run          # checks only
./tools/fx3flash slot-flash firmware/custom/build/lmc1_fw.img --yes-write-flash  # write + boot
```

It takes ~3.5 s over USB 3 and ~7.5 s over USB 2. The new build boots from Slot 0 once: its boot
guard clears Slot 0's bootable flag, so the next reset or replug falls back to Slot 1.

### Promotion to Slot 1

Only bytes that have already booted from Slot 0 go to Slot 1. While that Slot 0 boot is still
running (no replug since), Slot 1 is the inactive slot:

```sh
./tools/fx3flash slot-flash firmware/custom/build/lmc1_fw.img --yes-write-flash --slot1
```

If the device was replugged in between, write Slot 0 again first (it boots straight into it), then
run the command above. Afterwards re-pin `firmware/custom/reference/{resident_slot1,proven_slot0}.*`
to the new build.

### Back to stock

Stock's own flash writer, run from RAM, can put stock back. It writes the slot the previous boot
left inactive, so start it while booted from **Slot 0** (right after a Slot 0 test boot, before any
replug); it then writes **Slot 1**. It needs the decrypted stock image (see
[firmware/stock/README.md](firmware/stock/README.md)):

```sh
python3 -c "d=bytearray(open('firmware/stock/CyPeripheral_1.7.0_stock.img','rb').read()); d[0]=0x43; open('/tmp/stock_C.img','wb').write(d)"
./tools/fx3flash launch firmware/loader/build/loader.img
./tools/fx3flash ram --loader /tmp/stock_C.img          # stock in RAM (09 11 00), Slot 1 inactive
./tools/uvcflash status                                 # check: "inactive = Slot 1"
./tools/uvcflash flash <image.img> --yes-write-flash && ./tools/uvcflash flip --yes-flip-slot
```
