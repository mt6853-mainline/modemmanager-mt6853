#!/usr/bin/env python3
"""Explicit original-device basic MUX transport; no PDP activation or IP probes."""

import argparse
from collections import deque
from dataclasses import dataclass, field
import fcntl
import importlib.util
import json
import math
import os
from pathlib import Path
import re
import select
import subprocess
import sys
import time


def load_helper(name, filename):
    specification = importlib.util.spec_from_file_location(name, Path(__file__).with_name(filename))
    module = importlib.util.module_from_spec(specification)
    sys.modules[name] = module
    specification.loader.exec_module(module)
    return module


CODEC = load_helper("pecm30_mux_codec", "pecm30-netagent-codec.py")
AT = load_helper("pecm30_mux_at", "pecm30-modem-at.py")
CHANNELS = (0, 1, 45, 44)
CMUX_COMMAND = b"AT+CMUX=0,0,5,512"


def transition_end(response):
    offset = 0
    if response.startswith(CMUX_COMMAND + b"\r"):
        offset = len(CMUX_COMMAND) + 1
    while offset < len(response) and response[offset] in (10, 13):
        offset += 1
    ready = b"+CMUX: READY"
    if response[offset:].startswith(ready):
        offset += len(ready)
        separator = offset
        while offset < len(response) and response[offset] in (10, 13):
            offset += 1
        if offset == len(response) and offset > separator:
            return offset
    if response[offset:].startswith(b"OK"):
        return offset + 2
    return None


@dataclass
class Transaction:
    command: str
    deadline: float
    response: bytearray = field(default_factory=bytearray)
    terminal: str | None = None


