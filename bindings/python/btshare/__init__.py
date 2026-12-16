# SPDX-License-Identifier: BSD-2-Clause
"""btshare for Python: several programs on one Bluetooth adapter, with no daemon in charge.

This loads the shared library (libbtshare.so.0) and wraps its calls. Nothing is compiled.

    import btshare

    with btshare.join("myprogram", adapter="hci0") as bt:
        bt.advertise(name="my-name", connectable=True)
        bt.scan(lambda device: print(device.address, device.name), active=True)
        bt.run(10)          # seconds; or use bt.fileno() and bt.dispatch() in a loop of your own

The library starts no threads. Every function that you give is called from dispatch(), and so from
run() and from an asyncio loop after attach(). docs/DESIGN.md in the repository says what the
library does and why.
"""

import ctypes
import ctypes.util
import errno
import os
import select
import socket
import time
from ctypes import CFUNCTYPE, POINTER, Structure, Union, c_char_p, c_int, c_ubyte, c_uint, c_void_p

__all__ = ["join", "Adapter", "Item", "Characteristic", "Device", "BtshareError", "ABI"]

ABI = 0  # the version of the interface these structures were written for: bts_abi()

# enum bts_kind, bts_item_state, bts_transport, bts_security, bts_adapter_state
_ADVERT, _SCAN, _LISTEN, _PAIRING, _GATT_SERVICE = 1, 2, 3, 4, 5
PENDING, UP, DOWN = 0, 1, 2
_TRANSPORTS = {"l2cap": 1, "rfcomm": 2, "gatt": 3}
_ADAPTER_STATES = ("gone", "back", "off", "on")
_CHRC_READ, _CHRC_WRITE_NO_ANSWER, _CHRC_WRITE, _CHRC_NOTIFY = 0x02, 0x04, 0x08, 0x10


class BtshareError(OSError):
    """A call of the library failed: errno, and the library's own words for it."""


# ---- the library's structures (include/btshare.h); tests/test_layout.py checks them against C ----

_adapter_cb = CFUNCTYPE(None, c_void_p, c_int, c_void_p)
_notice_cb = CFUNCTYPE(None, c_void_p, c_int, c_void_p)


class _Events(Structure):
    _fields_ = [("adapter", _adapter_cb)]


class _Config(Structure):
    _fields_ = [("name", c_char_p), ("adapter", c_char_p), ("events", POINTER(_Events)), ("user", c_void_p),
                ("run_dir", c_char_p), ("key_dir", c_char_p)]


class _Advert(Structure):
    _fields_ = [("data", c_void_p), ("data_len", c_uint), ("scan_rsp", c_void_p), ("scan_rsp_len", c_uint),
                ("connectable", c_int), ("discoverable", c_int), ("min_ms", c_uint), ("max_ms", c_uint)]


class _Found(Structure):
    _fields_ = [("address", c_char_p), ("random", c_int), ("rssi", c_int), ("connectable", c_int),
                ("data", POINTER(c_ubyte)), ("data_len", c_uint)]


_found_cb = CFUNCTYPE(None, c_void_p, POINTER(_Found), c_void_p)


class _Scan(Structure):
    _fields_ = [("active", c_int), ("ad_type", c_ubyte), ("value", c_void_p), ("value_len", c_uint),
                ("repeat_ms", c_uint), ("found", _found_cb)]


class _Peer(Structure):
    _fields_ = [("address", c_char_p), ("random", c_int)]


_accepted_cb = CFUNCTYPE(None, c_void_p, c_int, POINTER(_Peer), c_void_p)


class _Listen(Structure):
    _fields_ = [("transport", c_int), ("number", c_uint), ("security", c_int), ("accepted", _accepted_cb),
                ("service_uuid", c_void_p), ("service_uuid_len", c_uint), ("service_name", c_char_p)]


_allow_cb = CFUNCTYPE(c_int, c_void_p, POINTER(_Peer), c_void_p)
_paired_cb = CFUNCTYPE(None, c_void_p, POINTER(_Peer), c_int, c_void_p)


class _Pairing(Structure):
    _fields_ = [("seconds", c_uint), ("allow", _allow_cb), ("paired", _paired_cb)]


class _Chrc(Structure):
    _fields_ = [("uuid", c_void_p), ("uuid_len", c_uint), ("properties", c_uint), ("encrypted", c_int)]


