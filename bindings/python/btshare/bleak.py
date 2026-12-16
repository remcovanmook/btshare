# SPDX-License-Identifier: BSD-2-Clause
"""A backend for bleak on btshare: bleak without bluetoothd and without D-Bus.

    from bleak import BleakScanner, BleakClient
    from btshare.bleak import BleakScannerBtshare, BleakClientBtshare

    devices = await BleakScanner.discover(backend=BleakScannerBtshare)
    async with BleakClient(address, backend=BleakClientBtshare) as client:
        value = await client.read_gatt_char("00002a00-0000-1000-8000-00805f9b34fb")

Both classes use one btshare adapter for the program, joined when it is first needed and left when
the program ends. configure() chooses the adapter and the name before that.

It works with bleak 0.22 and with bleak 1.0 and later, which differ in what a backend looks like.

What bleak has and this backend has not: a pairing that a person confirms.
"""
import asyncio
import atexit
import inspect
import os
import uuid as _uuid_module

from bleak.backends.characteristic import BleakGATTCharacteristic
from bleak.backends.client import BaseBleakClient
from bleak.backends.descriptor import BleakGATTDescriptor
from bleak.backends.device import BLEDevice
from bleak.backends.scanner import AdvertisementData, BaseBleakScanner
from bleak.backends.service import BleakGATTService, BleakGATTServiceCollection
from bleak.exc import BleakError

import btshare

_settings = {"name": None, "adapter": None}
_adapter = None


def configure(name=None, adapter=None):
    """Which adapter to join ("hci0", an address, or None for the first), and under what name."""
    _settings.update(name=name, adapter=adapter)


def adapter():
    """The program's btshare adapter, dispatching from the running asyncio loop."""
    global _adapter
    loop = asyncio.get_running_loop()
    if _adapter is None:
        _adapter = btshare.join(_settings["name"] or "bleak-%d" % os.getpid(), adapter=_settings["adapter"])
        _adapter.attach(loop)
        atexit.register(_adapter.leave)
    elif _adapter._loop is not loop:
        # a program that calls asyncio.run() more than once has a new loop each time: the adapter
        # goes with it, or nothing would dispatch and every call would wait until its time is up
        _adapter.attach(loop)
    return _adapter


def _full(u):
    """A UUID as bleak writes them: 128 bits, lower case."""
    u = str(u).lower()
    return u if len(u) == 36 else "0000%s-0000-1000-8000-00805f9b34fb" % u[-4:]


def _advertisement(device):
    """bleak's view of an advertisement, from the fields as they were on air."""
    name, manufacturer, service_data, services, tx_power = None, {}, {}, [], None
    for kind, value in device.fields():
        if kind in (0x08, 0x09):
            name = value.decode(errors="replace")
        elif kind in (0x02, 0x03):
            services += [_full(value[i:i + 2][::-1].hex()) for i in range(0, len(value) - 1, 2)]
        elif kind in (0x06, 0x07):
            services += [str(_uuid_module.UUID(bytes=bytes(value[i:i + 16][::-1]))) for i in range(0, len(value) - 15, 16)]
        elif kind == 0x16 and len(value) >= 2:
            service_data[_full(value[:2][::-1].hex())] = bytes(value[2:])
        elif kind == 0x21 and len(value) >= 16:
            service_data[str(_uuid_module.UUID(bytes=bytes(value[:16][::-1])))] = bytes(value[16:])
        elif kind == 0xff and len(value) >= 2:
            manufacturer[int.from_bytes(value[:2], "little")] = bytes(value[2:])
        elif kind == 0x0a and len(value) == 1:
            tx_power = int.from_bytes(value, "little", signed=True)
    return AdvertisementData(local_name=name, manufacturer_data=manufacturer, service_data=service_data,
                             service_uuids=services, tx_power=tx_power, rssi=device.rssi, platform_data=(device,))


