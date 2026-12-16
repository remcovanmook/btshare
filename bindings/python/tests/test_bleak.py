# SPDX-License-Identifier: BSD-2-Clause
"""The bleak backend, as far as it goes without Bluetooth: it loads, and fits the bleak that is installed."""
import unittest

try:
    import bleak  # noqa: F401
    from btshare.bleak import BleakClientBtshare, BleakScannerBtshare, _advertisement
    HAVE_BLEAK = True
except ImportError:
    HAVE_BLEAK = False

import btshare


@unittest.skipUnless(HAVE_BLEAK, "bleak is not installed")
class Backend(unittest.TestCase):
    def test_the_classes_are_complete(self):
        # an abstract method of bleak's that the backend lacks makes these fail
        BleakScannerBtshare(None, None)
        client = BleakClientBtshare("AA:BB:CC:DD:EE:FF", disconnected_callback=None, timeout=10.0)
        self.assertFalse(client.is_connected)
        self.assertEqual(client.mtu_size, 23)

    def test_an_advertisement_as_bleak_sees_it(self):
        import ctypes
        nus = bytes.fromhex("6e400001b5a3f393e0a9e50e24dcca9e")[::-1]
        data = bytes([2, 0x01, 0x06, 17, 0x07]) + nus + bytes([6, 0x09]) + b"box-7" + bytes([5, 0xff, 0x4c, 0x00, 1, 2])
        buf = (ctypes.c_ubyte * len(data))(*data)
        adv = _advertisement(btshare.Device(btshare._Found(b"AA:BB:CC:DD:EE:FF", 0, -50, 1, buf, len(data))))
        self.assertEqual(adv.local_name, "box-7")
        self.assertEqual(adv.service_uuids, ["6e400001-b5a3-f393-e0a9-e50e24dcca9e"])
        self.assertEqual(adv.manufacturer_data, {0x004c: b"\x01\x02"})
        self.assertEqual(adv.rssi, -50)


if __name__ == "__main__":
    unittest.main()