_read_cb = CFUNCTYPE(c_int, c_void_p, c_uint, POINTER(_Peer), POINTER(c_ubyte), c_void_p)
_write_cb = CFUNCTYPE(c_int, c_void_p, c_uint, POINTER(_Peer), POINTER(c_ubyte), c_uint, c_void_p)
_subscribed_cb = CFUNCTYPE(None, c_void_p, c_uint, POINTER(_Peer), c_int, c_void_p)


class _Gatt(Structure):
    _fields_ = [("uuid", c_void_p), ("uuid_len", c_uint), ("chrcs", POINTER(_Chrc)), ("n_chrcs", c_uint),
                ("read", _read_cb), ("write", _write_cb), ("subscribed", _subscribed_cb)]


class _SpecUnion(Union):
    _fields_ = [("advert", _Advert), ("scan", _Scan), ("listen", _Listen), ("pairing", _Pairing), ("gatt", _Gatt)]


class _Spec(Structure):
    _anonymous_ = ("u",)
    _fields_ = [("kind", c_int), ("u", _SpecUnion), ("notice", _notice_cb), ("user", c_void_p)]


# with the C library's errno: the reason for a failure is in it when the function is called
_done_cb = CFUNCTYPE(None, c_void_p, c_int, c_void_p, use_errno=True)


class _Target(Structure):
    _fields_ = [("address", c_char_p), ("random", c_int), ("transport", c_int), ("number", c_uint),
                ("security", c_int), ("pair", c_int), ("done", _done_cb), ("user", c_void_p)]


_STRUCTURES = {"bts_events": _Events, "bts_config": _Config, "bts_advert": _Advert, "bts_found": _Found,
               "bts_scan": _Scan, "bts_peer": _Peer, "bts_listen": _Listen, "bts_pairing": _Pairing,
               "bts_chrc": _Chrc, "bts_gatt": _Gatt, "bts_spec": _Spec, "bts_target": _Target}

# ---- loading ----

_lib = None


def _library():
    """The shared library, loaded once. BTSHARE_LIB names another file than the installed one."""
    global _lib
    if _lib is not None:
        return _lib
    name = os.environ.get("BTSHARE_LIB") or ctypes.util.find_library("btshare") or "libbtshare.so.%d" % ABI
    try:
        lib = ctypes.CDLL(name, use_errno=True)
    except OSError as e:
        raise BtshareError(errno.ENOENT, "the btshare library is not installed, or not found (%s): %s" % (name, e)) from None
    lib.bts_abi.restype = c_int
    if lib.bts_abi() != ABI:
        raise BtshareError(errno.EPROTO, "the btshare library has interface %d, and this module is for %d" % (lib.bts_abi(), ABI))
    lib.bts_why.restype = c_char_p
    lib.bts_join.restype = c_void_p
    lib.bts_join.argtypes = [POINTER(_Config)]
    lib.bts_leave.argtypes = [c_void_p]
    lib.bts_fd.argtypes = [c_void_p]
    lib.bts_dispatch.argtypes = [c_void_p]
    lib.bts_add.restype = c_void_p
    lib.bts_add.argtypes = [c_void_p, POINTER(_Spec)]
    lib.bts_remove.argtypes = [c_void_p]
    lib.bts_state.argtypes = [c_void_p]
    lib.bts_number.restype = c_uint
    lib.bts_number.argtypes = [c_void_p]
    lib.bts_notify.argtypes = [c_void_p, c_uint, c_void_p, c_uint]
    lib.bts_connect.argtypes = [c_void_p, POINTER(_Target)]
    lib.bts_disconnect.argtypes = [c_void_p, c_int]
    lib.bts_forget.argtypes = [c_void_p, c_char_p]
    lib.bts_adapter.restype = c_char_p
    lib.bts_adapter.argtypes = [c_void_p]
    lib.bts_index.argtypes = [c_void_p]
    lib.bts_keys.argtypes = [c_void_p]
    _lib = lib
    return lib


def _failed():
    lib = _library()
    why = lib.bts_why()
    return BtshareError(ctypes.get_errno() or errno.EIO, why.decode(errors="replace") if why else "the call failed")


def _uuid(value):
    """A UUID as the library takes it: 2 or 16 bytes, as it is written. From an int, a str or bytes."""
    if isinstance(value, int):
        return value.to_bytes(2, "big")
    if isinstance(value, str):
        value = bytes.fromhex(value.replace("-", ""))
    value = bytes(value)
    if len(value) not in (2, 16):
        raise ValueError("a UUID is 2 or 16 bytes: 0x180f, 'ff10', or '6e400001-b5a3-f393-e0a9-e50e24dcca9e'")
    return value


