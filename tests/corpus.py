"""Write the example inputs for the fuzz targets into tests/corpus/ (run from the repository's root)."""
import os
import struct

h = bytes.fromhex


def pk(b):
    return struct.pack('<H', len(b)) + b


def w(target, name, b):
    os.makedirs(f'tests/corpus/{target}', exist_ok=True)
    with open(f'tests/corpus/{target}/{name}', 'wb') as f:
        f.write(b)


def sdp(op, params):
    return bytes([op, 0, 1]) + struct.pack('>H', len(params)) + params


def err(op, handle):
    return bytes([0x01, op]) + struct.pack('<H', handle) + b'\x0a'


# SDP: two bytes that choose the packet size, then requests
pat = h('3503190100')
attrs = h('35050a0000ffff')
pat128 = h('35111c6e400001b5a3f393e0a9e50e24dcca9e')
mtu = struct.pack('<H', 672 - 48)
w('sdp', 'search-attr', mtu + pk(sdp(6, pat + b'\xff\xff' + attrs + b'\0')))
w('sdp', 'search', mtu + pk(sdp(2, pat + b'\x00\x10\0')))
w('sdp', 'attr', mtu + pk(sdp(4, h('00010001ffff') + attrs + b'\0')))
w('sdp', 'attr-ids', mtu + pk(sdp(4, h('000000000040') + h('3506090001090004') + b'\0')))
w('sdp', 'small-mtu-continued', struct.pack('<H', 0) + pk(sdp(6, pat + b'\x00\x20' + attrs + b'\0'))
  + pk(sdp(6, pat + b'\x00\x20' + attrs + h('080000303900001300'))))
w('sdp', 'uuid128', mtu + pk(sdp(6, pat128 + b'\xff\xff' + attrs + b'\0')))

# the GATT server: what a device asks
w('gatt', 'discover', pk(h('02f700')) + pk(h('100100ffff0028')) + pk(h('080100ffff0328')) + pk(h('040100ffff'))
  + pk(h('0a0300')) + pk(h('0c03000100')))
w('gatt', 'find-by-type', pk(h('060100ffff0028edfe')) + pk(h('080100ffff002a')) + pk(h('0e03000500')))
w('gatt', 'write', pk(h('02f700')) + pk(h('1209000200')) + pk(h('520300') + b'abc') + pk(h('1203000102')) + pk(h('1e')))
w('gatt', 'prepared', pk(h('1603000000') + b'part one') + pk(h('1603000800') + b'part two') + pk(h('1801'))
  + pk(h('1603000000') + b'x') + pk(h('1800')))

# the GATT client: what a device answers
w('gattc', 'table', pk(h('03f700'))
  + pk(h('1106') + h('010005000018') + h('060009000118') + h('10001300edfe')) + pk(err(0x10, 0x14))
  + pk(h('0907') + h('0200020300002a') + h('1100121200192a')) + pk(err(0x08, 0x13))
  + pk(h('0501') + h('13000229')) + pk(err(0x04, 0x14))
  + pk(h('0b') + b'value') + pk(h('13')) + pk(h('0b') + b'v' * 22) + pk(h('0d') + b'rest')
  + pk(h('1b1200') + b'note') + pk(h('1d1200') + b'ind') + pk(h('1712000000') + b'\1\2\3') + pk(h('19')))
w('gattc', 'errors', pk(h('03f700')) + pk(err(0x10, 1)) + pk(err(0x08, 1)) + pk(err(0x04, 1)) + pk(h('021700')) + pk(h('0a0100')))
w('gattc', 'uuid128', pk(h('031700')) + pk(h('111401000500') + bytes(range(16))) + pk(err(0x10, 6))
  + pk(h('09150200100300') + bytes(range(16))) + pk(err(0x08, 4))
  + pk(h('05020400') + bytes(range(16))) + pk(err(0x04, 5)))

# scanning: the field a scan looks for, its value, then the kernel's events
ad = h('020106') + h('0909') + b'share-t1' + h('11066e400001b5a3f393e0a9e50e24dcca9e')
ev = h('112233445566') + b'\x01' + b'\xc4' + h('00000000') + struct.pack('<H', len(ad)) + ad
w('scan', 'found', b'\x09\x05share' + pk(ev) + pk(ev + b'\0') + pk(b'\x05\x00' + ev))
long_ad = (h('1eff') + b'x' * 29) * 9
ev2 = h('aabbccddeeff') + b'\x02' + b'\xb0' + h('04000000') + struct.pack('<H', len(long_ad)) + long_ad
w('scan', 'long', b'\xff\x02xx' + pk(ev2) + pk(ev2 + b'\0'))

# key files
K = '000102030405060708090A0B0C0D0E0F'
w('keys', 'both', (f"[General]\nName=box\nAddressType=public\n\n[LinkKey]\nKey={K}\nType=8\nPINLength=0\n\n"
                   f"[LongTermKey]\nKey={K}\nAuthenticated=0\nEncSize=16\nEDiv=0\nRand=0\n\n"
                   f"[IdentityResolvingKey]\nKey={K}\n").encode())
w('keys', 'old-name', (f"[General]\nAddressType=static\n\n[SlaveLongTermKey]\nKey={K}\n"
                       f"Authenticated=1\nEncSize=16\nEDiv=12\nRand=34\n").encode())
