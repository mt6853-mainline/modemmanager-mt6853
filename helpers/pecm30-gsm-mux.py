#!/usr/bin/env python3
"""Explicit native GSM 07.10 attachment; no PDP, IP gate, reset or service restart."""

import argparse
import fcntl
import importlib.util
import json
import os
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import sys
import termios
import time
import tty


SPEC = importlib.util.spec_from_file_location("pecm30_native_mux", Path(__file__).with_name("pecm30-modem-mux.py"))
MUX = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = MUX
SPEC.loader.exec_module(MUX)
IDENTITY_SPEC = importlib.util.spec_from_file_location("pecm30_identity", Path(__file__).with_name("pecm30-identity.py"))
IDENTITY = importlib.util.module_from_spec(IDENTITY_SPEC)
sys.modules[IDENTITY_SPEC.name] = IDENTITY
IDENTITY_SPEC.loader.exec_module(IDENTITY)
RUNTIME = Path("/run/pecm30-gsm-mux")
N_GSM0710 = 21
CONFIG_SIZE = 19 * 4
GSM_GETCONF = 0x80000000 | CONFIG_SIZE << 16 | ord("G") << 8
GSM_SETCONF = 0x40000000 | CONFIG_SIZE << 16 | ord("G") << 8 | 1
GSM_GETFIRST = 0x80040000 | ord("G") << 8 | 4


def configuration(existing):
    values = list(struct.unpack("=19I", existing))
    values[0:3] = [1, 0, 1]
    values[3:6] = [100, 100, 0]
    values[6:11] = [3, 512, 512, 0, 1]
    values[11:] = [0] * 8
    return struct.pack("=19I", *values)


def verify_first_port(first):
    if struct.unpack("=I", first)[0] != 1:
        raise ValueError("another GSM mux occupies the fixed validated channel numbers")


def limit_mux_capabilities():
    import ctypes
    import errno

    class CapabilityHeader(ctypes.Structure):
        _fields_ = [('version', ctypes.c_uint32), ('pid', ctypes.c_int)]

    class CapabilityData(ctypes.Structure):
        _fields_ = [('effective', ctypes.c_uint32), ('permitted', ctypes.c_uint32),
                    ('inheritable', ctypes.c_uint32)]

    cap_net_admin = 12
    cap_sys_admin = 21
    pr_capbset_read = 23
    pr_capbset_drop = 24
    pr_set_no_new_privs = 38
    pr_get_no_new_privs = 39
    pr_cap_ambient = 47
    pr_cap_ambient_is_set = 1
    pr_cap_ambient_clear_all = 4
    required = (1 << cap_net_admin) | (1 << cap_sys_admin)
    libc = ctypes.CDLL(None, use_errno=True)
    libc.capget.argtypes = [ctypes.POINTER(CapabilityHeader), ctypes.POINTER(CapabilityData)]
    libc.capget.restype = ctypes.c_int
    libc.capset.argtypes = libc.capget.argtypes
    libc.capset.restype = ctypes.c_int
    libc.prctl.argtypes = [ctypes.c_int, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong]
    libc.prctl.restype = ctypes.c_int
    header = CapabilityHeader(0x20080522, 0)
    data = (CapabilityData * 2)()

    def checked(result):
        if result < 0:
            code = ctypes.get_errno()
            raise OSError(code, os.strerror(code))
        return result

    def read_capabilities():
        checked(libc.capget(ctypes.byref(header), data))
        return {name: getattr(data[0], name) | getattr(data[1], name) << 32
                for name in ('effective', 'permitted', 'inheritable')}

    initial = read_capabilities()
    if initial['permitted'] & required != required:
        raise PermissionError('cold MUX requires NET_ADMIN and SYS_ADMIN before any TTY access')
    bounding = []
    for capability in range(64):
        result = libc.prctl(pr_capbset_read, capability, 0, 0, 0)
        if result < 0 and ctypes.get_errno() == errno.EINVAL:
            break
        bounding.append(checked(result))
    if sum(value << index for index, value in enumerate(bounding)) & required != required:
        raise PermissionError('cold MUX bounding set lacks the required administration capabilities')
    checked(libc.prctl(pr_cap_ambient, pr_cap_ambient_clear_all, 0, 0, 0))
    for capability, present in enumerate(bounding):
        if present and not required & (1 << capability):
            checked(libc.prctl(pr_capbset_drop, capability, 0, 0, 0))
    checked(libc.prctl(pr_set_no_new_privs, 1, 0, 0, 0))
    for index in range(2):
        data[index].effective = data[index].permitted = (required >> (index * 32)) & 0xffffffff
        data[index].inheritable = 0
    checked(libc.capset(ctypes.byref(header), data))
    final = read_capabilities()
    final_bounding = sum(checked(libc.prctl(pr_capbset_read, index, 0, 0, 0)) << index
                         for index in range(len(bounding)))
    if (final != {'effective': required, 'permitted': required, 'inheritable': 0} or
            final_bounding != required or checked(libc.prctl(pr_get_no_new_privs, 0, 0, 0, 0)) != 1 or
            any(checked(libc.prctl(pr_cap_ambient, pr_cap_ambient_is_set, index, 0, 0))
                for index in range(len(bounding)))):
        raise PermissionError('cold MUX privilege narrowing did not reach the exact no-ptrace profile')


