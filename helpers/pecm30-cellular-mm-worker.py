#!/usr/bin/env python3
"""MM-owned native-port bearer backend; IP gate stays closed, no raw AT or resets."""

import argparse
import base64
from collections import deque
import importlib.util
import ipaddress
import json
import os
from pathlib import Path
import re
import select
import signal
import stat
import sys
import time
import uuid


SPEC = importlib.util.spec_from_file_location("pecm30_mm_prepare", Path(__file__).with_name("pecm30-cellular-mux-prepare.py"))
PREPARE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PREPARE)
DEVICE = PREPARE.DEVICE
PLAN = PREPARE.PLAN
MUX = PREPARE.MUX


def encode(value):
    return base64.b64encode(value.encode("ascii")).decode("ascii")


def decode(value):
    if len(value) > 44000:
        raise PLAN.PreparationError("oversized MM transport record")
    return base64.b64decode(value, validate=True).decode("ascii")


def validate_binding(value, serial=None):
    fields = value.split(":")
    if serial is None:
        try:
            serial = PLAN.IDENTITY.read_serial()
        except PLAN.IDENTITY.IdentityError as error:
            raise PLAN.PreparationError("APN receipt requires a valid target serial") from error
    if (len(fields) != 5 or fields[1] != serial or
            str(uuid.UUID(fields[0])) != fields[0] or
            any(not re.fullmatch(r"[1-9][0-9]{0,19}", number) or int(number) >= 2**64
                for number in fields[2:])):
        raise PLAN.PreparationError("invalid APN physical binding receipt")
    return value


def physical_binding():
    try:
        serial = PLAN.IDENTITY.read_serial()
    except PLAN.IDENTITY.IdentityError as error:
        raise PLAN.PreparationError("APN receipt requires a valid target serial") from error
    boot = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
    modules = [Path("/sys/module") / name for name in ("pecm30_md_resource_owner", "pecm30_md_loader")]
    metadata = [module.lstat() for module in modules]
    if any(not stat.S_ISDIR(item.st_mode) or item.st_uid != 0 for item in metadata):
        raise PLAN.PreparationError("untrusted APN modem incarnation")
    generation = (modules[0] / "parameters/generation").read_text().strip()
    if (modules[1] / "parameters/md_exceptions").read_text().strip() != "0":
        raise PLAN.PreparationError("APN receipt cannot authorize an exceptioned modem")
    return validate_binding(f"{boot}:{serial}:{metadata[0].st_ino}:{metadata[1].st_ino}:{generation}", serial)


def native_command_allowed(command):
    return bool(re.fullmatch(
        r'AT(?:\+(?:CPIN\?|CEREG\?|CGATT\?|EDALLOW=(?:1|2,1)|ECNCFG=1,0,,0|EIFCONFIG=3|'
        r'EAPNACT=(?:1,"cmnet","default",0|0,[1-9][0-9]*,1)|'
        r'EPDN=[1-9][0-9]*,"(?:ifst",20|addr")|EIF=100,"ifst","(?:up",[13]|down",0)))?',
        command))


