# What can be checked without a Bluetooth adapter.
import btshare

def ok(what, cond):
    print(("ok: " if cond else "FAIL: ") + what)
    if not cond:
        raise SystemExit(1)

ok("the module is there, with interface %d" % btshare.ABI, btshare.ABI == 0)
ok("the constants", btshare.L2CAP == 1 and btshare.RFCOMM == 2 and btshare.READ == 2 and btshare.NOTIFY == 0x10)
try:
    btshare.join("a name with spaces")
    ok("a bad name is refused", False)
except OSError as e:
    ok("a bad name is refused, with words: %s" % e, len(str(e)) > 5)
try:
    btshare.join("test", "hci250")
    ok("an adapter that is not there is refused", False)
except OSError as e:
    ok("an adapter that is not there is refused", True)
try:
    btshare.read(-1, 10)
    ok("reading what is no channel fails", False)
except OSError:
    ok("reading what is no channel fails", True)