class MuxCore:
    def __init__(self, send, clock=time.monotonic):
        self.send = send
        self.clock = clock
        self.stream = CODEC.FrameStream()
        self.states = {channel: "closed" for channel in CHANNELS}
        self.pending = {}
        self.lines = {channel: bytearray() for channel in CHANNELS if channel}
        self.events = deque()
        self.flow_stopped = set()
        self.fault = None
        self.closed = False
        self.close_requested = False
        self.last_payload = b""

    def fail(self, message):
        self.fault = message
        raise CODEC.ProtocolError(message)

    def healthy(self):
        if self.fault:
            raise CODEC.ProtocolError(self.fault)
        for transaction in self.pending.values():
            if transaction.terminal is None and self.clock() >= transaction.deadline:
                self.fail("MUX transaction timed out; no retry or raw AT fallback")

    def frame(self, channel, payload=b"", control=CODEC.UIH):
        self.send(CODEC.encode_frame(channel, payload, control))

    def open_channel(self, channel):
        self.healthy()
        if channel not in self.states or self.states[channel] != "closed" or self.closed:
            self.fail("invalid MUX channel open transition")
        if channel and self.states[0] != "open":
            self.fail("MUX control channel is not established")
        self.states[channel] = "opening"
        self.frame(channel, control=0x3F)

    def close_channel(self, channel):
        self.healthy()
        if self.states.get(channel) != "open" or channel in self.pending:
            self.fail("cannot close a busy or unavailable MUX channel")
        self.states[channel] = "closing"
        self.frame(channel, control=0x53)

    def begin(self, channel, command, timeout):
        self.healthy()
        if (self.closed or self.states.get(channel) != "open" or not channel or
                channel in self.pending or channel in self.flow_stopped):
            self.fail("MUX channel busy, flow-stopped or unavailable")
        if (not isinstance(command, str) or not command.startswith("AT") or
                not command.isascii() or any(not 32 <= ord(value) <= 126 for value in command) or
                len(command) + 1 > CODEC.MAX_PAYLOAD or not isinstance(timeout, (int, float)) or
                not math.isfinite(timeout) or not 0 < timeout <= 900):
            self.fail("invalid MUX AT transaction")
        if self.lines[channel]:
            self.fail("partial unsolicited line precedes MUX command")
        transaction = Transaction(command, self.clock() + timeout)
        self.pending[channel] = transaction
        self.frame(channel, command.encode("ascii") + b"\r")
        return transaction

    def result(self, channel):
        self.healthy()
        transaction = self.pending.get(channel)
        if transaction is None or transaction.terminal is None:
            raise CODEC.ProtocolError("MUX transaction is not complete")
        del self.pending[channel]
        return bytes(transaction.response), transaction.terminal

    def control(self, payload):
        if len(payload) < 2 or not payload[0] & 1 or not payload[1] & 1:
            self.fail("unsupported MUX control encoding")
        length = payload[1] >> 1
        if len(payload) != length + 2:
            self.fail("MUX control length mismatch")
        kind = payload[0] & ~2
        body = payload[2:]
        if not payload[0] & 2:
            if kind == 0xC1:
                if not self.close_requested or body:
                    self.fail("unsolicited MUX close response")
                self.closed = True
            return
        if kind == 0xE1:
            if len(body) not in (2, 3) or not body[0] & 1 or not body[1] & 1:
                self.fail("invalid MUX modem-status command")
            channel = body[0] >> 2
            if channel in self.states:
                if body[1] & 2:
                    self.flow_stopped.add(channel)
                else:
                    self.flow_stopped.discard(channel)
        elif kind == 0x81:
            if (len(body) != 8 or body[0] not in self.states or body[1] & 0xF0 or
                    not 1 <= int.from_bytes(body[4:6], "little") <= CODEC.MAX_PAYLOAD):
                self.frame(0, bytes([0x11, 3, payload[0]]))
                return
        elif kind == 0xC1:
            self.frame(0, bytes([kind, payload[1]]) + body)
            self.fail("peer requested MUX termination")
        elif kind != 0x21:
            self.frame(0, bytes([0x11, 3, payload[0]]))
            return
        self.frame(0, bytes([kind, payload[1]]) + body)

    def receive_line(self, channel, line):
        transaction = self.pending.get(channel)
        terminal = AT.TERMINAL.fullmatch(line)
        if terminal:
            if transaction is None or transaction.terminal is not None:
                self.fail("unowned or duplicate MUX AT final result")
            transaction.terminal = line
        expected = ()
        if transaction is not None:
            for command, prefix in (("AT+EPDN=", "+EPDN:"), ("AT+CGCONTRDP", "+CGCONTRDP:"),
                                    ("AT+EAPNACT=1,", "+CGEV: ME PDN ACT "),
                                    ("AT+EAPNACT=0,", "+CGEV: ME PDN DEACT ")):
                if transaction.command.startswith(command):
                    expected = (prefix,)
                    break
        unsolicited = (not terminal and re.match(r"\+[A-Z][A-Z0-9_]*:", line) is not None and
                       (line.startswith("+EIF:") or expected and not line.startswith(expected)))
        if transaction is not None and not unsolicited and (transaction.terminal is None or terminal):
            transaction.response.extend(line.encode("ascii") + b"\r\n")
            if len(transaction.response) > 32768:
                self.fail("oversized MUX AT response")
        if unsolicited or transaction is None or transaction.terminal is not None and not terminal:
            if len(self.events) >= 128:
                self.fail("MUX unsolicited event queue overflow")
            self.events.append((channel, line))

    def feed(self, data):
        self.healthy()
        try:
            frames = self.stream.feed(data)
        except ValueError:
            self.fail("corrupt MUX frame; refusing resynchronization guesses")
        for frame in frames:
            channel = frame.channel
            control = frame.control & ~0x10
            if channel not in self.states:
                self.frame(channel, control=0x1F)
                continue
            if control == 0x63:
                state = self.states[channel]
                if state not in ("opening", "closing"):
                    self.fail("unexpected MUX channel acknowledgement")
                self.states[channel] = "open" if state == "opening" else "closed"
            elif control == 0x2F:
                if channel and self.states[0] != "open":
                    self.fail("peer opened data before control channel")
                self.frame(channel, control=0x73)
                self.states[channel] = "open"
            elif control in (0x43, 0x0F):
                if control == 0x43:
                    self.frame(channel, control=0x73)
                self.states[channel] = "closed"
                self.fail("MUX channel rejected or closed by peer")
            elif control == CODEC.UIH:
                self.last_payload = frame.payload
                if self.states[channel] != "open":
                    self.fail("MUX data on an unestablished channel")
                if not channel:
                    self.control(frame.payload)
                    continue
                buffer = self.lines[channel]
                buffer.extend(frame.payload)
                if len(buffer) > 32768:
                    self.fail("MUX line buffer overflow")
                while b"\n" in buffer:
                    raw, remainder = buffer.split(b"\n", 1)
                    buffer[:] = remainder
                    try:
                        line = raw.rstrip(b"\r").decode("ascii").strip(" ")
                    except UnicodeError:
                        self.fail("non-ASCII MUX AT response")
                    if len(line) > 2048 or any(not 32 <= ord(value) <= 126 for value in line):
                        self.fail("invalid MUX AT line")
                    if line:
                        self.receive_line(channel, line)