class MMTransport:
    def __init__(self, health, event, emit=print, clock=time.monotonic, binding_loader=None):
        self.core = self
        self.health = health
        self.event = event
        self.emit = emit
        self.clock = clock
        self.pending = {}
        self.lines = deque()
        self.buffer = bytearray()
        self.cancelled = False
        self.disconnect_requested = False
        self.binding_loader = binding_loader or physical_binding
        self.apn_binding = None

    def require_apn(self):
        if self.apn_binding is None or self.binding_loader() != self.apn_binding:
            raise PLAN.PreparationError("missing or stale shared APN preparation receipt")

    def wait_apn(self):
        deadline = self.clock() + 8
        while self.apn_binding is None:
            if self.cancelled or self.disconnect_requested:
                raise PLAN.PreparationError("MM cancelled before shared APN preparation")
            if self.clock() >= deadline:
                raise TimeoutError("MM did not provide shared APN preparation; no AT or DMA allowed")
            self.pump()
        self.require_apn()

    def healthy(self):
        if any(transaction.terminal is None and self.clock() >= transaction.deadline
               for transaction in self.pending.values()):
            raise TimeoutError("MM AT transaction incomplete; no retry")

    def begin(self, channel, command, timeout):
        self.require_apn()
        self.healthy()
        if (channel not in (1, 45) or channel in self.pending or not command.startswith("AT") or
                not command.isascii() or any(not 32 <= ord(value) <= 126 for value in command) or
                len(command) > 511 or not 0 < timeout <= 900 or not native_command_allowed(command)):
            raise PLAN.PreparationError("invalid or competing MM AT request")
        transaction = MUX.Transaction(command, self.clock() + timeout + 5)
        self.pending[channel] = transaction
        self.emit(f"AT\t{channel}\t{int(timeout)}\t{encode(command)}", flush=True)
        return transaction

    def result(self, channel):
        self.require_apn()
        self.healthy()
        transaction = self.pending.get(channel)
        if transaction is None or transaction.terminal is None:
            raise PLAN.PreparationError("MM AT response is not complete")
        del self.pending[channel]
        return bytes(transaction.response), transaction.terminal

    def feed(self, line):
        fields = line.split("\t")
        if fields == ["CANCEL"]:
            self.cancelled = True
            self.disconnect_requested = True
            return
        if fields == ["DISCONNECT"]:
            self.disconnect_requested = True
            return
        if fields[0] == "APN_READY":
            if self.apn_binding is not None or len(fields) != 4 or fields[1:3] != ["cmnet", "1"]:
                raise PLAN.PreparationError("duplicate or incompatible shared APN receipt")
            binding = decode(fields[3])
            if encode(binding) != fields[3]:
                raise PLAN.PreparationError("noncanonical shared APN receipt")
            binding = validate_binding(binding)
            if self.binding_loader() != binding:
                raise PLAN.PreparationError("shared APN receipt belongs to another modem incarnation")
            self.apn_binding = binding
            return
        self.require_apn()
        if len(fields) not in (3, 4) or fields[1] not in ("1", "44", "45"):
            raise PLAN.PreparationError("invalid MM transport record")
        channel = int(fields[1])
        if fields[0] == "URC" and len(fields) == 3:
            value = decode(fields[2]).strip("\r\n")
            if len(value) > 512 or any(not 32 <= ord(character) <= 126 for character in value):
                raise PLAN.PreparationError("invalid MM unsolicited line")
            transaction = self.pending.get(channel)
            if value.startswith("+CGEV: ME PDN ") and channel == 1 and transaction is not None:
                if not transaction.command.startswith("AT+EAPNACT="):
                    raise PLAN.PreparationError("PDN lifecycle changed outside the owned transaction")
                transaction.response.extend(value.encode("ascii") + b"\r\n")
            else:
                self.event(channel, value)
            return
        if fields[0] == "RESULT" and len(fields) == 4 and fields[2] == "TRANSPORT_ERROR":
            if channel not in self.pending:
                raise PLAN.PreparationError("transport error for an unowned MM transaction")
            raise TimeoutError("MM transport failed without a synchronized AT terminal")
        if fields[0] != "RESULT" or len(fields) != 4 or not PLAN.FINAL.fullmatch(fields[2]):
            raise PLAN.PreparationError("invalid MM AT completion")
        transaction = self.pending.get(channel)
        if transaction is None or transaction.terminal is not None:
            raise PLAN.PreparationError("unowned or duplicate MM completion")
        body = decode(fields[3])
        wire = bytes(transaction.response) + body.encode("ascii") + b"\r\n" + fields[2].encode("ascii") + b"\r\n"
        if len(wire) > 32768:
            raise PLAN.PreparationError("oversized MM response")
        transaction.response = bytearray(wire)
        transaction.terminal = fields[2]

    def pump(self, timeout=0.1):
        self.healthy()
        if not self.lines and select.select([sys.stdin.fileno()], [], [], timeout)[0]:
            block = os.read(sys.stdin.fileno(), 8192)
            if not block:
                raise EOFError("MM closed its owned transport")
            self.buffer.extend(block)
            if len(self.buffer) > 65536:
                raise PLAN.PreparationError("MM transport buffer overflow")
            while b"\n" in self.buffer:
                line, _, remainder = self.buffer.partition(b"\n")
                self.buffer = bytearray(remainder)
                self.lines.append(line.decode("ascii"))
        while self.lines:
            self.feed(self.lines.popleft())
        if self.apn_binding is not None:
            self.require_apn()
            self.health()

    def wait(self, predicate, timeout):
        deadline = self.clock() + timeout + 1
        while not predicate():
            if self.clock() >= deadline:
                raise TimeoutError("MM/NetAgent state did not settle")
            self.pump()

    def transact(self, channel, command, timeout):
        transaction = self.begin(channel, command, timeout)
        self.wait(lambda: transaction.terminal is not None, timeout + 5)
        return self.result(channel)