def _channel(fd, transport):
    """The socket of a channel, as a Python socket: the program's, to read, write and close."""
    if transport == "rfcomm":
        sock = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_STREAM, socket.BTPROTO_RFCOMM, fileno=fd)
    else:
        sock = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_SEQPACKET, socket.BTPROTO_L2CAP, fileno=fd)
    sock.setblocking(True)  # the library's sockets do not block; a Python socket does until told otherwise
    return sock


class Device:
    """A device that a scan heard. data is the advertisement as it was on air."""

    def __init__(self, found):
        self.address = found.address.decode()
        self.random = bool(found.random)
        self.rssi = found.rssi
        self.connectable = bool(found.connectable)
        self.data = bytes(found.data[:found.data_len])

    def fields(self):
        """The advertisement's fields: (type, value) pairs."""
        out, i, d = [], 0, self.data
        while i + 1 < len(d) and d[i]:
            out.append((d[i + 1], d[i + 2:i + 1 + d[i]]))
            i += d[i] + 1
        return out

    @property
    def name(self):
        """The device's name, if the advertisement has one (a scan that asks actively gets more of them)."""
        for kind, value in self.fields():
            if kind in (0x08, 0x09):
                return value.decode(errors="replace")
        return None

    def __repr__(self):
        return "Device(%s, %d dBm, %r)" % (self.address, self.rssi, self.name)


class Characteristic:
    """One characteristic of a GATT service.

    read: a function (peer_address) -> bytes. write: a function (peer_address, data), which may raise
    to refuse. subscribed: a function (peer_address, on). notify=True lets devices subscribe.
    """

    def __init__(self, uuid, read=None, write=None, notify=False, subscribed=None, encrypted=False, write_without_answer=False):
        self.uuid = _uuid(uuid)
        self.read, self.write, self.subscribed = read, write, subscribed
        self.notify, self.encrypted, self.write_without_answer = notify, encrypted, write_without_answer


class Item:
    """Something that was added: an advertisement, a scan, a listener, a pairing window, a GATT service."""

    def __init__(self, adapter, kind):
        self._adapter, self._kind, self._handle = adapter, kind, None
        self._keep = []  # what the library points to, for as long as the item exists
        self.on_state = None  # a function (state): "pending", "up" or "down"

    @property
    def state(self):
        if not self._handle:
            return "removed"
        return ("pending", "up", "down")[_library().bts_state(self._handle)]

    @property
    def number(self):
        """A listener's PSM or RFCOMM channel."""
        return _library().bts_number(self._handle) if self._handle else 0

    def notify(self, characteristic, data):
        """A new value of a GATT service's characteristic (its index), to the devices that subscribed."""
        data = bytes(data)
        if _library().bts_notify(self._handle, characteristic, data, len(data)) < 0:
            raise _failed()

    def remove(self):
        if self._handle:
            _library().bts_remove(self._handle)
            self._handle = None
            self._adapter._items.discard(self)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.remove()


