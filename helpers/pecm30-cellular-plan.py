#!/usr/bin/env python3
"""Plan/replay guarded PECM30 data bring-up offline; no hardware backend exists here."""

import argparse
import csv
from dataclasses import dataclass
import importlib.util
import ipaddress
import json
import math
from pathlib import Path
import re
import sys


SPEC = importlib.util.spec_from_file_location("pecm30_identity", Path(__file__).with_name("pecm30-identity.py"))
IDENTITY = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = IDENTITY
SPEC.loader.exec_module(IDENTITY)
NAMESPACE = "pecm30-cellular-probe"
BYTE_BUDGET = 65536
COMMAND_TIMEOUT = 8
PDP_COMMAND_TIMEOUT = 900
FINAL = re.compile(r"OK|ERROR|NO CARRIER|\+CME ERROR: [ -~]+")
ACTIVATED = re.compile(r"\+CGEV: ME PDN ACT ([0-9]+)(?:,\s*([0-9]+)(?:,\s*([0-9]+))?)?")
UNRELATED = ("+CEREG:", "+CGREG:", "+CREG:", "+CSQ:", "+CGATT:", "+EWIFIPDNACT:", "+EIF:", "+EDMFAPP:")


class PreparationError(ValueError):
    pass


def decimal(value, maximum=2147483647):
    if not re.fullmatch(r"(?:0|[1-9][0-9]{0,9})", value) or int(value) > maximum:
        raise PreparationError("invalid or out-of-range decimal field")
    return int(value)


def ipv4(value):
    try:
        address = ipaddress.IPv4Address(value)
    except ipaddress.AddressValueError as error:
        raise PreparationError("invalid IPv4 address") from error
    first = int(address) >> 24
    if first in (0, 127) or first >= 224 or address.is_link_local:
        raise PreparationError("IPv4 address is not usable unicast")
    return str(address)


def ipv6(value):
    address, separator, prefix = value.partition("/")
    octets = address.split(".")
    if len(octets) != 16:
        raise PreparationError("expected the vendor 16-octet dotted IPv6 format")
    packed = bytes(decimal(octet, 255) for octet in octets)
    normalized = ipaddress.IPv6Address(packed)
    if normalized.is_unspecified or normalized.is_multicast or normalized.is_loopback:
        raise PreparationError("invalid vendor IPv6 unicast address")
    return str(normalized) + (f"/{decimal(prefix, 128)}" if separator else "")


def prepare_commands():
    parameters = ("type=default;protocol=IPV4V6;roaming_protocol=IPV4V6;authtype=0;"
                  "carrier_enabled=1;max_conns=0;max_conns_time=0;wait_time=0;"
                  "bearer_bitmask=2147352575;inactive_timer=0")
    return ("AT+EDALLOW=1", "AT+EDALLOW=2,1", "AT+ECNCFG=1,0,,0", "AT+EAPNLOCK=1",
            "AT+EAPNSET", 'AT+EAPNSET="cmnet",1,"",""',
            f'AT+EAPNSET="cmnet",2,"{parameters}"', "AT+EAPNLOCK=0")


def activation_command():
    return 'AT+EAPNACT=1,"cmnet","default",0'


def command_timeout(command):
    return PDP_COMMAND_TIMEOUT if command.startswith(("AT+EAPNACT=", "AT+EPDN=")) else COMMAND_TIMEOUT


@dataclass(frozen=True)
class Reply:
    lines: tuple
    terminal: str | None

    def require_ok(self):
        if self.terminal is None:
            raise TimeoutError("AT response incomplete; channel resynchronization required")
        if self.terminal != "OK":
            cause = re.fullmatch(r"\+CME ERROR: ([0-9]{1,10})", self.terminal)
            detail = f"CME {cause.group(1)}" if cause else "non-OK final result"
            raise PreparationError(f"AT rejected command ({detail}); no retry")