def attach():
    serial = IDENTITY.read_serial()
    if os.geteuid() != 0 or not Path("/sys/module/n_gsm").exists():
        raise ValueError("root and the matching native n_gsm module are required")
    limit_mux_capabilities()
    active = subprocess.run(["systemctl", "is-active", "ModemManager"], capture_output=True, text=True)
    if active.stdout.strip() != "inactive":
        raise ValueError("stop ModemManager explicitly before attachment")
    parameters = Path("/sys/module/pecm30_md_loader/parameters")
    if any((parameters / name).read_text().strip() != expected for name, expected in
           (("ccism_hs2_seen", "Y"), ("md_exceptions", "0"), ("at_tty_active", "N"), ("at_char_active", "N"))):
        raise ValueError("modem is not healthy and exclusively available")
    if (RUNTIME / "ready.json").exists() or (RUNTIME / "cold-recovery-required").exists():
        raise ValueError("existing attachment must not be replaced")
    RUNTIME.mkdir(mode=0o700, exist_ok=True)
    os.chmod(RUNTIME, 0o700)
    descriptor = os.open("/dev/ttyCCCI0", os.O_RDWR | os.O_NONBLOCK | os.O_NOCTTY)
    transitioned = False
    marker_created = False
    channel_descriptors = []
    try:
        fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.ioctl(descriptor, termios.TIOCEXCL)
        tty.setraw(descriptor)
        response, terminal = MUX.AT.transact(descriptor, "AT", 5)
        if terminal != "OK":
            raise ValueError("raw AT synchronization failed")
        os.write(descriptor, MUX.CMUX_COMMAND + b"\r")
        transitioned = True
        response = bytearray()
        deadline = time.monotonic() + 8
        while MUX.transition_end(bytes(response)) is None:
            if time.monotonic() >= deadline or len(response) > 1024:
                raise TimeoutError("CMUX transition incomplete; explicit cold recovery required")
            if select.select([descriptor], [], [], 0.1)[0]:
                response.extend(os.read(descriptor, 1024))
        fcntl.ioctl(descriptor, termios.TIOCSETD, struct.pack("=i", N_GSM0710))
        current = bytearray(CONFIG_SIZE)
        fcntl.ioctl(descriptor, GSM_GETCONF, current, True)
        fcntl.ioctl(descriptor, GSM_SETCONF, configuration(current))
        first = bytearray(4)
        fcntl.ioctl(descriptor, GSM_GETFIRST, first, True)
        verify_first_port(first)
        readback = bytearray(CONFIG_SIZE)
        fcntl.ioctl(descriptor, GSM_GETCONF, readback, True)
        if struct.unpack("=19I", readback)[:3] != (1, 0, 1):
            raise ValueError("kernel did not apply basic initiator configuration")
        for channel in (1, 2, 3, 5, 59, 45, 44, 58):
            channel_descriptor = os.open(f"/dev/gsmtty{channel}", os.O_RDWR | os.O_NONBLOCK | os.O_NOCTTY)
            channel_descriptors.append(channel_descriptor)
            tty.setraw(channel_descriptor)
        snapshot = {"serial": serial, "pid": os.getpid(),
                    "starttime": Path(f"/proc/{os.getpid()}/stat").read_text().split()[21],
                    "base": 0, "ports": ["gsmtty1", "gsmtty2", "gsmtty3", "gsmtty5", "gsmtty59", "gsmtty45", "gsmtty44", "gsmtty58"],
                    "physical": "/dev/ttyCCCI0", "pdp_activated": False, "ims_anchor": "cold-before-probe-v1"}
        marker = RUNTIME / "ready.json"
        with marker.open("x") as stream:
            os.chmod(marker, 0o600)
            json.dump(snapshot, stream)
        marker_created = True
        for subsystem, pattern in (("tty", "gsmtty*"), ("net", "ccmni0"), ("tty", "ttyCCCI0")):
            subprocess.run(["udevadm", "trigger", "--action=change", f"--subsystem-match={subsystem}",
                            f"--sysname-match={pattern}"], check=True)
        subprocess.run(["udevadm", "settle", "--timeout=10"], check=True)
        notify = os.environ.get("NOTIFY_SOCKET")
        if notify:
            with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as notifier:
                notifier.connect("\0" + notify[1:] if notify.startswith("@") else notify)
                notifier.sendall(b"READY=1\nSTATUS=Native GSM mux attached; IP gate remains closed")
        print("native GSM mux ready; start MM explicitly; data gate remains closed", flush=True)
        signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
        while True:
            signal.pause()
    finally:
        if marker_created:
            (RUNTIME / "ready.json").unlink(missing_ok=True)
        if transitioned:
            (RUNTIME / "cold-recovery-required").write_text("native mux detached; do not reuse raw AT\n")
        for channel_descriptor in reversed(channel_descriptors):
            os.close(channel_descriptor)
        os.close(descriptor)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--execute", action="store_true")
    arguments = parser.parse_args()
    if not arguments.execute:
        print(json.dumps({"hardware_access": False, "transport": "native n_gsm", "pdp": False}))
        return 0
    os.umask(0o077)
    attach()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
