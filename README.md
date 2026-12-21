# PECM30 modem integration for ModemManager

Userspace and kernel support for the OPPO PECM30 (MediaTek MT6853) cellular
subsystem on mainline Linux. The repository contains a ModemManager plugin,
the `pecm30-dpmaif` kernel module, controlled Python helpers, and packaging
files used with ModemManager 1.24.2.

This is device integration code, not a fork of ModemManager. It targets the
native AT channels exposed by the PECM30 modem stack (`gsmtty*` and
`ttyCCCI0`) and the DPMAIF packet interface. Modem identity is resolved at
runtime from the kernel command line or devicetree; no device serial number is
compiled into the plugin or helper scripts.

## Repository layout

- `src/`: ModemManager plugin, registration and radio control, SMS handling,
  IMS bearer/control/D-Bus interfaces, voice, speech transport, and data-path
  guards.
- `helpers/`: Python helpers for original-device MUX setup, guarded cellular
  bring-up, IMS registration and shutdown, and Telit-style codecs.
- `kernel-module/`: `pecm30-dpmaif` raw-IP driver and private IMS RA session
  handling.
- `packaging/`: udev rules, IMS D-Bus interface XML, ModemManager drop-in, and
  the audio-jack routing helper.
- `scripts/`: native/cross-build and helper-manifest generation scripts.
- `tests/`: serial-identity regression tests and build verification helpers.

## Build

The plugin requires ModemManager 1.24.2 sources and headers matching the target
ModemManager ABI, GLib/GIO/Gudev, ALSA headers, `pkg-config`, and
`gdbus-codegen`.

```sh
MM_SOURCE=/path/to/ModemManager-1.24.2 \
MM_HEADERS=/path/to/target-sysroot \
ALSA_SYSROOT=/path/to/target-sysroot \
CC=aarch64-linux-gnu-gcc \
OUTPUT=build-aarch64 \
scripts/build-plugin.sh
```

For a native build, set `ALSA_SYSROOT=/`. The build writes
`libmm-plugin-pecm30.so` and `pecm30-speech-bus-helper` to `OUTPUT`.

Build the kernel module against a prepared kernel build tree:

```sh
make -C /path/to/linux M="$PWD/kernel-module" modules
```

## Tests

Run the C and Python identity tests, plus Python syntax checks:

```sh
mkdir -p build/test
cc $(pkg-config --cflags glib-2.0 gio-2.0) \
  -Wall -Wextra -Werror -I src \
  tests/test-identity.c src/pecm30-identity.c \
  $(pkg-config --libs glib-2.0 gio-2.0) \
  -o build/test/test-identity
build/test/test-identity
python3 tests/test_identity.py
python3 -m py_compile helpers/*.py scripts/*.py tests/*.py
```

Generate a helper manifest after building the private helper and DMA module:

```sh
scripts/generate-helper-manifest.py \
  --module build-aarch64/pecm30-dpmaif.ko \
  --output build-aarch64/pecm30-ims-helper-manifest.json
```

## Runtime notes

- Keep modem NV and calibration partitions read-only. This repository does not
  contain firmware, NV data, boot images, or device-specific secrets.
- The serial identity reader accepts `androidboot.serialno=` and
  `oplusboot.serialno=` from `/proc/cmdline`, and matching devicetree serial
  properties. Conflicting or malformed values are rejected.
- Packaging files are templates for the target rootfs: adapt paths and service
  ownership to the installed rootfs layout before deploying.
- Cellular helpers default to offline planning mode unless `--execute` is
  explicitly supplied. Treat them as hardware-control tools and verify the
  target serial and network state before use.

## Provenance and licensing

The plugin builds against the unmodified ModemManager 1.24.2 public API. The
license texts in `LICENSE` and `COPYING.LIB` are retained from ModemManager.
