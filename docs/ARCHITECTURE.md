# Architecture

## Control path

The `pecm30` ModemManager plugin identifies PECM30 ports through the udev tag
`ID_MM_PECM30`. It binds the primary AT channel (`gsmtty1` or `ttyCCCI0`), the
secondary notification channels (`gsmtty2`, `gsmtty5`, `gsmtty44`,
`gsmtty45`, `gsmtty58`), and a network port created by `pecm30-dpmaif`.

The plugin owns the standard ModemManager modem, 3GPP registration, messaging,
voice, and bearer interfaces. PECM30-specific code augments them with:

- CEREG/CESQ/registration response parsing for the MT6853 modem firmware;
- SMS receive and submit paths that use the auxiliary AT channels;
- a vendor D-Bus interface,
  `org.freedesktop.ModemManager1.Modem.Pecm30.Ims`, for controlled IMS
  lifecycle inspection, start, stop, recovery, and shutdown preparation;
- speech/audio transport and lifecycle management for IMS calls;
- guards that prevent bearer creation or data activation outside an explicit,
  serial-matched bring-up flow.

All runtime serial matching goes through `pecm30-identity.*` (C) or
`pecm30-identity.py` (Python). A single consistent serial must be available
from the kernel command line and/or devicetree, and conflicting sources are
treated as an error.

## Packet path

`kernel-module/pecm30-dpmaif.c` implements the DPMAIF raw-IP network device and
its DMA/ring setup. It also provides a private IMS receive aggregation path so
the IMS helper can receive packets without exposing a normal bearer. The module
records ownership and generation state, and refuses unsafe transitions while a
session or hardware teardown is active.

The cellular helpers separate planning from execution:

- `pecm30-cellular-plan.py` validates state-machine inputs and can replay a
  synthetic transcript without touching hardware;
- `pecm30-cellular-mux-prepare.py` prepares GSM 07.10 multiplexing;
- `pecm30-cellular-mm-worker.py` is the ModemManager-owned bearer worker;
- `pecm30-cellular-device-test.py` is an explicit one-shot hardware adapter;
- `pecm30-ims-*.py` helpers implement preflight checks, registration,
  shutdown, and private IMS packet handling.

Unless an execution flag is supplied, hardware-changing helpers produce an
offline plan or fail closed.

## Build and deployment

`scripts/build-plugin.sh` builds the plugin and speech helper against an
external ModemManager source tree and a target header/library sysroot. It never
requires or embeds target firmware. Cross builds use the compiler toolchain's
target C library while taking GLib/ALSA headers and `libasound.so` from the
supplied sysroot.

`scripts/generate-helper-manifest.py` pins the built private helper and DMA
module by SHA-256 and, optionally, loader/driver build IDs. The IMS helper
refuses to run if the deployed artifacts do not match the manifest.

Packaging files under `packaging/` are reference templates:

- udev rules label PECM30 AT and network ports;
- the D-Bus XML defines the vendor IMS interface used by GDBus generated code;
- the systemd drop-in runs a controlled IMS shutdown before ModemManager stops;
- `pecm30-audio-jack` coordinates headset detection with PipeWire/PulseAudio.

Deploy only the built binaries and generated manifest needed by the target
rootfs. Do not ship firmware, calibration/NV data, or private device identities
in this repository.
