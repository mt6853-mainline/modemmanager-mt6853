#!/usr/bin/env python3
"""Explicit one-shot on-device adapter for the guarded PECM30 cellular state machine."""

import argparse
import fcntl
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time


def load_helper(name, filename):
    specification = importlib.util.spec_from_file_location(name, Path(__file__).with_name(filename))
    module = importlib.util.module_from_spec(specification)
    sys.modules[name] = module
    specification.loader.exec_module(module)
    return module


PLAN = load_helper("pecm30_cellular_plan", "pecm30-cellular-plan.py")
AT = load_helper("pecm30_modem_at", "pecm30-modem-at.py")
PARAMETERS = Path("/sys/module/pecm30_dpmaif/parameters")
MODEM = Path("/sys/module/pecm30_md_loader/parameters")


def command(arguments, timeout=8, allowed=(0,)):
    try:
        result = subprocess.run(arguments, capture_output=True, text=True, timeout=timeout,
                                stdin=subprocess.DEVNULL, check=False)
    except subprocess.TimeoutExpired as error:
        raise TimeoutError(f"{arguments[0]} timed out") from error
    if result.returncode not in allowed:
        raise PLAN.PreparationError(f"{arguments[0]} failed with exit {result.returncode}")
    return result.stdout


def read_parameter(name, parent=PARAMETERS):
    return (parent / name).read_text().strip()


def status_fields(text):
    return dict(token.split("=", 1) for token in text.split() if "=" in token)


