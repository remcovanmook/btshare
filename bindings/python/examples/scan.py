#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Print the devices nearby for ten seconds, asking each for its name. Needs root, or btshare's helper."""
import sys

import btshare

seen = {}


def found(device):
    if seen.get(device.address) != device.name:
        seen[device.address] = device.name
        print("%s %4d dBm  %s" % (device.address, device.rssi, device.name or ""))


with btshare.join("scan-example", adapter=sys.argv[1] if len(sys.argv) > 1 else None) as bt:
    bt.scan(found, active=True)
    bt.run(10)
