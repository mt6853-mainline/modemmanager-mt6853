#!/usr/bin/env python3
"""Offline original-device basic MUX and EIF codecs; no modem or network I/O."""

from dataclasses import dataclass
import ipaddress
import re


CHANNELS = {"pttycmd4": 1, "pttynwcmd": 45, "pttynwurc": 44}
MAX_PAYLOAD = 512
FLAG = 0xF9
UIH = 0xEF
CONTROLS = {0x2F, 0x63, 0x43, 0x0F, UIH}


class ProtocolError(ValueError):
    pass


def fcs(data):
    checksum = 0xFF
    for value in data:
        checksum ^= value
        for bit_index in range(8):
            checksum = (checksum >> 1) ^ (0xE0 if checksum & 1 else 0)
    return checksum ^ 0xFF


@dataclass(frozen=True)
class Frame:
    channel: int
    control: int
    payload: bytes
    command: bool


class FrameStream:
    def __init__(self):
        self.buffer = bytearray()

    def feed(self, data):
        if not isinstance(data, bytes) or len(self.buffer) + len(data) > 32768:
            raise ProtocolError("oversized basic MUX stream")
        self.buffer.extend(data)
        frames = []
        while self.buffer:
            if self.buffer[0] != FLAG:
                raise ProtocolError("non-MUX data after mode switch")
            if len(self.buffer) < 2:
                break
            if self.buffer[1] == FLAG:
                del self.buffer[0]
                continue
            if len(self.buffer) < 4:
                break
            header_end = 4
            length = self.buffer[3] >> 1
            if not self.buffer[3] & 1:
                if len(self.buffer) < 5:
                    break
                header_end += 1
                length += self.buffer[4] << 7
            if length > MAX_PAYLOAD:
                raise ProtocolError("oversized basic MUX stream frame")
            required = header_end + length + 2
            if len(self.buffer) < required:
                break
            frames.append(decode_frame(bytes(self.buffer[:required])))
            del self.buffer[:required - 1]
        return frames


def encode_frame(channel, payload=b"", control=UIH, command=True):
    if (type(channel) is not int or not 0 <= channel <= 63 or
            type(control) is not int or (control & ~0x10) not in CONTROLS or
            type(command) is not bool or not isinstance(payload, bytes) or
            len(payload) > MAX_PAYLOAD):
        raise ProtocolError("invalid or oversized basic MUX frame")
    if (control & ~0x10) != UIH and payload:
        raise ProtocolError("control-frame payload is not supported")
    address = (channel << 2) | (int(command) << 1) | 1
    length = len(payload)
    length_bytes = bytes([(length << 1) | 1]) if length < 128 else bytes([
        (length & 127) << 1, length >> 7])
    header = bytes([address, control]) + length_bytes
    return bytes([FLAG]) + header + payload + bytes([fcs(header), FLAG])


def decode_frame(wire):
    if (not isinstance(wire, bytes) or not 6 <= len(wire) <= MAX_PAYLOAD + 7 or
            wire[0] != FLAG or wire[-1] != FLAG or not wire[1] & 1):
        raise ProtocolError("invalid or incomplete basic MUX framing")
    header_end = 4
    length = wire[3] >> 1
    if not wire[3] & 1:
        header_end += 1
        length += wire[4] << 7
        if length < 128:
            raise ProtocolError("noncanonical basic MUX length")
    if length > MAX_PAYLOAD or len(wire) != header_end + length + 2:
        raise ProtocolError("basic MUX length mismatch")
    if (wire[2] & ~0x10) not in CONTROLS:
        raise ProtocolError("unsupported basic MUX control")
    if (wire[2] & ~0x10) != UIH and length:
        raise ProtocolError("unexpected control-frame payload")
    if fcs(wire[1:header_end]) != wire[-2]:
        raise ProtocolError("basic MUX header FCS mismatch")
    return Frame(wire[1] >> 2, wire[2], wire[header_end:-2], bool(wire[1] & 2))


@dataclass(frozen=True)
class InterfaceUp:
    transport: int
    interface: int
    family: int
    address4: str | None
    address6: str | None
    reason: str


def parse_ifup(line):
    if (not isinstance(line, str) or len(line) > 512 or
            not line.startswith("+EIF:") or not line.isascii() or
            any(not 32 <= ord(character) <= 126 for character in line)):
        raise ProtocolError("invalid EIF line framing")
    fields = [field.strip(" ") for field in line[5:].split(",")]
    if (len(fields) not in (5, 6) or fields[1] != "ifup" or
            not re.fullmatch(r"(?:0|[1-9][0-9]{0,9})", fields[0]) or
            not re.fullmatch(r"[123]", fields[2])):
        raise ProtocolError("unsupported or malformed EIF event")
    transport = int(fields[0])
    family = int(fields[2], 16)
    if transport > 2147483647 or transport % 100 > 20 or len(fields) != (6 if family == 3 else 5):
        raise ProtocolError("invalid EIF interface or address count")
    address4 = None
    address6 = None
    try:
        if family & 1:
            address = ipaddress.IPv4Address(fields[3])
            if (int(address) >> 24 in (0, 127) or int(address) >> 24 >= 224 or
                    address.is_link_local):
                raise ProtocolError("EIF IPv4 is not usable unicast")
            address4 = str(address)
        if family & 2:
            value = fields[4 if family == 3 else 3]
            if not re.fullmatch(r"[0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){15}", value):
                raise ProtocolError("expected EIF sixteen-colon-octet IPv6")
            address = ipaddress.IPv6Address(bytes.fromhex(value.replace(":", "")))
            if address.is_unspecified or address.is_loopback or address.is_multicast:
                raise ProtocolError("EIF IPv6 is not usable unicast")
            address6 = str(address)
    except ipaddress.AddressValueError as error:
        raise ProtocolError("invalid EIF address") from error
    if not fields[-1] or len(fields[-1]) > 128:
        raise ProtocolError("invalid EIF reason")
    return InterfaceUp(transport, transport % 100, family, address4, address6, fields[-1])


def parse_interface_event(line):
    if not isinstance(line, str) or not line.startswith("+EIF:") or len(line) > 512:
        raise ProtocolError("invalid interface event")
    if not line.isascii() or any(not 32 <= ord(value) <= 126 for value in line):
        raise ProtocolError("invalid interface event encoding")
    fields = [field.strip(" ") for field in line[5:].split(",")]
    if len(fields) >= 2 and fields[1] == "ifup":
        event = parse_ifup(line)
        return "ifup", event.transport, event
    if (len(fields) != 3 or fields[1] not in ("ifdown", "mtu") or
            not re.fullmatch(r"(?:0|[1-9][0-9]{0,9})", fields[0])):
        raise ProtocolError("unsupported interface event")
    transport = int(fields[0])
    if transport > 2147483647 or transport % 100 > 20:
        raise ProtocolError("interface event outside driver range")
    if fields[1] == "mtu":
        if not re.fullmatch(r"[1-9][0-9]{1,3}", fields[2]) or not 68 <= int(fields[2]) <= 1500:
            raise ProtocolError("unsupported interface MTU")
        return "mtu", transport, int(fields[2])
    if not fields[2] or len(fields[2]) > 128:
        raise ProtocolError("invalid interface-down reason")
    return "ifdown", transport, fields[2]
