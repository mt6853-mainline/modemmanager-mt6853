#!/usr/bin/env python3
"""Resolve one consistent PECM30 serial from kernel command line and devicetree."""

import argparse
from pathlib import Path
import sys


MAX_LENGTH = 64
CMDLINE_PREFIXES = ("androidboot.serialno=", "oplusboot.serialno=")
DEVICETREE_PATHS = (
    "firmware/android/serialno",
    "chosen/serialno",
    "serial-number",
)


class IdentityError(ValueError):
    pass


def validate_value(value):
    if not isinstance(value, str) or not 1 <= len(value) <= MAX_LENGTH:
        raise IdentityError("serial identity is empty, oversized or not a string")
    if any(not 0x21 <= ord(character) <= 0x7E for character in value):
        raise IdentityError("serial identity is not visible ASCII")
    return value


def parse_values(values):
    selected = None
    for value in values:
        checked = validate_value(value)
        if selected is None:
            selected = checked
        elif checked != selected:
            raise IdentityError("serial identity sources conflict")
    if selected is None:
        raise IdentityError("no serial identity is available")
    return selected


def parse_cmdline(command_line):
    if not isinstance(command_line, str):
        raise IdentityError("command line is missing")
    values = []
    for token in command_line.split():
        for prefix in CMDLINE_PREFIXES:
            if token.startswith(prefix):
                values.append(token[len(prefix):])
                break
    if not values:
        raise IdentityError("command line contains no serial identity")
    return parse_values(values)


def _read_devicetree_value(path):
    try:
        raw = path.read_bytes()
    except (FileNotFoundError, NotADirectoryError):
        return None
    except OSError as error:
        raise IdentityError(f"cannot read devicetree identity source: {error.strerror}") from error
    if len(raw) > 128:
        raise IdentityError("devicetree identity source is oversized")
    stripped = raw.rstrip(b"\0\r\n")
    if b"\0" in stripped:
        raise IdentityError("devicetree identity source contains NUL bytes")
    try:
        return stripped.decode("ascii")
    except UnicodeDecodeError as error:
        raise IdentityError("devicetree identity source is not ASCII") from error


def read_serial(cmdline_path=Path("/proc/cmdline"),
                devicetree_root=Path("/sys/firmware/devicetree/base")):
    try:
        raw = Path(cmdline_path).read_bytes()
    except OSError as error:
        raise IdentityError(f"cannot read kernel command line: {error.strerror}") from error
    if len(raw) > 8192:
        raise IdentityError("kernel command line is oversized")
    if b"\0" in raw:
        raise IdentityError("kernel command line contains NUL bytes")
    try:
        command_line = raw.decode("ascii")
    except UnicodeDecodeError as error:
        raise IdentityError("kernel command line is not ASCII") from error

    values = []
    for token in command_line.split():
        for prefix in CMDLINE_PREFIXES:
            if token.startswith(prefix):
                values.append(token[len(prefix):])
                break
    root = Path(devicetree_root)
    for relative in DEVICETREE_PATHS:
        value = _read_devicetree_value(root / relative)
        if value is not None:
            values.append(value)
    return parse_values(values)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cmdline", type=Path, default=Path("/proc/cmdline"))
    parser.add_argument("--devicetree", type=Path, default=Path("/sys/firmware/devicetree/base"))
    arguments = parser.parse_args(argv)
    try:
        print(read_serial(arguments.cmdline, arguments.devicetree))
    except IdentityError as error:
        parser.exit(1, f"identity error: {error}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