def parse_reply(command, wire):
    if not isinstance(wire, str) or len(wire) > 32768:
        raise PreparationError("invalid or oversized AT response")
    if not wire.isascii() or any(not 32 <= ord(character) <= 126 and character not in "\r\n"
                                 for character in wire):
        raise PreparationError("invalid AT response encoding")
    lines = wire.split("\n")
    partial = lines.pop()
    terminal = None
    data = []
    for raw in lines:
        line = raw.removesuffix("\r").strip(" ")
        if "\r" in line or len(line) > 2048:
            raise PreparationError("invalid AT response framing")
        if not line:
            continue
        if line.startswith(UNRELATED):
            continue
        if terminal is not None:
            raise PreparationError("data after AT final result is ambiguous")
        if line == command:
            continue
        if FINAL.fullmatch(line):
            terminal = line
        else:
            data.append(line)
    if partial:
        if terminal is not None:
            raise PreparationError("partial data after AT final result")
        terminal = None
    return Reply(tuple(data), terminal)


def activated_aids(reply):
    reply.require_ok()
    aids = []
    for line in reply.lines:
        match = ACTIVATED.fullmatch(line)
        if not match:
            raise PreparationError("unexpected activation response")
        aid = decimal(match.group(1))
        for optional in match.groups()[1:]:
            if optional is not None:
                decimal(optional)
        if aid in aids:
            raise PreparationError("duplicate activated AID")
        aids.append(aid)
    if not aids:
        raise PreparationError("OK without an activated PDN is not success")
    return aids


def epdn_rows(reply, aid):
    reply.require_ok()
    rows = []
    for line in reply.lines:
        if not line.startswith("+EPDN:"):
            raise PreparationError("unexpected EPDN response")
        try:
            fields = next(csv.reader([line[len("+EPDN:"):].strip()], skipinitialspace=True, strict=True))
        except csv.Error as error:
            raise PreparationError("invalid EPDN CSV framing") from error
        if len(fields) < 2 or decimal(fields[0]) != aid:
            raise PreparationError("EPDN AID mismatch")
        if fields[1] == "err":
            raise PreparationError("EPDN returned an explicit error")
        rows.append(fields[1:])
    if not rows:
        raise PreparationError("missing EPDN intermediate result")
    return rows


@dataclass(frozen=True)
class Binding:
    aid: int
    transport: int
    interface: int
    mtu: int
    address: str
    address6: str | None


def parse_binding(reply, aid):
    rows = epdn_rows(reply, aid)
    if len(rows) != 1 or len(rows[0]) not in (6, 7) or rows[0][0] != "new":
        raise PreparationError("first binding must be one new PDN, not an update")
    _, rat, transport, mtu, family, *addresses = rows[0]
    if decimal(rat) != 1:
        raise PreparationError("first probe only supports the cellular RAT=1 path")
    transport = decimal(transport)
    interface = transport % 100
    if interface > 20:
        raise PreparationError("MD-assigned interface is outside driver range")
    family = decimal(family)
    if family not in (1, 3) or len(addresses) != (2 if family == 3 else 1):
        raise PreparationError("first probe requires a validated IPv4 address")
    return Binding(aid, transport, interface, decimal(mtu, 65535), ipv4(addresses[0]),
                   ipv6(addresses[1]) if family == 3 else None)


def parse_addresses(reply, binding):
    address4 = None
    addresses6 = []
    for fields in epdn_rows(reply, binding.aid):
        if len(fields) != 3 or fields[0] != "addr":
            raise PreparationError("unexpected address row")
        family = decimal(fields[1])
        if family == 1 and address4 is None:
            address4 = ipv4(fields[2])
        elif family == 5 and len(addresses6) < 2:
            if fields[2] == ".".join(["0"] * 16) + "/0":
                if binding.address6 is not None or addresses6:
                    raise PreparationError("absent IPv6 sentinel conflicts with assigned IPv6")
                addresses6.append(None)
                continue
            if None in addresses6:
                raise PreparationError("assigned IPv6 follows an absent-address sentinel")
            address6 = ipv6(fields[2])
            if address6 in addresses6:
                raise PreparationError("duplicate IPv6 address row")
            addresses6.append(address6)
        else:
            raise PreparationError("unsupported or duplicate address row")
    if address4 != binding.address:
        raise PreparationError("EPDN address changed or lacks IPv4")
    return address4