class BleakScannerBtshare(BaseBleakScanner):
    """bleak's scanner on btshare. scanning_mode "passive" only listens; the default asks each device for its name."""

    def __init__(self, detection_callback=None, service_uuids=None, scanning_mode="active", **kwargs):
        super().__init__(detection_callback, service_uuids)
        self._active = scanning_mode != "passive"
        self._scan = None
        self._seen = {}  # address -> what is known of it: a name comes in a later report than the service UUIDs

    def _found(self, device):
        adv = _advertisement(device)
        known = self._seen.get(device.address)
        if known:  # one device, two forms of its advertisement: put together what both say
            adv = adv._replace(local_name=adv.local_name or known.local_name,
                               service_uuids=sorted(set(adv.service_uuids) | set(known.service_uuids)),
                               manufacturer_data={**known.manufacturer_data, **adv.manufacturer_data},
                               service_data={**known.service_data, **adv.service_data})
        self._seen[device.address] = adv
        if not self.is_allowed_uuid(adv.service_uuids):
            return
        details = {"random": device.random}
        if _KEYED:  # bleak 1.0 and later: the key first, by which it knows a device again
            ble = self.create_or_update_device(device.address, device.address, adv.local_name, details, adv)
        else:
            ble = self.create_or_update_device(device.address, adv.local_name, details, adv)
        self.call_detection_callbacks(ble, adv)

    async def start(self):
        if self._scan:
            raise BleakError("the scanner is running already")
        self._seen.clear()
        self.seen_devices = {}
        try:
            self._scan = adapter().scan(self._found, active=self._active)
        except btshare.BtshareError as e:
            raise BleakError(str(e)) from e

    async def stop(self):
        if self._scan:
            self._scan.remove()
            self._scan = None

    def set_scanning_filter(self, **kwargs):
        raise NotImplementedError("give service_uuids when making the scanner")


# bleak changed what a backend looks like between its versions 0.22 and 1.0: there a service and a
# characteristic became classes to fill in, where before a backend made its own. Both are served.
_FILLED_IN = "handle" in inspect.signature(BleakGATTCharacteristic.__init__).parameters
_KEYED = "key" in inspect.signature(BaseBleakScanner.create_or_update_device).parameters

if _FILLED_IN:
    def _descriptor(remote, characteristic):
        return BleakGATTDescriptor(remote, remote.handle, remote.uuid, characteristic)

    def _service(handle, uuid):
        return BleakGATTService(None, handle, uuid)

    def _characteristic(remote, max_write, service):
        return BleakGATTCharacteristic(remote, remote.handle, remote.uuid, remote.properties, max_write, service)
else:
    class _Service(BleakGATTService):
        def __init__(self, handle, uuid):
            super().__init__(None)
            self._handle, self._uuid, self._characteristics = handle, uuid, []

        @property
        def handle(self):
            return self._handle

        @property
        def uuid(self):
            return self._uuid

        @property
        def characteristics(self):
            return self._characteristics

        def add_characteristic(self, characteristic):
            self._characteristics.append(characteristic)

    class _Characteristic(BleakGATTCharacteristic):
        @property
        def service_uuid(self):
            return self.obj.service_uuid

        @property
        def service_handle(self):
            return self.obj.service_handle

        @property
        def handle(self):
            return self.obj.handle

        @property
        def uuid(self):
            return self.obj.uuid

        @property
        def properties(self):
            return self.obj.properties

        @property
        def descriptors(self):
            return self.__dict__.setdefault("_descs", [])

        def get_descriptor(self, specifier):
            for d in self.descriptors:
                if specifier in (d.handle, d.uuid):
                    return d
            return None

        def add_descriptor(self, descriptor):
            self.descriptors.append(descriptor)

    class _Descriptor(BleakGATTDescriptor):
        def __init__(self, remote, characteristic):
            super().__init__(remote)
            self._characteristic = characteristic

        @property
        def characteristic_uuid(self):
            return self._characteristic.uuid

        @property
        def characteristic_handle(self):
            return self._characteristic.handle

        @property
        def uuid(self):
            return self.obj.uuid

        @property
        def handle(self):
            return self.obj.handle

    def _descriptor(remote, characteristic):
        return _Descriptor(remote, characteristic)

    def _service(handle, uuid):
        return _Service(handle, uuid)

    def _characteristic(remote, max_write, service):
        return _Characteristic(remote, max_write)


