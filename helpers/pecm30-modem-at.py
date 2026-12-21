#!/usr/bin/env python3
"""Send serialized AT commands to the PECM30 bring-up character device."""

import argparse
import fcntl
import importlib.util
import json
import os
from pathlib import Path
import re
import select
import sys
import termios
import time
import tty


SPEC = importlib.util.spec_from_file_location("pecm30_identity", Path(__file__).with_name("pecm30-identity.py"))
IDENTITY = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = IDENTITY
SPEC.loader.exec_module(IDENTITY)
DEFAULT_COMMANDS = ("AT", "AT+CFUN?", "AT+CPIN?", "AT+COPS?", "AT+CEREG?", "AT+CGATT?")
IDENTIFIER = re.compile(r"(?<!\d)\d{14,22}(?!\d)")
TERMINAL = re.compile(r"^(?:OK|ERROR|NO CARRIER|NO ANSWER|BUSY|CONNECT(?: .*)?|\+CM[ES] ERROR: .+)$")


def verify_identity(command_line=None):
    try:
        if command_line is None:
            IDENTITY.read_serial()
        else:
            IDENTITY.parse_cmdline(command_line)
    except IDENTITY.IdentityError as error:
        raise ValueError("target serial identity is unavailable or ambiguous") from error


def terminal_result(response):
    complete = response.decode("ascii", errors="replace").replace("\r", "").split("\n")[:-1]
    for line in complete:
        if TERMINAL.fullmatch(line):
            return line
    return None


def printable(response, raw=False):
    text = response.decode("ascii", errors="replace")
    return text if raw else IDENTIFIER.sub("<redacted-id>", text)


def configure_at_port(descriptor):
    if os.isatty(descriptor):
        tty.setraw(descriptor, when=termios.TCSANOW)


def read_available(descriptor, maximum=32768):
    response = bytearray()
    while select.select([descriptor], [], [], 0)[0]:
        try:
            chunk = os.read(descriptor, 16384)
        except BlockingIOError:
            break
        if not chunk:
            raise OSError("modem port closed")
        response.extend(chunk)
        if len(response) > maximum:
            raise ValueError("modem response exceeds the bounded receive buffer")
    return bytes(response)


def transact(descriptor, command, timeout, health_check=None):
    wire = command.encode("ascii") + b"\r\n"
    if os.write(descriptor, wire) != len(wire):
        raise OSError("short AT write")
    response = bytearray()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if health_check is not None:
            health_check()
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            break
        if select.select([descriptor], [], [], min(remaining, 0.2))[0]:
            response.extend(read_available(descriptor, 32768 - len(response)))
            result = terminal_result(response)
            if result is not None:
                return bytes(response), result
    return bytes(response), None


def registration_state(response):
    lines = response.decode("ascii", errors="replace").replace("\r", "").splitlines()
    matches = [re.fullmatch(r"\+CEREG:\s*\d+,\s*(\d+)(?:\s*,.*)?", line) for line in lines]
    states = [int(match.group(1)) for match in matches if match]
    return states[-1] if states else None


def sim_snapshot(responses):
    return {
        "sim_ready": b"+CPIN: READY" in responses["AT+CPIN?"].split(b"\r\n"),
        "registration": registration_state(responses["AT+CEREG?"]),
        "attached": b"+CGATT: 1" in responses["AT+CGATT?"].split(b"\r\n"),
    }


def report_command(descriptor, command, timeout, raw):
    response, result = transact(descriptor, command, timeout)
    print(json.dumps({"command": command, "terminal": result,
                      "response": printable(response, raw)}, ensure_ascii=False), flush=True)
    if result is None:
        raise TimeoutError(f"no final response to {command}")
    parameters = Path("/sys/module/pecm30_md_loader/parameters")
    if (parameters / "md_exceptions").read_text().strip() != "0":
        raise ValueError("modem entered exception during AT command")
    return response, result


def wait_registered(descriptor, timeout, registration_timeout, raw):
    deadline = time.monotonic() + registration_timeout
    while time.monotonic() < deadline:
        responses = {}
        for command in ("AT+CPIN?", "AT+CEREG?", "AT+CGATT?"):
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("SIM/registration deadline exceeded")
            response, result = report_command(descriptor, command, min(timeout, remaining), raw)
            responses[command] = response if result == "OK" else b""
        state = sim_snapshot(responses)
        registered = state["sim_ready"] and state["registration"] in (1, 5) and state["attached"]
        print(json.dumps({"sim_status": state, "registered": registered}), flush=True)
        if registered:
            return
        if b"+CPIN: SIM PIN" in responses["AT+CPIN?"] or b"+CPIN: SIM PUK" in responses["AT+CPIN?"]:
            raise ValueError("SIM requires manual PIN/PUK; no automatic retry")
        time.sleep(min(2, max(0, deadline - time.monotonic())))
    raise TimeoutError("SIM/registration deadline exceeded")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("commands", nargs="*", default=DEFAULT_COMMANDS)
    parser.add_argument("--device", type=Path, default=Path("/dev/ccci_at"))
    parser.add_argument("--timeout", type=float, default=8)
    parser.add_argument("--raw-identifiers", action="store_true")
    parser.add_argument("--radio-on", action="store_true", help="explicitly enable radio before querying")
    parser.add_argument("--wait-registered", action="store_true", help="wait for SIM READY, registration and attach")
    parser.add_argument("--registration-timeout", type=float, default=90)
    arguments = parser.parse_args()
    if not 0 < arguments.timeout <= 180:
        parser.error("timeout must be in (0, 180] seconds")
    if not 0 < arguments.registration_timeout <= 300:
        parser.error("registration timeout must be in (0, 300] seconds")
    for command in arguments.commands:
        if not command.startswith("AT") or any(character in command for character in "\r\n\x00"):
            parser.error("each argument must be one AT command without control characters")
    try:
        verify_identity()
        parameters = Path("/sys/module/pecm30_md_loader/parameters")
        if (parameters / "ccism_hs2_seen").read_text().strip() != "Y":
            raise ValueError("modem has not reached HS2")
        if (parameters / "md_exceptions").read_text().strip() != "0":
            raise ValueError("modem has entered exception")
        descriptor = os.open(arguments.device, os.O_RDWR | os.O_NONBLOCK | os.O_NOCTTY)
        try:
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
            configure_at_port(descriptor)
            pending = read_available(descriptor)
            if pending:
                print(json.dumps({"unsolicited": printable(pending, arguments.raw_identifiers)}), flush=True)
            failed = False
            if arguments.radio_on:
                for command in ("ATE0", "AT+CMEE=2", "AT+CFUN=1"):
                    response, result = report_command(descriptor, command, arguments.timeout,
                                                      arguments.raw_identifiers)
                    if result != "OK":
                        return 1
            if arguments.wait_registered:
                wait_registered(descriptor, arguments.timeout, arguments.registration_timeout,
                                arguments.raw_identifiers)
            for command in arguments.commands:
                response, result = report_command(descriptor, command, arguments.timeout,
                                                  arguments.raw_identifiers)
                failed |= result != "OK"
            return int(failed)
        finally:
            os.close(descriptor)
    except (OSError, ValueError, UnicodeError) as error:
        parser.exit(1, f"AT query failed: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