def parse_mtu(reply, binding):
    values = {}
    for fields in epdn_rows(reply, binding.aid):
        if len(fields) != 3 or fields[0] != "mtu":
            raise PreparationError("unexpected MTU row")
        family = decimal(fields[1])
        mtu = decimal(fields[2], 65535)
        if family not in (1, 2) or family in values or mtu == 0:
            raise PreparationError("unsupported or duplicate MTU row")
        values[family] = mtu
    mtu = values.get(1, 0)
    if not 68 <= mtu <= 1500 or binding.mtu not in (0, mtu):
        raise PreparationError("IPv4 MTU is absent, changed or outside driver limits")
    return mtu


def parse_contrdp_mtu(reply, binding):
    reply.require_ok()
    if len(reply.lines) != 1 or not reply.lines[0].startswith("+CGCONTRDP:"):
        raise PreparationError("expected one unambiguous CGCONTRDP context")
    try:
        fields = next(csv.reader([reply.lines[0][len("+CGCONTRDP:"):].strip()],
                                 skipinitialspace=True, strict=True))
    except csv.Error as error:
        raise PreparationError("invalid CGCONTRDP CSV framing") from error
    if (not 12 <= len(fields) <= 24 or decimal(fields[0]) != binding.aid or
            fields[2].lower() not in ("cmnet", "cmnet.mnc000.mcc460.gprs")):
        raise PreparationError("CGCONTRDP context/APN mismatch or missing MTU")
    decimal(fields[1], 255)
    octets = fields[3].split(".")
    if len(octets) not in (4, 8) or ipv4(".".join(octets[:4])) != binding.address:
        raise PreparationError("CGCONTRDP IPv4 differs from EPDN binding")
    if len(octets) == 8:
        try:
            ipaddress.IPv4Network("0.0.0.0/" + ".".join(octets[4:]))
        except ValueError as error:
            raise PreparationError("invalid CGCONTRDP subnet mask") from error
    mtu = decimal(fields[11], 65535)
    if not 68 <= mtu <= 1500 or binding.mtu not in (0, mtu):
        raise PreparationError("CGCONTRDP IPv4 MTU is absent, changed or outside driver limits")
    return mtu


def validate_mtu_policy(policy):
    if (not isinstance(policy, dict) or type(policy.get("mtu")) is not int or
            not 68 <= policy["mtu"] <= 1500):
        raise PreparationError("invalid MTU policy value")
    if policy.get("origin") == "official-ccmni-host-default":
        if policy["mtu"] != 1500 or policy.get("network_reported") is not False:
            raise PreparationError("host MTU policy must not claim network negotiation")
    elif policy.get("origin") in ("netagent-eif", "epdn-mtu", "cgcontrdp-mtu"):
        if policy.get("network_reported") is not True:
            raise PreparationError("modem MTU provenance missing")
    else:
        raise PreparationError("unknown MTU policy origin")
    return policy


def network_commands(interface, source, target, mtu):
    return [
        ["ip", "-n", NAMESPACE, "link", "set", "dev", interface, "mtu", str(mtu)],
        ["ip", "-n", NAMESPACE, "address", "add", f"{source}/32", "dev", interface],
        ["ip", "-n", NAMESPACE, "link", "set", "dev", interface, "up"],
        ["ip", "-n", NAMESPACE, "route", "add", f"{target}/32", "dev", interface, "src", source],
    ]


def probe_command(interface, target):
    return ["ip", "netns", "exec", NAMESPACE, "ping", "-4", "-n", "-c", "3", "-s", "16",
            "-e", "6853", "-W", "1", "-I", interface, target]


