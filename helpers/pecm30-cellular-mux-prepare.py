#!/usr/bin/env python3
"""One-shot isolated MUX/NetAgent PDP preparation; never opens the IP probe gate."""

import argparse
from collections import deque
import json
from pathlib import Path
import sys

import importlib.util


def load_helper(name, filename):
    specification = importlib.util.spec_from_file_location(name, Path(__file__).with_name(filename))
    module = importlib.util.module_from_spec(specification)
    sys.modules[name] = module
    specification.loader.exec_module(module)
    return module


DEVICE = load_helper("pecm30_mux_device", "pecm30-cellular-device-test.py")
MUX = load_helper("pecm30_mux", "pecm30-modem-mux.py")
PLAN = DEVICE.PLAN
CODEC = MUX.CODEC


class MuxDeviceBackend(DEVICE.DeviceBackend):
    def __init__(self, target, evidence):
        super().__init__(target, evidence)
        self.mux = None
        self.interface_events = deque()
        self.ifup = None
        self.up_acknowledged = False
        self.down_acknowledged = False
        self.ifdown_seen = False
        self.down_ack_terminal = None
        self.down_completed_by_deactivation = False
        self.active_aid = None
        self.auxiliary = None
        self.auxiliary_kind = None
        self.tearing_down = False
        self.servicing = False
        self.transport_restored = True

    def health(self):
        if DEVICE.read_parameter("probe") != "N":
            raise PLAN.PreparationError("preparation must never open the IP gate")
        self.transport_health()

    def transport_health(self):
        if DEVICE.read_parameter("md_exceptions", DEVICE.MODEM) != "0":
            raise PLAN.PreparationError("modem exception during MUX preparation")
        if self.dma_started and (DEVICE.read_parameter("run") != "Y" or
                                 DEVICE.read_parameter("faulted") != "N"):
            raise PLAN.PreparationError("DMA stopped/faulted during MUX preparation")
        self.service_events()

    def event(self, channel, line):
        if not line.startswith("+EIF:"):
            return
        self.log.write(json.dumps({"netagent_event_channel": channel, "event": line}) + "\n")
        self.log.flush()
        if channel not in CODEC.CHANNELS.values():
            raise PLAN.PreparationError("EIF arrived outside the established AT channels")
        if len(self.interface_events) >= 16:
            raise PLAN.PreparationError("NetAgent interface event queue overflow")
        self.interface_events.append(CODEC.parse_interface_event(line))
        self.service_events()

    def address_snapshot(self, event, up=True):
        interface = f"ccmni{event.interface}"
        snapshot = json.loads(DEVICE.command([
            "ip", "-n", PLAN.NAMESPACE, "-j", "address", "show", "dev", interface]))
        if len(snapshot) != 1 or ("UP" in snapshot[0].get("flags", [])) != up:
            raise PLAN.PreparationError("NetAgent link state was not applied")
        if up:
            addresses = {(row.get("family"), row.get("local"), row.get("prefixlen"))
                         for row in snapshot[0].get("addr_info", [])
                         if not set(row.get("flags", [])).intersection(("tentative", "dadfailed"))}
            if (("inet", event.address4, 32) not in addresses or event.address6 is not None and
                    ("inet6", event.address6, 64) not in addresses):
                raise PLAN.PreparationError("NetAgent addresses were not confirmed by the kernel")
        return snapshot

    def configure_ifup(self, event):
        if (self.tearing_down or not self.moved or not self.namespace_created or
                not self.dma_started or DEVICE.read_parameter("lhif_mapping") != "Y" or
                event.interface != int(DEVICE.read_parameter("netif")) or not event.address4):
            raise PLAN.PreparationError("NetAgent ifup does not match isolated live DMA")
        if self.ifup is not None:
            if event != self.ifup:
                raise PLAN.PreparationError("NetAgent interface/address changed during preparation")
            return False
        self.ifup = event
        interface = f"ccmni{event.interface}"
        DEVICE.command(["ip", "-n", PLAN.NAMESPACE, "link", "set", interface, "down"])
        DEVICE.command(["ip", "-n", PLAN.NAMESPACE, "address", "replace", f"{event.address4}/32", "dev", interface])
        if event.address6 is not None:
            prefix = f"net.ipv6.conf.{interface}"
            DEVICE.command(["ip", "netns", "exec", PLAN.NAMESPACE, "sysctl", "-qw",
                            f"{prefix}.addr_gen_mode=1", f"{prefix}.accept_ra=0",
                            f"{prefix}.autoconf=0", f"{prefix}.accept_dad=0",
                            f"{prefix}.router_solicitations=0", f"{prefix}.disable_ipv6=0"])
            DEVICE.command(["ip", "-n", PLAN.NAMESPACE, "-6", "address", "replace",
                            f"{event.address6}/64", "dev", interface, "nodad", "noprefixroute"])
        DEVICE.command(["ip", "-n", PLAN.NAMESPACE, "link", "set", interface, "up"])
        snapshot = self.address_snapshot(event)
        (self.evidence / "netagent-ifup.json").write_text(json.dumps({
            "transport": event.transport, "family": event.family, "kernel": snapshot,
            "probe_armed": False, "mtu_not_inferred_from_eif": True}, indent=2))
        return True

    def service_events(self):
        if self.servicing or self.mux is None:
            return
        self.servicing = True
        try:
            if self.auxiliary is not None:
                if self.auxiliary.terminal is None:
                    return
                transaction = self.auxiliary
                self.auxiliary = None
                wire, terminal = self.mux.core.result(45)
                self.log.write(json.dumps({"netagent_command": transaction.command,
                                           "terminal": terminal, "response": DEVICE.AT.printable(wire)}) + "\n")
                self.log.flush()
                reply = PLAN.parse_reply(transaction.command, wire.decode("ascii"))
                if reply.lines:
                    raise PLAN.PreparationError("ambiguous NetAgent acknowledgement")
                if self.auxiliary_kind == "ifup":
                    reply.require_ok()
                    self.up_acknowledged = True
                else:
                    if not (self.tearing_down and self.ifdown_seen and self.up_acknowledged and
                            self.active_aid is not None):
                        raise PLAN.PreparationError("down acknowledgement lacks a known teardown")
                    if terminal != "+CME ERROR: 5636":
                        reply.require_ok()
                    self.down_ack_terminal = terminal
                    self.down_acknowledged = terminal == "OK"
                self.log.write(json.dumps({"netagent_result": self.auxiliary_kind, "terminal": terminal}) + "\n")
                self.log.flush()
                self.auxiliary = None
            while self.interface_events:
                kind, transport, value = self.interface_events.popleft()
                if kind == "ifup":
                    if not self.configure_ifup(value):
                        continue
                    family = value.family
                    direction = "up"
                else:
                    if self.ifup is None or transport != self.ifup.transport:
                        raise PLAN.PreparationError("NetAgent event transport does not match configured interface")
                    interface = f"ccmni{self.ifup.interface}"
                    if kind == "mtu":
                        if self.mtu_policy is not None and self.mtu_policy["mtu"] != value:
                            raise PLAN.PreparationError("NetAgent MTU changed after policy selection")
                        DEVICE.command(["ip", "-n", PLAN.NAMESPACE, "link", "set", interface, "mtu", str(value)])
                        self.netagent_mtu = value
                        self.log.write(json.dumps({"netagent_mtu": value, "transport": transport}) + "\n")
                        self.log.flush()
                        continue
                    if not self.tearing_down:
                        raise PLAN.PreparationError("unexpected NetAgent interface down before cleanup")
                    DEVICE.command(["ip", "-n", PLAN.NAMESPACE, "link", "set", interface, "down"])
                    self.address_snapshot(self.ifup, up=False)
                    self.ifdown_seen = True
                    family = 0
                    direction = "down"
                self.auxiliary_kind = kind
                self.auxiliary = self.mux.core.begin(45, f'AT+EIF={transport},"ifst","{direction}",{family}', 8)
                break
        finally:
            self.servicing = False

    def settle_events(self, require_down=False):
        if self.mux is None:
            return
        if require_down:
            self.mux.wait(lambda: self.ifdown_seen and self.down_ack_terminal is not None, 8)
        self.mux.wait(lambda: self.auxiliary is None and not self.interface_events, 8)

    def complete_deactivation(self, aid, response):
        reply = PLAN.parse_reply(f"AT+EAPNACT=0,{aid},1", response.decode("ascii"))
        reply.require_ok()
        if reply.lines != (f"+CGEV: ME PDN DEACT {aid}",) or aid != self.active_aid:
            raise PLAN.PreparationError("main-channel deactivation AID proof missing/mismatched")
        self.settle_events(require_down=True)
        if not (self.ifup is not None and self.ifdown_seen and self.tearing_down and self.up_acknowledged):
            raise PLAN.PreparationError("deactivation lacks a configured NetAgent teardown")
        self.address_snapshot(self.ifup, up=False)
        if DEVICE.read_parameter("probe") != "N":
            raise PLAN.PreparationError("deactivation requires a closed IP gate")
        if self.down_ack_terminal not in ("OK", "+CME ERROR: 5636"):
            raise PLAN.PreparationError("unexpected down acknowledgement result")
        self.down_completed_by_deactivation = not self.down_acknowledged
        self.log.write(json.dumps({"deactivated_aid": aid, "ifdown_seen": self.ifdown_seen,
                                   "down_acknowledged": self.down_acknowledged,
                                   "down_ack_terminal": self.down_ack_terminal,
                                   "down_completed_by_deactivation": self.down_completed_by_deactivation,
                                   "kernel_link_down": True, "gate_closed": True}) + "\n")
        self.log.flush()
        self.active_aid = None

    def transport_transact(self, text, timeout, health_check):
        if self.mux is None:
            return super().transport_transact(text, timeout, health_check)
        response, terminal = self.mux.transact(1, text, timeout)
        self.log.write(json.dumps({"mux_data_command": text, "terminal": terminal,
                                   "response": DEVICE.AT.printable(response)}) + "\n")
        self.log.flush()
        self.service_events()
        if text == PLAN.activation_command() and terminal == "OK":
            aids = PLAN.activated_aids(PLAN.parse_reply(text, response.decode("ascii")))
            if len(aids) == 1:
                self.active_aid = aids[0]
        if text.startswith("AT+EAPNACT=0,") and self.up_acknowledged:
            aid = PLAN.decimal(text.split(",")[1])
            self.complete_deactivation(aid, response)
        return response, terminal

    def perform(self, operation, timeout, **arguments):
        if operation in ("arm_probe", "probe"):
            raise PLAN.PreparationError("MUX preparation does not implement or permit IP probes")
        if operation in ("bind_source", "resolve_ipv4_mtu"):
            self.settle_events()
            if (not self.up_acknowledged or self.ifup is None or
                    arguments["transport"] != self.ifup.transport or
                    arguments["address"] != self.ifup.address4):
                raise PLAN.PreparationError("EPDN binding and acknowledged NetAgent interface disagree")
        if operation == "configure":
            commands = [list(items) for items in arguments["commands"]]
            for items in commands:
                if "address" in items and "add" in items:
                    items[items.index("add")] = "replace"
            arguments = {**arguments, "commands": commands}
        if operation == "close_gate":
            self.tearing_down = True
        if operation == "verify_preprobe":
            self.settle_events()
            if not self.up_acknowledged or self.ifdown_seen or self.tearing_down:
                raise PLAN.PreparationError("NetAgent lifecycle is not ready for a future probe")
        result = super().perform(operation, timeout, **arguments)
        if operation == "isolate":
            self.mux = MUX.MuxTransport(self.descriptor, self.health, self.event)
            self.mux.enter()
            response, terminal = self.mux.transact(45, "AT+EIFCONFIG=3", 8)
            reply = PLAN.parse_reply("AT+EIFCONFIG=3", response.decode("ascii"))
            reply.require_ok()
            if reply.lines:
                raise PLAN.PreparationError("ambiguous NetAgent capability response")
        return result

    def close(self):
        if self.mux is not None:
            self.transport_restored = self.mux.close()
        super().close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--execute", action="store_true")
    parser.add_argument("--target", default="1.1.1.1")
    parser.add_argument("--evidence", type=Path)
    arguments = parser.parse_args()
    if not arguments.execute:
        print(json.dumps({"mode": "mux-prepare-dry-run", "hardware_access": False,
                          "ip_probe": False, "gate_open_implemented": False}))
        return 0
    if arguments.evidence is None:
        parser.error("--execute requires a new persistent --evidence directory")
    backend = MuxDeviceBackend(arguments.target, arguments.evidence)
    result = None
    try:
        result = PLAN.Session(backend, arguments.target).run(probe=False)
    finally:
        backend.close()
        if result is not None:
            result.update({"mode": "mux-device-prepare", "real_ip_tested": False,
                           "raw_restored": backend.transport_restored,
                           "cold_recovery_required": bool(backend.mux and backend.mux.needs_reset),
                           "netagent_up_acknowledged": backend.up_acknowledged,
                           "netagent_down_acknowledged": backend.down_acknowledged,
                           "netagent_down_ack_terminal": backend.down_ack_terminal,
                           "down_completed_by_deactivation": backend.down_completed_by_deactivation,
                           "warnings": (["NetAgent down ACK rejected (CME 5636); matched PDN deactivation and kernel link-down confirmed"]
                                        if backend.down_completed_by_deactivation else []),
                           "actions": backend.calls})
            (arguments.evidence / "result.json").write_text(json.dumps(result, indent=2))
    print(json.dumps({key: value for key, value in result.items() if key != "actions"}, indent=2))
    return int(not result.get("replay_passed") or not result["raw_restored"])


if __name__ == "__main__":
    raise SystemExit(main())