class Adapter:
    """An adapter that this program has joined. Use join() to make one."""

    def __init__(self, name, adapter=None, on_adapter=None, run_dir=None, key_dir=None):
        lib = _library()
        self._items, self._pending, self._loop = set(), {}, None
        self._on_adapter = on_adapter
        self._adapter_cb = _adapter_cb(self._adapter_event)
        self._events = _Events(self._adapter_cb)
        config = _Config(name.encode(), adapter.encode() if adapter else None, ctypes.pointer(self._events), None,
                         run_dir.encode() if run_dir else None, key_dir.encode() if key_dir else None)
        self._handle = lib.bts_join(ctypes.byref(config))
        if not self._handle:
            raise _failed()
        self.name = name

    def _adapter_event(self, b, state, user):
        if self._on_adapter:
            self._on_adapter(_ADAPTER_STATES[state])

    # ---- what the adapter is ----

    @property
    def address(self):
        return _library().bts_adapter(self._handle).decode()

    @property
    def index(self):
        """N in hciN now; -1 while the adapter is gone."""
        return _library().bts_index(self._handle)

    @property
    def keys(self):
        """How many devices had keys at the last load."""
        return _library().bts_keys(self._handle)

    # ---- the event loop ----

    def fileno(self):
        return _library().bts_fd(self._handle)

    def dispatch(self):
        """Let the library work, and call the program's functions. Call it when fileno() is readable."""
        if self._handle and _library().bts_dispatch(self._handle) < 0:
            raise BtshareError(errno.EIO, "the kernel's Bluetooth management socket has failed")

    def run(self, seconds=None, until=None):
        """Dispatch for some seconds, or until the function `until` says so, or for ever."""
        end = None if seconds is None else time.monotonic() + seconds
        while self._handle and not (until and until()):
            wait = None if end is None else end - time.monotonic()
            if wait is not None and wait <= 0:
                break
            if until is not None:  # look at it now and then, whatever the library has to do
                wait = 0.2 if wait is None else min(wait, 0.2)
            if select.select([self.fileno()], [], [], wait)[0]:
                self.dispatch()

    def attach(self, loop=None):
        """Dispatch from an asyncio loop, whenever the library has something to do."""
        import asyncio
        self._loop = loop or asyncio.get_event_loop()
        self._loop.add_reader(self.fileno(), self.dispatch)

    def leave(self):
        if self._handle:
            if self._loop:
                self._loop.remove_reader(self.fileno())
                self._loop = None
            _library().bts_leave(self._handle)
            self._handle = None
            for item in self._items:
                item._handle = None
            self._items.clear()
            self._pending.clear()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.leave()

    # ---- add ----

    def _add(self, item, spec):
        def notice(handle, state, user):
            if item.on_state:
                item.on_state(("pending", "up", "down")[state])
        cb = _notice_cb(notice)
        item._keep += [cb, spec]
        spec.notice = cb
        item._handle = _library().bts_add(self._handle, ctypes.byref(spec))
        if not item._handle:
            raise _failed()
        self._items.add(item)
        return item

    def advertise(self, data=None, name=None, scan_response=None, connectable=False, discoverable=None,
                  interval_ms=None, on_state=None):
        """Advertise. data is the advertisement as it goes on air; or give a name."""
        if data is None:
            encoded = (name or "").encode()[:26]
            data = bytes([len(encoded) + 1, 0x09]) + encoded
        data, scan_response = bytes(data), bytes(scan_response or b"")
        item = Item(self, _ADVERT)
        item.on_state = on_state
        d, s = ctypes.create_string_buffer(data, len(data)), ctypes.create_string_buffer(scan_response, len(scan_response))
        item._keep += [d, s]
        lo, hi = (interval_ms, interval_ms) if isinstance(interval_ms, int) else (interval_ms or (0, 0))
        spec = _Spec(kind=_ADVERT)
        spec.advert = _Advert(ctypes.cast(d, c_void_p), len(data), ctypes.cast(s, c_void_p), len(scan_response),
                              int(connectable), int(connectable if discoverable is None else discoverable), lo, hi)
        return self._add(item, spec)

    def scan(self, found, active=False, uuid=None, ad_type=0, value=b"", repeat_ms=0, on_state=None):
        """Scan: found(device) for each device heard. uuid filters on a 128-bit service; or ad_type and value."""
        if uuid is not None:
            u = _uuid(uuid)
            ad_type, value = (0x07, u[::-1]) if len(u) == 16 else (0x03, u[::-1])  # on air: the last byte first
        value = bytes(value)
        item = Item(self, _SCAN)
        item.on_state = on_state

        def on_found(handle, device, user):
            found(Device(device.contents))
        cb, v = _found_cb(on_found), ctypes.create_string_buffer(value, len(value))
        item._keep += [cb, v]
        spec = _Spec(kind=_SCAN)
        spec.scan = _Scan(int(active), ad_type, ctypes.cast(v, c_void_p), len(value), repeat_ms, cb)
        return self._add(item, spec)

    def listen(self, accepted, transport="l2cap", number=0, encrypted=False, service_uuid=None, service_name=None, on_state=None):
        """Listen: accepted(sock, peer_address) for each connection. With service_uuid, an RFCOMM service that devices can find."""
        item = Item(self, _LISTEN)
        item.on_state = on_state

        def on_accept(handle, fd, peer, user):
            accepted(_channel(fd, transport), peer.contents.address.decode())
        cb = _accepted_cb(on_accept)
        u = _uuid(service_uuid) if service_uuid is not None else b""
        ub = ctypes.create_string_buffer(u, len(u))
        item._keep += [cb, ub]
        spec = _Spec(kind=_LISTEN)
        spec.listen = _Listen(_TRANSPORTS[transport], number, 1 if encrypted else 0, cb,
                              ctypes.cast(ub, c_void_p) if u else None, len(u), service_name.encode() if service_name else None)
        return self._add(item, spec)

    def pairing_window(self, seconds=0, allow=None, paired=None, on_state=None):
        """Let other devices pair with this machine. allow(peer_address) -> bool; paired(peer_address, ok)."""
        item = Item(self, _PAIRING)
        item.on_state = on_state

        def on_allow(handle, peer, user):
            return int(bool(allow(peer.contents.address.decode())))

        def on_paired(handle, peer, ok, user):
            if paired:
                paired(peer.contents.address.decode(), bool(ok))
        a, p = (_allow_cb(on_allow) if allow else _allow_cb()), _paired_cb(on_paired)
        item._keep += [a, p]
        spec = _Spec(kind=_PAIRING)
        spec.pairing = _Pairing(seconds, a, p)
        return self._add(item, spec)

    def gatt_service(self, uuid, characteristics, on_state=None):
        """Offer a GATT service. characteristics: a list of Characteristic; notify() takes an index into it."""
        item = Item(self, _GATT_SERVICE)
        item.on_state = on_state
        chrcs = list(characteristics)
        su = _uuid(uuid)
        sub = ctypes.create_string_buffer(su, len(su))
        array = (_Chrc * len(chrcs))()
        for i, c in enumerate(chrcs):
            cu = ctypes.create_string_buffer(c.uuid, len(c.uuid))
            item._keep.append(cu)
            props = (_CHRC_READ if c.read else 0) | (_CHRC_WRITE if c.write else 0) | (_CHRC_NOTIFY if c.notify else 0) | \
                    (_CHRC_WRITE_NO_ANSWER if c.write and c.write_without_answer else 0)
            array[i] = _Chrc(ctypes.cast(cu, c_void_p), len(c.uuid), props, int(c.encrypted))

        def on_read(handle, index, peer, out, user):
            try:
                value = bytes(chrcs[index].read(peer.contents.address.decode()))[:512]
            except Exception:  # a refusal, to the device
                return -1
            ctypes.memmove(out, value, len(value))
            return len(value)

        def on_write(handle, index, peer, data, length, user):
            try:
                chrcs[index].write(peer.contents.address.decode(), bytes(data[:length]))
            except Exception:
                return -1
            return 0

        def on_subscribed(handle, index, peer, on, user):
            if chrcs[index].subscribed:
                chrcs[index].subscribed(peer.contents.address.decode(), bool(on))
        r, w, s = _read_cb(on_read), _write_cb(on_write), _subscribed_cb(on_subscribed)
        item._keep += [sub, array, r, w, s]
        spec = _Spec(kind=_GATT_SERVICE)
        spec.gatt = _Gatt(ctypes.cast(sub, c_void_p), len(su), array, len(chrcs), r, w, s)
        return self._add(item, spec)

    # ---- connect ----

    def connect(self, address, done, transport="l2cap", number=0, encrypted=False, pair=False, random=False):
        """Open a channel to a device. done(sock, error): a socket, or None and a BtshareError."""
        token = object()

        def on_done(b, fd, user):
            self._pending.pop(token, None)
            if fd < 0:
                done(None, _failed())
            else:
                done(_channel(fd, transport), None)
        cb = _done_cb(on_done)
        self._pending[token] = cb
        target = _Target(address.encode(), int(random), _TRANSPORTS[transport], number, 1 if encrypted else 0, int(pair), cb, None)
        if _library().bts_connect(self._handle, ctypes.byref(target)) < 0:
            self._pending.pop(token, None)
            raise _failed()

    def connect_wait(self, address, timeout=60, **how):
        """connect(), and dispatch until the channel is open: the socket, or a BtshareError is raised."""
        result = []
        self.connect(address, lambda sock, error: result.append((sock, error)), **how)
        self.run(timeout, until=lambda: result)
        if not result:
            raise BtshareError(errno.ETIMEDOUT, "no answer from %s" % address)
        if result[0][1]:
            raise result[0][1]
        return result[0][0]

    async def connect_async(self, address, **how):
        """connect(), for asyncio: await the socket. Call attach() first."""
        import asyncio
        future = (self._loop or asyncio.get_event_loop()).create_future()

        def done(sock, error):
            if error:
                future.set_exception(error)
            else:
                future.set_result(sock)
        self.connect(address, done, **how)
        return await future

    def forget(self, address):
        """Forget the pairing with a device."""
        if _library().bts_forget(self._handle, address.encode()) < 0:
            raise _failed()


def join(name, adapter=None, on_adapter=None, run_dir=None, key_dir=None):
    """Join an adapter ("hci0", its address, or None for the first) under a name that is unique on the machine.

    on_adapter(state) hears "gone", "back", "off" and "on". Raises BtshareError: for one, with
    errno EADDRINUSE when bluetoothd or another program that does not share has the adapter.
    """
    return Adapter(name, adapter, on_adapter, run_dir, key_dir)
