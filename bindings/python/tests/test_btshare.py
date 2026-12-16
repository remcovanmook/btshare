# SPDX-License-Identifier: BSD-2-Clause
"""Tests that need no Bluetooth: the module loads the library, and its structures are C's.

Run by `make check-python`, which builds the library and the layout tool first.
"""
import os
import subprocess
import unittest

import btshare


class Layout(unittest.TestCase):
    def test_structures_are_as_in_c(self):
        tool = os.environ.get("BTSHARE_ABI_TOOL")
        if not tool:
            self.skipTest("BTSHARE_ABI_TOOL is not set (make check-python sets it)")
        seen = set()
        for line in subprocess.run([tool], capture_output=True, text=True, check=True).stdout.splitlines():
            name, size, *fields = line.split()
            if name == "abi":
                self.assertEqual(int(size), btshare.ABI)
                continue
            structure = btshare._STRUCTURES[name]
            seen.add(name)
            self.assertEqual(int(size), __import__("ctypes").sizeof(structure), name)
            ours = {f[0]: getattr(structure, f[0]).offset for f in structure._fields_}
            self.assertEqual({f.split("=")[0]: int(f.split("=")[1]) for f in fields}, ours, name)
        self.assertEqual(seen, set(btshare._STRUCTURES))


class Loading(unittest.TestCase):
    def test_library_and_module_agree(self):
        self.assertEqual(btshare._library().bts_abi(), btshare.ABI)

    def test_a_join_that_cannot_work_raises(self):
        with self.assertRaises(btshare.BtshareError) as raised:
            btshare.join("test", adapter="hci250")
        self.assertTrue(str(raised.exception))

    def test_a_bad_name_is_refused(self):
        with self.assertRaises(btshare.BtshareError):
            btshare.join("not a name")


class Helpers(unittest.TestCase):
    def test_uuids(self):
        self.assertEqual(btshare._uuid(0x180f), b"\x18\x0f")
        self.assertEqual(btshare._uuid("ff10"), b"\xff\x10")
        self.assertEqual(len(btshare._uuid("6e400001-b5a3-f393-e0a9-e50e24dcca9e")), 16)
        with self.assertRaises(ValueError):
            btshare._uuid("abc123")

    def test_a_device_reads_its_advertisement(self):
        import ctypes
        data = bytes([2, 0x01, 0x06, 6, 0x09]) + b"box-7"
        buf = (ctypes.c_ubyte * len(data))(*data)
        found = btshare._Found(b"AA:BB:CC:DD:EE:FF", 1, -40, 1, buf, len(data))
        device = btshare.Device(found)
        self.assertEqual((device.address, device.random, device.rssi, device.name), ("AA:BB:CC:DD:EE:FF", True, -40, "box-7"))
        self.assertEqual(device.fields(), [(0x01, b"\x06"), (0x09, b"box-7")])


if __name__ == "__main__":
    unittest.main()