class BleakClientBtshare(BaseBleakClient):
    """bleak's client on btshare."""

    def __init__(self, address_or_ble_device, **kwargs):
        super().__init__(address_or_ble_device, **kwargs)
        self._random = isinstance(address_or_ble_device, BLEDevice) and bool((address_or_ble_device.details or {}).get("random"))
        self._client = None
        self._callbacks = {}
        self._pair = bool(kwargs.get("pair"))

    @property
    def is_connected(self):
        return self._client is not None and self._client.is_connected

    @property
    def mtu_size(self):
        return self._client.mtu if self._client else 23

    def _on_disconnect(self):
        self._client = None
        if self._disconnected_callback:
            self._disconnected_callback()

    def _on_notify(self, handle, data):
        callback = self._callbacks.get(handle)
        if callback:
            callback(bytearray(data))

    async def _connect(self, encrypted, pair):
        try:
            self._client = await asyncio.wait_for(
                adapter().gatt_connect_async(self.address, encrypted=encrypted, pair=pair, random=self._random,
                                             on_notify=self._on_notify, on_disconnect=self._on_disconnect),
                self._timeout + 30 if pair else self._timeout)
        except btshare.BtshareError as e:
            raise BleakError(str(e)) from e
        self.services = BleakGATTServiceCollection()
        services, chars = {}, {}
        for remote in self._client.characteristics:
            if remote.service_handle not in services:
                services[remote.service_handle] = _service(remote.service_handle, remote.service_uuid)
                self.services.add_service(services[remote.service_handle])
            chars[remote.handle] = _characteristic(remote, lambda: self.mtu_size - 3, services[remote.service_handle])
            self.services.add_characteristic(chars[remote.handle])
        for remote in self._client.descriptors:
            if remote.characteristic_handle in chars:
                self.services.add_descriptor(_descriptor(remote, chars[remote.characteristic_handle]))

    async def connect(self, pair=False, **kwargs):
        if self.is_connected:
            raise BleakError("connected already")
        pair = bool(pair) or self._pair  # bleak 1.0 and later say it here; before, it was ours to take at the start
        await self._connect(pair, pair)
        return True

    async def disconnect(self):
        if self._client:
            self._client.close()
            self._client = None
            self._callbacks.clear()
            # ours to say: the library tells of an end only when the device ended it
            if self._disconnected_callback:
                self._disconnected_callback()
        return True

    async def pair(self, *args, **kwargs):
        """Pair, and go on encrypted. The GATT connection is made again for it."""
        if self._client:
            self._client.close()
            self._client = None
            await asyncio.sleep(2.5)  # the kernel ends the link when nobody uses it; the next one starts clean
        await self._connect(True, True)
        return True

    async def unpair(self):
        try:
            adapter().forget(self.address)
        except btshare.BtshareError as e:
            raise BleakError(str(e)) from e
        return True

    async def get_services(self, **kwargs):
        return self.services

    def _handle_of(self, specifier):
        if isinstance(specifier, BleakGATTCharacteristic):
            return specifier.handle
        characteristic = self.services.get_characteristic(specifier)
        if not characteristic:
            raise BleakError("characteristic %s was not found" % specifier)
        return characteristic.handle

    def _connected(self):
        if not self.is_connected:
            raise BleakError("not connected")
        return self._client

    async def read_gatt_char(self, char_specifier, **kwargs):
        try:
            return bytearray(await self._connected().read_async(self._handle_of(char_specifier)))
        except btshare.BtshareError as e:
            raise BleakError(str(e)) from e

    async def write_gatt_char(self, characteristic, data, response):
        try:
            await self._connected().write_async(self._handle_of(characteristic), bytes(data), with_answer=bool(response))
        except btshare.BtshareError as e:
            raise BleakError(str(e)) from e

    async def start_notify(self, characteristic, callback, **kwargs):
        handle = self._handle_of(characteristic)
        self._callbacks[handle] = callback
        try:
            await self._connected().subscribe_async(handle, True)
        except btshare.BtshareError as e:
            self._callbacks.pop(handle, None)
            raise BleakError(str(e)) from e

    async def stop_notify(self, char_specifier):
        handle = self._handle_of(char_specifier)
        self._callbacks.pop(handle, None)
        try:
            await self._connected().subscribe_async(handle, False)
        except btshare.BtshareError as e:
            raise BleakError(str(e)) from e

    async def read_gatt_descriptor(self, descriptor, **kwargs):
        # bleak 1.0 and later give the descriptor, bleak before it its handle
        try:
            return bytearray(await self._connected().read_async(getattr(descriptor, "handle", descriptor)))
        except btshare.BtshareError as e:
            raise BleakError(str(e)) from e

    async def write_gatt_descriptor(self, descriptor, data):
        try:
            await self._connected().write_async(getattr(descriptor, "handle", descriptor), bytes(data), with_answer=True)
        except btshare.BtshareError as e:
            raise BleakError(str(e)) from e
