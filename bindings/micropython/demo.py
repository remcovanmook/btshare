# A GATT client: what a device has, its readable values, and its notifications for a few seconds.
#   sudo ./micropython demo.py ADAPTER ADDRESS
import sys, time, select
import btshare

if len(sys.argv) != 3:
    print("usage: micropython demo.py ADAPTER ADDRESS")
    raise SystemExit(2)

bt = btshare.join("upy-demo", sys.argv[1])
state = {"client": None, "end": 0}

def uuid(b):
    return "".join("%02x" % x for x in b)

def connected(client, why):
    if client is None:
        print("no connection:", why)
        state["end"] = 1
        return
    state["client"] = client
    state["end"] = time.time() + 6
    print("connected, packets of %d bytes" % client.mtu())
    for handle, props, u, service, service_handle in client.characteristics():
        print("  %#06x  service %s  characteristic %s  properties %#04x" % (handle, uuid(service), uuid(u), props))
    for handle, of, u in client.descriptors():
        print("  %#06x  descriptor %s of %#06x" % (handle, uuid(u), of))
    for handle, props, u, service, service_handle in client.characteristics():
        if props & btshare.READ:
            client.read(handle, lambda status, data, u=u: print("  read %s:" % uuid(u), data if status == 0 else "refused (%#x)" % status))
        if props & (btshare.NOTIFY | 0x20):
            client.subscribe(handle)

def notified(handle, data):
    print("  notification from %#06x:" % handle, data)

bt.gatt_connect(sys.argv[2], connected, notified=notified, disconnected=lambda: print("the device has gone"))
poller = select.poll()
poller.register(bt.fd(), select.POLLIN)
while not state["end"] or time.time() < state["end"]:
    poller.poll(500)
    bt.dispatch()
if state["client"]:
    state["client"].close()
bt.leave()
