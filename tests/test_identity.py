#!/usr/bin/env python3
"""Regression tests for the Python PECM30 serial identity reader."""

import importlib.util
from pathlib import Path
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("pecm30_identity", ROOT / "helpers/pecm30-identity.py")
IDENTITY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(IDENTITY)


class IdentityTests(unittest.TestCase):
    def test_values_match(self):
        self.assertEqual(IDENTITY.parse_values(["PECM30TEST000001", "PECM30TEST000001"]),
                         "PECM30TEST000001")

    def test_values_reject(self):
        for values in ([], [""], ["PECM30 TEST"], ["A" * 65],
                       ["PECM30TEST000001", "PECM30TEST000002"], ["\x7f"]):
            with self.subTest(values=values), self.assertRaises(IDENTITY.IdentityError):
                IDENTITY.parse_values(values)

    def test_cmdline(self):
        self.assertEqual(IDENTITY.parse_cmdline(
            "console=tty0 androidboot.serialno=PECM30TEST000001 oplusboot.serialno=PECM30TEST000001"),
            "PECM30TEST000001")
        for line in ("console=tty0", "androidboot.serialno=",
                     "androidboot.serialno=PECM30TEST000001 oplusboot.serialno=OTHER"):
            with self.subTest(line=line), self.assertRaises(IDENTITY.IdentityError):
                IDENTITY.parse_cmdline(line)

    def test_read_serial_with_devicetree(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            cmdline = root / "cmdline"
            tree = root / "devicetree"
            (tree / "chosen").mkdir(parents=True)
            cmdline.write_text("console=tty0 androidboot.serialno=PECM30TEST000001\n", encoding="ascii")
            (tree / "serial-number").write_bytes(b"PECM30TEST000001\0")
            (tree / "chosen/serialno").write_bytes(b"PECM30TEST000001\n")
            self.assertEqual(IDENTITY.read_serial(cmdline, tree), "PECM30TEST000001")

    def test_read_serial_rejects_conflict_and_empty_property(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            cmdline = root / "cmdline"
            tree = root / "devicetree"
            tree.mkdir()
            cmdline.write_text("androidboot.serialno=PECM30TEST000001\n", encoding="ascii")
            (tree / "serial-number").write_bytes(b"PECM30TEST000002\0")
            with self.assertRaises(IDENTITY.IdentityError):
                IDENTITY.read_serial(cmdline, tree)
            (tree / "serial-number").write_bytes(b"\0")
            with self.assertRaises(IDENTITY.IdentityError):
                IDENTITY.read_serial(cmdline, tree)

    def test_read_serial_accepts_cmdline_only(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            cmdline = root / "cmdline"
            cmdline.write_text("oplusboot.serialno=PECM30TEST000001\n", encoding="ascii")
            self.assertEqual(IDENTITY.read_serial(cmdline, root / "missing-tree"), "PECM30TEST000001")


if __name__ == "__main__":
    unittest.main()