class ReplayBackend:
    def __init__(self, recording):
        if not isinstance(recording, dict) or recording.get("synthetic") is not True:
            raise PreparationError("replay requires explicitly synthetic hardware outcomes")
        self.recording = recording
        self.steps = iter(recording.get("at", []))
        self.calls = []

    def perform(self, operation, timeout, **arguments):
        self.calls.append({"operation": operation, "timeout": timeout, **arguments})
        if operation == self.recording.get("fail_operation"):
            raise PreparationError(f"injected {operation} failure")
        if operation == "preflight":
            return self.recording["preflight"]
        if operation == "at":
            step = next(self.steps, None)
            if not isinstance(step, dict) or step.get("command") != arguments["command"]:
                raise PreparationError("AT transcript command mismatch or exhausted")
            elapsed = step.get("elapsed", 0)
            if not isinstance(elapsed, (int, float)) or not math.isfinite(elapsed) or elapsed < 0:
                raise PreparationError("invalid recorded AT elapsed time")
            if elapsed > timeout:
                raise TimeoutError("recorded AT deadline exceeded; no retry")
            return step.get("response", "")
        if operation == "probe":
            return self.recording["probe"]
        if operation == "resolve_ipv4_mtu":
            return {"ok": True, **self.recording["ipv4_mtu_policy"]}
        if operation == "finish_replay" and next(self.steps, None) is not None:
            raise PreparationError("unconsumed AT transcript entries")
        return {"ok": True, "idle": operation == "stop_dma"}