class MuxTransport:
    def __init__(self, descriptor, health_check=None, event_handler=None):
        self.descriptor = descriptor
        self.health_check = health_check
        self.event_handler = event_handler
        self.core = MuxCore(self.write)
        self.mode = "raw"
        self.needs_reset = False
        self.switch_response = bytearray()
        self.switch_trailer = bytearray()
        self.transitioning = True
        self.restore_response = b""
        self.post_close_data = bytearray()
        self.raw_guard_seconds = 0

    def write(self, wire):
        if os.write(self.descriptor, wire) != len(wire):
            self.needs_reset = True
            raise OSError("short MUX write; do not repeat a partial frame")

    def pump(self, timeout=0.1):
        if self.health_check:
            self.health_check()
        self.core.healthy()
        if select.select([self.descriptor], [], [], timeout)[0]:
            chunk = os.read(self.descriptor, 16384)
            if not chunk:
                raise OSError("MUX transport closed")
            self.receive(chunk)
        while self.core.events:
            channel, line = self.core.events.popleft()
            if self.event_handler:
                self.event_handler(channel, line)

    def receive(self, chunk):
        if not self.transitioning:
            self.core.feed(chunk)
            return
        self.switch_trailer.extend(chunk)
        if len(self.switch_trailer) > 32768:
            raise CODEC.ProtocolError("oversized MUX transition trailer")
        while self.switch_trailer:
            if self.switch_trailer[0] in (10, 13):
                del self.switch_trailer[0]
                continue
            if self.switch_trailer[0] == CODEC.FLAG:
                self.transitioning = False
                self.core.feed(bytes(self.switch_trailer))
                self.switch_trailer.clear()
                break
            if self.switch_trailer.startswith(b"OK"):
                del self.switch_trailer[:2]
                continue
            if not b"OK".startswith(self.switch_trailer):
                raise CODEC.ProtocolError("unexpected text after MUX readiness")
            break

    def wait(self, predicate, timeout):
        deadline = time.monotonic() + timeout
        try:
            while not predicate():
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("MUX handshake timed out; no retry")
                self.pump(min(remaining, 0.1))
        except (OSError, ValueError):
            self.needs_reset = True
            raise

    def enter(self):
        if self.mode != "raw":
            raise CODEC.ProtocolError("MUX transport can only start once")
        response, terminal = AT.transact(self.descriptor, "AT", 8, self.health_check)
        if terminal != "OK":
            raise CODEC.ProtocolError("raw AT channel is not synchronized")
        response, terminal = AT.transact(self.descriptor, "ATE0", 8, self.health_check)
        if terminal != "OK":
            raise CODEC.ProtocolError("modem did not acknowledge disabling echo")
        self.write(CMUX_COMMAND + b"\r")
        self.mode = "switching"
        self.needs_reset = True
        buffer = self.switch_response
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            if self.health_check:
                self.health_check()
            if not select.select([self.descriptor], [], [], 0.1)[0]:
                continue
            chunk = os.read(self.descriptor, 16384)
            if not chunk:
                raise OSError("modem closed during MUX transition")
            buffer.extend(chunk)
            if len(buffer) > 32768:
                raise CODEC.ProtocolError("oversized MUX transition response")
            end = transition_end(buffer)
            if end is not None:
                suffix = bytes(buffer[end:])
                self.mode = "mux"
                if suffix:
                    self.receive(suffix)
                break
            if AT.terminal_result(buffer) is not None:
                raise CODEC.ProtocolError("modem rejected MUX transition")
        if self.mode != "mux":
            raise TimeoutError("MUX transition timed out; no retry")
        self.establish_channels()

    def establish_channels(self):
        if self.mode != "mux":
            raise CODEC.ProtocolError("MUX mode has not been confirmed")
        for channel in CHANNELS:
            if self.core.states[channel] == "closed":
                self.core.open_channel(channel)
                self.wait(lambda: self.core.states[channel] == "open", 8)
        self.needs_reset = False

    def transact(self, channel, command, timeout):
        transaction = self.core.begin(channel, command, timeout)
        self.wait(lambda: transaction.terminal is not None, timeout)
        return self.core.result(channel)

    def guard_raw_transition(self, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if self.health_check:
                self.health_check()
            remaining = max(0, deadline - time.monotonic())
            if select.select([self.descriptor], [], [], min(remaining, 0.1))[0]:
                chunk = os.read(self.descriptor, 16384)
                if not chunk:
                    raise OSError("modem closed during raw transition guard")
                self.post_close_data.extend(chunk)
                if len(self.post_close_data) > 32768:
                    raise CODEC.ProtocolError("oversized post-close modem data")

    def close(self, style="cld", raw_guard_seconds=0):
        if style not in ("cld", "control-disc"):
            raise CODEC.ProtocolError("unsupported MUX close procedure")
        if type(raw_guard_seconds) is not int or raw_guard_seconds not in (0, 10, 20):
            raise CODEC.ProtocolError("unsupported raw transition guard")
        self.raw_guard_seconds = raw_guard_seconds
        if self.mode != "mux" or self.needs_reset or self.core.fault or self.core.pending:
            self.needs_reset = self.mode != "raw"
            return False
        try:
            for channel in reversed(CHANNELS[1:]):
                self.core.close_channel(channel)
                self.wait(lambda: self.core.states[channel] == "closed", 3)
            if style == "control-disc":
                self.core.close_channel(0)
                self.wait(lambda: self.core.states[0] == "closed", 3)
            else:
                self.core.close_requested = True
                self.core.frame(0, b"\xc3\x01")
                self.wait(lambda: self.core.closed, 3)
            self.mode = "restoring"
            self.guard_raw_transition(raw_guard_seconds)
            response, terminal = AT.transact(self.descriptor, "AT", 3, self.health_check)
            self.restore_response = response
            self.needs_reset = terminal != "OK"
            if not self.needs_reset:
                self.mode = "raw"
            return not self.needs_reset
        except (OSError, ValueError):
            self.needs_reset = True
            return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--execute", action="store_true")
    parser.add_argument("--evidence", type=Path)
    parser.add_argument("--close-style", choices=("cld", "control-disc"), default="cld")
    parser.add_argument("--raw-guard-seconds", type=int, choices=(0, 10, 20), default=0)
    arguments = parser.parse_args()
    if not arguments.execute:
        print(json.dumps({"hardware_access": False, "mode": "mux-dry-run", "channels": CHANNELS,
                          "activation": False, "ip_probe": False}))
        return 0
    if arguments.evidence is None:
        parser.error("--execute requires a new persistent --evidence file")
    AT.verify_identity(Path("/proc/cmdline").read_text())
    if os.geteuid() != 0:
        parser.error("run on the target as root")
    if subprocess.run(["systemctl", "-q", "is-active", "ModemManager.service"], check=False).returncode == 0:
        parser.error("stop ModemManager explicitly before MUX testing")
    modem = Path("/sys/module/pecm30_md_loader/parameters")
    parameters = Path("/sys/module/pecm30_dpmaif/parameters")

    def health():
        if (modem / "md_exceptions").read_text().strip() != "0":
            raise CODEC.ProtocolError("modem exception during MUX test")
        if (modem / "ccism_hs2_seen").read_text().strip() != "Y":
            raise CODEC.ProtocolError("modem has not reached HS2")
        if any((parameters / name).read_text().strip() != "N" for name in ("run", "probe", "faulted")):
            raise CODEC.ProtocolError("diagnostic requires idle, closed-gate DMA")

    health()
    descriptor = None
    transport = None
    result = {"activation": False, "ip_probe": False, "commands": []}
    with arguments.evidence.open("x", encoding="utf-8") as log:
        os.chmod(arguments.evidence, 0o600)
        try:
            descriptor = os.open("/dev/ccci_at", os.O_RDWR | os.O_NONBLOCK)
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
            AT.read_available(descriptor)
            transport = MuxTransport(descriptor, health)
            transport.enter()
            for channel in (1, 45):
                response, terminal = transport.transact(channel, "AT", 8)
                result["commands"].append({"channel": channel, "command": "AT", "terminal": terminal,
                                           "response": AT.printable(response)})
                if terminal != "OK":
                    raise CODEC.ProtocolError("MUX AT diagnostic failed")
            result["channels_established"] = dict(transport.core.states)
        except (OSError, ValueError) as error:
            result["error"] = type(error).__name__ + ": " + str(error)
        finally:
            result["close_style"] = arguments.close_style
            result["raw_guard_seconds"] = arguments.raw_guard_seconds
            result["raw_restored"] = transport.close(arguments.close_style, arguments.raw_guard_seconds) if transport else True
            result["cold_recovery_required"] = bool(transport and transport.needs_reset)
            if transport:
                result["switch_response_bytes"] = len(transport.switch_response)
                result["switch_response"] = AT.printable(transport.switch_response)
                result["last_payload"] = AT.printable(transport.core.last_payload)
                result["restore_response"] = AT.printable(transport.restore_response)
                result["post_close_data"] = AT.printable(bytes(transport.post_close_data))
                result["mode_after_close"] = transport.mode
            if descriptor is not None:
                os.close(descriptor)
            log.write(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2))
    return int(bool(result.get("error")) or not result["raw_restored"])


if __name__ == "__main__":
    raise SystemExit(main())