class DeviceBackend:
    def __init__(self, target, evidence):
        AT.verify_identity(Path("/proc/cmdline").read_text())
        if os.geteuid() != 0:
            raise PLAN.PreparationError("run on the target as root")
        self.target = PLAN.ipv4(target)
        self.descriptor = None
        self.namespace_created = False
        self.moved = False
        self.probe_attempted = False
        self.dma_started = False
        self.configured_mtu = None
        self.mtu_policy = None
        self.netagent_mtu = None
        self.calls = []
        evidence.mkdir(mode=0o700, parents=True, exist_ok=False)
        self.evidence = evidence
        self.log = (evidence / "at-redacted.jsonl").open("x", encoding="utf-8")
        os.chmod(evidence / "at-redacted.jsonl", 0o600)

    def close(self):
        if self.descriptor is not None:
            os.close(self.descriptor)
            self.descriptor = None
        self.log.close()

    def at(self, text, timeout):
        if read_parameter("md_exceptions", MODEM) != "0":
            raise PLAN.PreparationError("modem exception; refusing another AT command")
        started = time.monotonic()
        self.log.write(json.dumps({"event": "start", "command": text, "timeout": timeout,
                                   "monotonic": started}) + "\n")
        self.log.flush()
        def check_health():
            if read_parameter("md_exceptions", MODEM) != "0":
                raise PLAN.PreparationError("modem exception during AT wait")
            if self.dma_started and (read_parameter("run") != "Y" or read_parameter("faulted") != "N"):
                raise PLAN.PreparationError("DMA stopped/faulted during PDP wait")

        response, terminal = self.transport_transact(text, timeout, check_health)
        self.log.write(json.dumps({"command": text, "response": AT.printable(response),
                                   "terminal": terminal, "elapsed": time.monotonic() - started,
                                   "dma_running": self.dma_started}) + "\n")
        self.log.flush()
        if len(response) > 32768:
            raise PLAN.PreparationError("oversized modem response")
        return response.decode("ascii", errors="strict")

    def transport_transact(self, text, timeout, health_check):
        return AT.transact(self.descriptor, text, timeout, health_check=health_check)

    def preflight(self):
        command_line = Path("/proc/cmdline").read_text()
        AT.verify_identity(command_line)
        service = command(["systemctl", "is-active", "ModemManager.service"], allowed=(0, 3, 4))
        if service.strip() not in ("inactive", "failed", "unknown"):
            raise PLAN.PreparationError("stop ModemManager explicitly before testing")
        if command(["ip", "netns", "list"]).splitlines():
            if any(line.split()[0] == PLAN.NAMESPACE for line in command(["ip", "netns", "list"]).splitlines()):
                raise PLAN.PreparationError("test namespace already exists; refusing to reuse it")
        self.descriptor = os.open("/dev/ccci_at", os.O_RDWR | os.O_NONBLOCK)
        fcntl.flock(self.descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        AT.read_available(self.descriptor)
        responses = {}
        for text in ("AT+CPIN?", "AT+CEREG?", "AT+CGATT?"):
            wire = self.at(text, 8)
            PLAN.parse_reply(text, wire).require_ok()
            responses[text] = wire.encode("ascii")
        sim = AT.sim_snapshot(responses)
        state = status_fields(read_parameter("status"))
        properties = command(["udevadm", "info", "-q", "property", "-p", "/sys/class/net/ccmni0"])
        return {
            "cmdline": command_line,
            "hs2": read_parameter("ccism_hs2_seen", MODEM) == "Y",
            "home_registered": sim["sim_ready"] and sim["registration"] == 1,
            "attached": sim["attached"],
            "exclusive_at": read_parameter("at_tty_active", MODEM) == "N",
            "unmanaged": "NM_UNMANAGED=1" in properties.splitlines(),
            "fresh_driver": all(state.get(field) == "0" for field in
                                ("run", "touched", "pinned", "fault", "pit_sw", "budget_rx", "budget_tx")),
            "source_binding_supported": (PARAMETERS / "probe_source").stat().st_mode & 0o777 == 0o600,
            "icmp_only_guard": read_parameter("probe") == "N" and read_parameter("probe_source") == "0.0.0.0",
            "exceptions": int(read_parameter("md_exceptions", MODEM)),
            "tx_bytes": int(read_parameter("tx_bytes")),
            "rx_bytes": int(read_parameter("rx_bytes")),
            "driver_run": read_parameter("run") != "N",
            "probe_armed": read_parameter("probe") != "N",
            "faulted": read_parameter("faulted") != "N",
            "netif": int(read_parameter("netif")),
            "probe_target": read_parameter("probe_target"),
            "probe_source": read_parameter("probe_source"),
        }

    def perform(self, operation, timeout, **arguments):
        self.calls.append({"operation": operation, **arguments})
        if operation == "preflight":
            return self.preflight()
        if operation == "at":
            return self.at(arguments["command"], timeout)
        if operation == "isolate":
            command(["ip", "netns", "add", PLAN.NAMESPACE])
            self.namespace_created = True
            for setting in ("net.ipv6.conf.all.disable_ipv6=1", "net.ipv6.conf.default.disable_ipv6=1",
                            "net.ipv4.ip_forward=0"):
                command(["ip", "netns", "exec", PLAN.NAMESPACE, "sysctl", "-qw", setting])
            command(["sysctl", "-qw", "net.ipv6.conf.ccmni0.disable_ipv6=1"])
            command(["ip", "link", "set", "ccmni0", "netns", PLAN.NAMESPACE])
            self.moved = True
        elif operation == "start_dma":
            (PARAMETERS / "run").write_text("1\n")
            if read_parameter("run") != "Y":
                raise PLAN.PreparationError("DMA did not start")
            self.dma_started = True
        elif operation == "bind_source":
            if read_parameter("lhif_mapping") != "Y":
                raise PLAN.PreparationError("LHIF queue mapping was not acknowledged by the driver")
            before = status_fields(read_parameter("status"))
            (PARAMETERS / "probe_source").write_text(arguments["address"] + "\n")
            after = status_fields(read_parameter("status"))
            if (read_parameter("probe_source") != arguments["address"] or read_parameter("probe") != "N" or
                    any(int(after[field]) < int(before[field]) for field in ("budget_rx", "budget_tx"))):
                raise PLAN.PreparationError("source binding changed gate/budget unexpectedly")
        elif operation == "resolve_ipv4_mtu":
            if not self.moved or not self.namespace_created:
                raise PLAN.PreparationError("MTU policy requires the owned isolated interface")
            interface = arguments["interface"]
            info = json.loads(command(["ip", "-n", PLAN.NAMESPACE, "-d", "-j", "link", "show", "dev", interface]))
            if (len(info) != 1 or info[0].get("ifname") != interface or
                    info[0].get("max_mtu") != 1500 or info[0].get("min_mtu") != 68):
                raise PLAN.PreparationError("kernel CCMNI MTU limits are not verified")
            expected = 1500 if self.netagent_mtu is None else self.netagent_mtu
            if info[0].get("mtu") != expected:
                raise PLAN.PreparationError("kernel MTU differs from explicit host/NetAgent policy")
            policy = PLAN.validate_mtu_policy({
                "mtu": expected, "network_reported": self.netagent_mtu is not None,
                "origin": "official-ccmni-host-default" if self.netagent_mtu is None else "netagent-eif",
                "kernel": info[0]})
            (self.evidence / "mtu-policy.json").write_text(json.dumps(policy, indent=2))
            return {"ok": True, **policy}
        elif operation == "configure":
            self.mtu_policy = PLAN.validate_mtu_policy(arguments["mtu_policy"])
            if self.netagent_mtu is not None and self.netagent_mtu != self.mtu_policy["mtu"]:
                raise PLAN.PreparationError("NetAgent and selected MTU disagree")
            for arguments_list in arguments["commands"]:
                command(arguments_list)
                if "mtu" in arguments_list:
                    self.configured_mtu = int(arguments_list[-1])
            if self.configured_mtu != self.mtu_policy["mtu"]:
                raise PLAN.PreparationError("configured MTU differs from selected policy")
        elif operation == "verify_preprobe":
            if not self.moved or not self.namespace_created:
                raise PLAN.PreparationError("pre-probe namespace ownership missing")
            address = arguments["address"]
            interface = arguments["interface"]
            info = json.loads(command(["ip", "-n", PLAN.NAMESPACE, "-j", "address", "show", "dev", interface]))
            route = json.loads(command(["ip", "-n", PLAN.NAMESPACE, "-j", "route", "get", self.target]))
            state = status_fields(read_parameter("status"))
            PLAN.validate_mtu_policy(self.mtu_policy)
            if (len(info) != 1 or "UP" not in info[0].get("flags", []) or
                    info[0].get("mtu") != self.configured_mtu or
                    self.configured_mtu != self.mtu_policy["mtu"] or
                    not any(item.get("family") == "inet" and item.get("local") == address and
                            item.get("prefixlen") == 32 for item in info[0].get("addr_info", [])) or
                    len(route) != 1 or route[0].get("dev") != interface or
                    route[0].get("prefsrc", route[0].get("src")) != address or
                    any(read_parameter(name) != value for name, value in
                        (("run", "Y"), ("probe", "N"), ("faulted", "N"),
                         ("lhif_mapping", "Y"), ("probe_source", address), ("tx_bytes", "0"))) or
                    state.get("budget_tx") != "0" or read_parameter("md_exceptions", MODEM) != "0"):
                raise PLAN.PreparationError("pre-probe interface, route or closed-gate state is not verified")
            snapshot = {"interface": interface, "address": address, "mtu": self.configured_mtu,
                        "mtu_policy": self.mtu_policy,
                        "route": route, "gate_closed": True, "tx_bytes": 0, "status": state}
            (self.evidence / "preprobe.json").write_text(json.dumps(snapshot, indent=2))
        elif operation == "arm_probe":
            (PARAMETERS / "probe").write_text("1\n")
            if read_parameter("probe") != "Y":
                raise PLAN.PreparationError("probe gate did not arm")
        elif operation == "probe":
            self.probe_attempted = True
            output = command(arguments["command"], timeout, allowed=(0, 1))
            (self.evidence / "ping.txt").write_text(output)
            deadline = time.monotonic() + 0.5
            while (read_parameter("tx_reclaimed") != read_parameter("tx_packets") and
                   time.monotonic() < deadline):
                time.sleep(0.02)
            link = json.loads(command(["ip", "-n", PLAN.NAMESPACE, "-j", "-s", "link", "show", "dev", "ccmni0"]))[0]
            counters = {field: int(read_parameter(field)) for field in
                        ("tx_packets", "tx_bytes", "tx_reclaimed", "rx_bytes", "interrupts")}
            received = re.search(r"(\d+) (?:packets )?received", output)
            counters.update({"net_rx_packets": link["stats64"]["rx"]["packets"],
                             "net_rx_bytes": link["stats64"]["rx"]["bytes"],
                             "ping_replies": int(received.group(1)) if received else 0,
                             "exceptions": int(read_parameter("md_exceptions", MODEM)),
                             "faulted": read_parameter("faulted") != "N"})
            (self.evidence / "counters.json").write_text(json.dumps(counters, indent=2))
            return counters
        elif operation == "close_gate":
            if read_parameter("probe") == "Y":
                (PARAMETERS / "probe").write_text("0\n")
            if read_parameter("probe") != "N":
                raise PLAN.PreparationError("probe gate still armed")
        elif operation == "link_down":
            if self.moved:
                command(["ip", "-n", PLAN.NAMESPACE, "link", "set", "ccmni0", "down"])
        elif operation == "stop_dma":
            (PARAMETERS / "run").write_text("0\n")
            state = status_fields(read_parameter("status"))
            idle = all(state.get(field) == "0" for field in ("run", "touched", "pinned"))
            if idle:
                self.dma_started = False
            return {"ok": True, "idle": idle}
        elif operation == "release_isolation":
            if self.moved:
                command(["ip", "-n", PLAN.NAMESPACE, "address", "flush", "dev", "ccmni0"])
                command(["ip", "-n", PLAN.NAMESPACE, "link", "set", "ccmni0", "netns", "1"])
                self.moved = False
            if self.namespace_created:
                command(["ip", "netns", "delete", PLAN.NAMESPACE])
                self.namespace_created = False
        elif operation != "finish_replay":
            raise PLAN.PreparationError("unknown device operation")
        return {"ok": True}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--execute", action="store_true")
    parser.add_argument("--target", default="1.1.1.1")
    parser.add_argument("--evidence", type=Path)
    parser.add_argument("--prepare-only", action="store_true", help="validate readiness without opening the probe gate")
    arguments = parser.parse_args()
    if not arguments.execute:
        print(json.dumps({"mode": "device-test-dry-run", "hardware_access": False,
                          "requires": "fresh guarded module, MM stopped, HS2/home/attached, --execute and --evidence"}))
        return 0
    if arguments.evidence is None:
        parser.error("--execute requires a new persistent --evidence directory")
    backend = None
    try:
        backend = DeviceBackend(arguments.target, arguments.evidence)
        result = PLAN.Session(backend, arguments.target).run(probe=not arguments.prepare_only)
        passed = result.pop("replay_passed")
        result.update({"mode": "device-test", "passed": passed, "hardware_verified": passed,
                       "real_ip_tested": backend.probe_attempted, "actions": backend.calls})
        if "simulated_probe" in result:
            result["probe_summary"] = result.pop("simulated_probe")
        (arguments.evidence / "result.json").write_text(json.dumps(result, indent=2))
        print(json.dumps({key: value for key, value in result.items() if key != "actions"}, indent=2))
        return 0 if passed else 1
    except (OSError, ValueError) as error:
        parser.exit(1, f"Device test refused/failed: {type(error).__name__}\n")
    finally:
        if backend is not None:
            backend.close()


if __name__ == "__main__":
    raise SystemExit(main())