class Session:
    def __init__(self, backend, target, netif=0):
        self.backend = backend
        self.target = ipv4(target)
        if type(netif) is not int or not 0 <= netif <= 20:
            raise PreparationError("invalid loaded driver interface index")
        self.netif = netif
        self.interface = f"ccmni{netif}"
        self.aids = []
        self.activation_uncertain = False
        self.channel_synchronized = True
        self.apn_locked = False
        self.isolated = False
        self.dma_touched = False
        self.cleanup_errors = []
        self.started = False
        self.cleaned = False
        self.mtu_policy = None

    def operation(self, name, **arguments):
        result = self.backend.perform(name, COMMAND_TIMEOUT, **arguments)
        if not isinstance(result, dict) or result.get("ok") is not True:
            raise PreparationError(f"{name} was not confirmed")
        return result

    def at(self, command):
        try:
            reply = parse_reply(command, self.backend.perform("at", command_timeout(command), command=command))
            self.channel_synchronized = reply.terminal is not None
            return reply
        except (ValueError, OSError, TimeoutError):
            self.channel_synchronized = False
            raise

    def preflight(self):
        snapshot = self.backend.perform("preflight", COMMAND_TIMEOUT)
        try:
            IDENTITY.parse_cmdline(snapshot.get("cmdline", ""))
        except IDENTITY.IdentityError as error:
            raise PreparationError("target serial identity is unavailable or ambiguous") from error
        for field in ("hs2", "home_registered", "attached", "exclusive_at", "unmanaged",
                      "fresh_driver", "source_binding_supported", "icmp_only_guard"):
            if snapshot.get(field) is not True:
                raise PreparationError(f"preflight lacks {field}")
        for field in ("exceptions", "tx_bytes", "rx_bytes"):
            if type(snapshot.get(field)) is not int or snapshot[field] != 0:
                raise PreparationError(f"preflight nonzero/invalid {field}")
        for field in ("driver_run", "probe_armed", "faulted"):
            if snapshot.get(field) is not False:
                raise PreparationError(f"preflight unsafe/invalid {field}")
        if (type(snapshot.get("netif")) is not int or snapshot["netif"] != self.netif or
                snapshot.get("probe_target") != self.target or snapshot.get("probe_source") != "0.0.0.0"):
            raise PreparationError("driver interface/target differs from the plan")

    def prepare(self):
        self.preflight()
        self.isolated = True
        self.operation("isolate", interface=self.interface, namespace=NAMESPACE,
                       disable_ipv6=True, forwarding=False, default_route=False, dns=False)
        self.dma_touched = True
        self.operation("start_dma", gate_closed=True)
        for command in prepare_commands():
            if command == "AT+EAPNLOCK=1":
                self.apn_locked = True
            reply = self.at(command)
            reply.require_ok()
            if reply.lines:
                raise PreparationError("unexpected APN setup intermediate result")
            if command == "AT+EAPNLOCK=0":
                self.apn_locked = False
        self.activation_uncertain = True
        reply = self.at(activation_command())
        for line in reply.lines:
            match = ACTIVATED.fullmatch(line)
            if match:
                aid = decimal(match.group(1))
                if aid not in self.aids:
                    self.aids.append(aid)
        if reply.terminal is not None and not reply.lines:
            self.activation_uncertain = reply.terminal == "OK"
        aids = activated_aids(reply)
        self.activation_uncertain = False
        if len(aids) != 1:
            raise PreparationError("multiple PDNs require separate validation; stopping")
        aid = aids[0]
        binding = parse_binding(self.at(f'AT+EPDN={aid},"ifst",20'), aid)
        if binding.interface != self.netif:
            raise PreparationError("MD interface differs from loaded ccmni; never guess/rebind")
        source = parse_addresses(self.at(f'AT+EPDN={aid},"addr"'), binding)
        if binding.address6 is None and binding.mtu == 0:
            policy = self.operation("resolve_ipv4_mtu", interface=self.interface,
                                    transport=binding.transport, address=source)
            if policy.get("origin") not in ("official-ccmni-host-default", "netagent-eif"):
                raise PreparationError("IPv4 MTU policy lacks kernel/NetAgent provenance")
            self.mtu_policy = validate_mtu_policy({key: value for key, value in policy.items() if key != "ok"})
        else:
            mtu_reply = self.at(f'AT+EPDN={aid},"mtu"')
            if mtu_reply.terminal == "ERROR" and not mtu_reply.lines:
                mtu = parse_contrdp_mtu(self.at(f"AT+CGCONTRDP={aid}"), binding)
                origin = "cgcontrdp-mtu"
            else:
                mtu = parse_mtu(mtu_reply, binding)
                origin = "epdn-mtu"
            self.mtu_policy = validate_mtu_policy({"mtu": mtu, "origin": origin, "network_reported": True})
        if source == self.target:
            raise PreparationError("source and target must differ")
        self.operation("bind_source", address=source, transport=binding.transport,
                       address6=binding.address6, arm=False)
        self.operation("configure", commands=network_commands(self.interface, source, self.target,
                                                              self.mtu_policy["mtu"]), mtu_policy=self.mtu_policy)
        return binding

    def probe(self):
        self.operation("arm_probe", seconds=10, byte_budget=BYTE_BUDGET)
        counters = self.backend.perform("probe", 6, command=probe_command(self.interface, self.target))
        for name in ("tx_packets", "tx_bytes", "tx_reclaimed", "net_rx_packets", "net_rx_bytes",
                     "rx_bytes", "ping_replies", "interrupts", "exceptions"):
            if type(counters.get(name)) is not int or counters[name] < 0:
                raise PreparationError("missing or invalid final probe counters")
        transmitted = counters["tx_packets"]
        received = counters["net_rx_packets"]
        if (not 1 <= received <= transmitted <= 3 or counters["tx_bytes"] != transmitted * 44 or
                counters["tx_reclaimed"] != transmitted or counters["ping_replies"] != received or
                counters["net_rx_bytes"] != received * 44 or
                not received * 44 <= counters["rx_bytes"] < BYTE_BUDGET - counters["tx_bytes"] or
                counters["exceptions"] != 0 or counters.get("faulted") is not False):
            raise PreparationError("probe lacks bounded replies/completions or hit a safety limit")
        return {"requests": transmitted, "replies": received,
                "irq_observed": counters["interrupts"] > 0}

    def cleanup(self):
        if self.cleaned:
            return
        self.cleaned = True
        if self.dma_touched:
            for operation in ("close_gate", "link_down"):
                try:
                    self.operation(operation, interface=self.interface)
                except (ValueError, OSError, TimeoutError) as error:
                    self.cleanup_errors.append(str(error))
        for aid in tuple(reversed(self.aids)):
            if not self.channel_synchronized:
                break
            try:
                reply = self.at(f"AT+EAPNACT=0,{aid},1")
                reply.require_ok()
                if reply.lines != (f"+CGEV: ME PDN DEACT {aid}",):
                    raise PreparationError("deactivation AID acknowledgement missing/mismatched")
                self.aids.remove(aid)
            except (ValueError, OSError, TimeoutError) as error:
                self.cleanup_errors.append(str(error))
        if self.apn_locked and self.channel_synchronized:
            try:
                reply = self.at("AT+EAPNLOCK=0")
                reply.require_ok()
                if reply.lines:
                    raise PreparationError("ambiguous APN unlock acknowledgement")
                self.apn_locked = False
            except (ValueError, OSError, TimeoutError) as error:
                self.cleanup_errors.append(str(error))
        if self.dma_touched:
            try:
                result = self.operation("stop_dma", interface=self.interface)
                if result.get("idle") is not True:
                    raise PreparationError("DMA idle not confirmed; keep owner/buffers")
                self.dma_touched = False
            except (ValueError, OSError, TimeoutError) as error:
                self.cleanup_errors.append(str(error))
        if self.isolated and not (self.dma_touched or self.aids or self.activation_uncertain or self.apn_locked):
            try:
                self.operation("release_isolation", namespace=NAMESPACE, keep_interface_down=True)
                self.isolated = False
            except (ValueError, OSError, TimeoutError) as error:
                self.cleanup_errors.append(str(error))

    def run(self, probe=True):
        if type(probe) is not bool:
            raise PreparationError("probe selection must be explicit boolean")
        if self.started:
            raise PreparationError("session is single-use; no automatic retry")
        self.started = True
        result = {"mode": "offline-replay", "hardware_verified": False, "real_ip_tested": False}
        try:
            binding = self.prepare()
            self.operation("verify_preprobe", interface=self.interface, address=binding.address)
            result["preprobe_ready"] = True
            if probe:
                result["simulated_probe"] = self.probe()
        except (ValueError, OSError, TimeoutError, KeyError, TypeError) as error:
            result["error"] = str(error) if isinstance(error, (PreparationError, TimeoutError)) else "invalid replay input"
        finally:
            self.cleanup()
        if "error" not in result and not self.cleanup_errors:
            try:
                self.operation("finish_replay")
            except PreparationError as error:
                result["error"] = str(error)
        result.update({"cleanup_errors": self.cleanup_errors, "pending_aids": self.aids,
                       "mtu_policy": self.mtu_policy,
                       "activation_uncertain": self.activation_uncertain, "apn_locked": self.apn_locked,
                       "retain_dma_owner": self.dma_touched, "retain_isolation": self.isolated,
                       "channel_resync_required": not self.channel_synchronized})
        result["replay_passed"] = not (result.get("error") or self.cleanup_errors or self.aids or
                                      self.activation_uncertain or self.apn_locked or self.dma_touched or self.isolated)
        return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--replay", type=Path, help="synthetic JSON transcript; never opens a modem")
    arguments = parser.parse_args()
    if arguments.replay is None:
        print(json.dumps({"mode": "offline-plan", "hardware_verified": False, "prepare_at": prepare_commands(),
                          "activate_at": activation_command(), "ifst": 20, "packets": 3, "payload": 16,
                          "pdp_command_timeout": PDP_COMMAND_TIMEOUT,
                          "probe_id": 6853, "seconds": 10, "byte_budget": BYTE_BUDGET,
                          "live_backend": False}, indent=2))
        return 0
    try:
        with arguments.replay.open("rb") as stream:
            data = stream.read(1048577)
        if len(data) > 1048576:
            raise PreparationError("oversized replay file")
        recording = json.loads(data)
        backend = ReplayBackend(recording)
        result = Session(backend, recording["target"], recording.get("netif", 0)).run()
        print(json.dumps({**result, "actions": backend.calls}, indent=2))
        return 0 if result["replay_passed"] else 1
    except (ValueError, OSError, KeyError, TypeError, AttributeError):
        parser.exit(1, "Invalid offline replay input; no hardware access occurred.\n")


if __name__ == "__main__":
    raise SystemExit(main())