class NativeBackend(PREPARE.MuxDeviceBackend):
    def __init__(self, evidence):
        super().__init__("1.1.1.1", evidence)
        self.mux = MMTransport(self.health, self.event)
        self.owns_interface = False
        self.channel_synchronized = True
        self.apn_locked = False
        self.activation_uncertain = False
        self.connected = False

    def owned_command(self, arguments):
        self.mux.require_apn()
        return DEVICE.command(arguments)

    def owned_operation(self, operation, **arguments):
        self.mux.require_apn()
        return DEVICE.DeviceBackend.perform(self, operation, 8, **arguments)

    def transport_health(self):
        self.mux.require_apn()
        if self.dma_started and not int(DEVICE.status_fields(DEVICE.read_parameter("status")).get("md_pit_init", "0"), 16) & 0x80:
            raise PLAN.PreparationError("MD receive initialization was lost; no PDP activation is safe")
        super().transport_health()

    def event(self, channel, line):
        if line.startswith("+CGEV:"):
            if not self.tearing_down and ("DEACT" in line or "DETACH" in line):
                raise PLAN.PreparationError("network terminated the native bearer")
            if not self.tearing_down and "PDN ACT" in line:
                self.activation_uncertain = True
                raise PLAN.PreparationError("unowned PDN activation indication")
            return
        super().event(channel, line)

    def address_snapshot(self, event, up=True):
        snapshot = json.loads(DEVICE.command(["ip", "-j", "address", "show", "dev", "ccmni0"]))
        if (len(snapshot) != 1 or ("UP" in snapshot[0].get("flags", [])) != up or
                up and not any(address.get("family") == "inet" and address.get("local") == event.address4 and
                               address.get("prefixlen") == 32 for address in snapshot[0].get("addr_info", []))):
            raise PLAN.PreparationError("native NetAgent kernel state does not match")
        if up and event.address6 is not None and not any(
                address.get("family") == "inet6" and address.get("local") == event.address6 and
                address.get("prefixlen") == 64 and not set(address.get("flags", [])).intersection(("tentative", "dadfailed"))
                for address in snapshot[0].get("addr_info", [])):
            raise PLAN.PreparationError("native NetAgent link-local address was not applied")
        return snapshot

    def configure_ifup(self, event):
        if (self.tearing_down or not self.owns_interface or not self.dma_started or
                event.transport != 100 or event.interface != 0 or
                not (event.family == 1 and event.address6 is None or event.family == 3 and
                     event.address6 is not None and ipaddress.IPv6Address(event.address6).is_link_local) or
                not event.address4 or DEVICE.read_parameter("lhif_mapping") != "Y"):
            raise PLAN.PreparationError("native bearer requires the validated IPv4-only netif0 path")
        if self.ifup is not None:
            if event != self.ifup:
                raise PLAN.PreparationError("NetAgent address changed during the owned bearer")
            return False
        self.ifup = event
        self.owned_command(["ip", "link", "set", "ccmni0", "down"])
        self.owned_command(["ip", "address", "replace", f"{event.address4}/32", "dev", "ccmni0"])
        if event.address6 is not None:
            prefix = "net.ipv6.conf.ccmni0"
            self.owned_command(["sysctl", "-qw", f"{prefix}.addr_gen_mode=1", f"{prefix}.accept_ra=0",
                            f"{prefix}.autoconf=0", f"{prefix}.accept_dad=0",
                            f"{prefix}.router_solicitations=0", f"{prefix}.disable_ipv6=0"])
            self.owned_command(["ip", "-6", "address", "replace", f"{event.address6}/64", "dev", "ccmni0",
                            "nodad", "noprefixroute"])
        self.owned_command(["ip", "link", "set", "ccmni0", "up"])
        snapshot = self.address_snapshot(event)
        (self.evidence / "netagent-ifup.json").write_text(json.dumps(snapshot, indent=2))
        return True

    def service_events(self):
        if self.servicing:
            return
        self.servicing = True
        try:
            if self.auxiliary is not None:
                if self.auxiliary.terminal is None:
                    return
                transaction = self.auxiliary
                self.auxiliary = None
                wire, terminal = self.mux.result(45)
                reply = PLAN.parse_reply(transaction.command, wire.decode("ascii"))
                if reply.lines:
                    raise PLAN.PreparationError("ambiguous native NetAgent acknowledgement")
                if self.auxiliary_kind == "ifup":
                    reply.require_ok()
                    self.up_acknowledged = True
                else:
                    if not self.tearing_down or not self.ifdown_seen or self.active_aid is None:
                        raise PLAN.PreparationError("unowned native NetAgent down acknowledgement")
                    if terminal != "+CME ERROR: 5636":
                        reply.require_ok()
                    self.down_ack_terminal = terminal
                    self.down_acknowledged = terminal == "OK"
                self.log.write(json.dumps({"netagent_command": transaction.command, "terminal": terminal}) + "\n")
                self.log.flush()
            while self.interface_events:
                kind, transport, value = self.interface_events.popleft()
                if kind == "ifup":
                    if not self.configure_ifup(value):
                        continue
                    direction, family = "up", value.family
                else:
                    if self.ifup is None or transport != self.ifup.transport:
                        raise PLAN.PreparationError("native NetAgent transport changed")
                    if kind == "mtu":
                        if self.mtu_policy is not None and self.mtu_policy["mtu"] != value:
                            raise PLAN.PreparationError("native bearer MTU changed after reporting it to MM")
                        self.owned_command(["ip", "link", "set", "ccmni0", "mtu", str(value)])
                        self.netagent_mtu = value
                        continue
                    if not self.tearing_down:
                        raise PLAN.PreparationError("unexpected native bearer interface down")
                    self.owned_command(["ip", "link", "set", "ccmni0", "down"])
                    self.address_snapshot(self.ifup, up=False)
                    self.ifdown_seen = True
                    direction, family = "down", 0
                self.auxiliary_kind = kind
                self.auxiliary = self.mux.begin(45, f'AT+EIF={transport},"ifst","{direction}",{family}', 8)
                break
        finally:
            self.servicing = False

    def at(self, text, timeout):
        try:
            response = super().at(text, timeout)
            self.channel_synchronized = True
            return response
        except (TimeoutError, EOFError):
            self.channel_synchronized = False
            raise

    def checkpoint(self):
        if self.mux.cancelled or self.mux.disconnect_requested:
            raise PLAN.PreparationError("MM cancelled the connection; cleaning up without retry")

    def reply(self, command):
        self.checkpoint()
        reply = PLAN.parse_reply(command, self.at(command, PLAN.command_timeout(command)))
        reply.require_ok()
        return reply

    def preflight_native(self):
        marker = Path("/run/pecm30-gsm-mux/ready.json")
        metadata = marker.stat()
        if metadata.st_uid != 0 or metadata.st_mode & 0o077:
            raise PLAN.PreparationError("native mux readiness marker is not root-private")
        snapshot = json.loads(marker.read_text())
        try:
            serial = PLAN.IDENTITY.read_serial()
        except PLAN.IDENTITY.IdentityError as error:
            raise PLAN.PreparationError("native mux target serial identity is unavailable") from error
        if (snapshot.get("serial") != serial or snapshot.get("base") != 0 or
                snapshot.get("ports") not in (["gsmtty1", "gsmtty45", "gsmtty44"],
                                              ["gsmtty1", "gsmtty2", "gsmtty45", "gsmtty44"],
                                              ["gsmtty1", "gsmtty2", "gsmtty5", "gsmtty45", "gsmtty44"],
                                              ["gsmtty1", "gsmtty2", "gsmtty3", "gsmtty5", "gsmtty59", "gsmtty45", "gsmtty44"],
                                              ["gsmtty1", "gsmtty2", "gsmtty3", "gsmtty5", "gsmtty59", "gsmtty45", "gsmtty44", "gsmtty58"]) or
                (snapshot.get("ports") == ["gsmtty1", "gsmtty2", "gsmtty3", "gsmtty5", "gsmtty59", "gsmtty45", "gsmtty44", "gsmtty58"] and
                 snapshot.get("ims_anchor") != "cold-before-probe-v1") or
                Path(f"/proc/{snapshot['pid']}/stat").read_text().split()[21] != snapshot.get("starttime")):
            raise PLAN.PreparationError("native mux attachment is missing or stale")
        state = DEVICE.status_fields(DEVICE.read_parameter("status"))
        if (DEVICE.command(["ip", "netns", "list"]).strip() or
                any(DEVICE.read_parameter(name) != expected for name, expected in
                    (("run", "N"), ("probe", "N"), ("probe_source", "0.0.0.0"), ("faulted", "N"),
                     ("netif", "0"), ("tx_bytes", "0"), ("rx_bytes", "0"), ("probe_target", "1.1.1.1"))) or
                any(state.get(name) != "0" for name in ("run", "touched", "pinned", "pit_sw", "budget_rx", "budget_tx")) or
                not int(state.get("md_pit_init", "0"), 16) & 0x80 or
                DEVICE.read_parameter("md_exceptions", DEVICE.MODEM) != "0" or
                DEVICE.read_parameter("ccism_hs2_seen", DEVICE.MODEM) != "Y" or
                DEVICE.read_parameter("at_char_active", DEVICE.MODEM) != "N" or
                DEVICE.read_parameter("at_tty_active", DEVICE.MODEM) != "Y"):
            raise PLAN.PreparationError("native bearer needs a fresh healthy DMA/MD baseline; cold recovery is external")
        interface = json.loads(DEVICE.command(["ip", "-j", "address", "show", "dev", "ccmni0"]))
        if len(interface) != 1 or "UP" in interface[0].get("flags", []) or interface[0].get("addr_info"):
            raise PLAN.PreparationError("ccmni0 is already owned/configured")
        replies = {}
        for text in ("AT+CPIN?", "AT+CEREG?", "AT+CGATT?"):
            self.checkpoint()
            wire = self.at(text, 8)
            PLAN.parse_reply(text, wire).require_ok()
            replies[text] = wire.encode("ascii")
        sim = DEVICE.AT.sim_snapshot(replies)
        if not sim["sim_ready"] or sim["registration"] != 1 or not sim["attached"]:
            raise PLAN.PreparationError("SIM must be ready, home-registered and attached")

    def connect_native(self):
        self.mux.wait_apn()
        self.checkpoint()
        self.preflight_native()
        self.mux.require_apn()
        self.owned_command(["sysctl", "-qw", "net.ipv6.conf.ccmni0.disable_ipv6=1"])
        self.owns_interface = True
        self.owned_operation("start_dma")
        self.health()
        response, terminal = self.mux.transact(45, "AT+EIFCONFIG=3", 8)
        PLAN.parse_reply("AT+EIFCONFIG=3", response.decode("ascii")).require_ok()
        for command in ("AT+EDALLOW=1", "AT+EDALLOW=2,1", "AT+ECNCFG=1,0,,0"):
            if self.reply(command).lines:
                raise PLAN.PreparationError("unexpected native data policy result")
        self.activation_uncertain = True
        aids = PLAN.activated_aids(self.reply(PLAN.activation_command()))
        if len(aids) != 1:
            raise PLAN.PreparationError("native bearer supports exactly one PDN")
        self.activation_uncertain = False
        aid = aids[0]
        binding = PLAN.parse_binding(self.reply(f'AT+EPDN={aid},"ifst",20'), aid)
        source = PLAN.parse_addresses(self.reply(f'AT+EPDN={aid},"addr"'), binding)
        self.settle_events()
        if (binding.transport != 100 or binding.interface != 0 or
                not self.up_acknowledged or self.ifup is None or self.ifup.address4 != source or
                binding.address6 not in (None, self.ifup.address6)):
            raise PLAN.PreparationError("EPDN and the acknowledged IPv4-only kernel interface disagree")
        interface = json.loads(DEVICE.command(["ip", "-d", "-j", "link", "show", "dev", "ccmni0"]))[0]
        mtu = self.netagent_mtu if self.netagent_mtu is not None else 1500
        if (binding.mtu not in (0, mtu) or interface.get("mtu") != mtu or
                interface.get("min_mtu") != 68 or interface.get("max_mtu") != 1500):
            raise PLAN.PreparationError("native IPv4 MTU policy is not confirmed by the kernel")
        self.mtu_policy = PLAN.validate_mtu_policy({"mtu": mtu, "kernel": interface,
            "network_reported": self.netagent_mtu is not None,
            "origin": "netagent-eif" if self.netagent_mtu is not None else "official-ccmni-host-default"})
        self.owned_operation("bind_source", address=source)
        self.address_snapshot(self.ifup)
        self.health()
        self.checkpoint()
        if DEVICE.read_parameter("tx_bytes") != "0":
            raise PLAN.PreparationError("unexpected IP transmission during native preparation")
        self.connected = True
        (self.evidence / "ready.json").write_text(json.dumps({"address": source, "mtu_policy": self.mtu_policy,
            "interface": "ccmni0", "gate_closed": True, "routes_owned_by": "NetworkManager",
            "real_ip_tested": False}, indent=2))
        return source, mtu

    def disconnect_native(self):
        self.tearing_down = True
        errors = []
        if self.owns_interface or self.dma_started or self.active_aid is not None:
            self.mux.require_apn()
        for operation in ("close_gate", "link_down"):
            if not self.owns_interface and not self.dma_started:
                continue
            try:
                if operation == "link_down" and self.owns_interface:
                    self.owned_command(["ip", "link", "set", "ccmni0", "down"])
                elif operation == "close_gate":
                    self.owned_operation(operation)
            except (OSError, ValueError, TimeoutError) as error:
                errors.append(str(error))
        if self.active_aid is not None and self.channel_synchronized:
            try:
                command = f"AT+EAPNACT=0,{self.active_aid},1"
                PLAN.parse_reply(command, self.at(command, 900)).require_ok()
            except (OSError, ValueError, TimeoutError, EOFError) as error:
                errors.append(str(error))
        if self.dma_started or self.owns_interface:
            try:
                if not self.owned_operation("stop_dma")["idle"]:
                    errors.append("DMA ownership retained: idle not confirmed")
            except (OSError, ValueError, TimeoutError) as error:
                errors.append(str(error))
        if self.active_aid is not None or self.activation_uncertain or self.apn_locked:
            errors.append("PDP/APN state unconfirmed; keep isolation and request external recovery")
        if not errors and self.ifup is not None:
            current = json.loads(DEVICE.command(["ip", "-j", "address", "show", "dev", "ccmni0"]))[0]
            if any(address.get("local") == self.ifup.address4 for address in current.get("addr_info", [])):
                self.owned_command(["ip", "address", "del", f"{self.ifup.address4}/32", "dev", "ccmni0"])
            self.owned_command(["sysctl", "-qw", "net.ipv6.conf.ccmni0.disable_ipv6=1"])
        report = {"cleanup_errors": errors, "pending_aid": self.active_aid,
                  "dma_owner_retained": self.dma_started, "ip_gate_opened": False,
                  "native_mux_remains_attached": True, "cold_recovery_required_before_next_bearer": self.owns_interface,
                  "down_acknowledged": self.down_acknowledged,
                  "down_completed_by_deactivation": self.down_completed_by_deactivation}
        (self.evidence / "result.json").write_text(json.dumps(report, indent=2))
        return not errors

    def close(self):
        DEVICE.DeviceBackend.close(self)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--execute", action="store_true")
    arguments = parser.parse_args()
    if not arguments.execute:
        print(json.dumps({"hardware_access": False, "ip_gate_opened": False, "ports_owned_by": "ModemManager"}))
        return 0
    os.umask(0o077)
    backend = NativeBackend(Path("/var/lib/pecm30-cellular-mm/sessions") / str(time.time_ns()))
    def request_shutdown(signum, frame):
        backend.mux.cancelled = True
        backend.mux.disconnect_requested = True
    signal.signal(signal.SIGTERM, request_shutdown)
    error = None
    try:
        address, mtu = backend.connect_native()
        print(f"READY\t{address}\t{mtu}", flush=True)
        while not backend.mux.disconnect_requested:
            backend.mux.pump(0.5)
    except (OSError, ValueError, TimeoutError, EOFError, KeyError) as failure:
        error = str(failure)
    finally:
        try:
            clean = backend.disconnect_native()
        except (OSError, ValueError, TimeoutError, EOFError, KeyError) as failure:
            clean = False
            error = error or str(failure)
        backend.close()
    if error is not None or not clean:
        print(f"ERROR\t{encode(error or 'native bearer cleanup incomplete; external recovery required')}", flush=True)
        return 1
    print("DISCONNECTED", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
