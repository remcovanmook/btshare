// SPDX-License-Identifier: BSD-2-Clause
// btshare for Node.js: several programs on one Bluetooth adapter on Linux, with no daemon in charge.
//
//   const btshare = require('btshare')
//   const bt = btshare.join({ name: 'myprogram', adapter: 'hci0' })
//   bt.advertise({ name: 'my-name', connectable: true })
//   bt.scan({ active: true, found: d => console.log(d.address, d.name) })
//   const channel = await bt.connect({ address: 'AA:BB:CC:DD:EE:FF', number: 0x80 })
//
// The functions that a program gives are called from Node's event loop, like any other callback.
// README.md has the rest.
'use strict'

const { EventEmitter } = require('events')
const native = require('./btshare.node')

// A UUID as the library takes it: 2 or 16 bytes, as it is written. From a number or hex digits.
function uuid (value) {
  if (typeof value === 'number') return Buffer.from([value >> 8, value & 0xff])
  const b = Buffer.isBuffer(value) ? value : Buffer.from(String(value).replace(/-/g, ''), 'hex')
  if (b.length !== 2 && b.length !== 16) throw new TypeError("a UUID is 0x180f, 'ff10', or 32 hex digits")
  return b
}

function nameOf (data) {
  for (let i = 0; i + 1 < data.length && data[i]; i += data[i] + 1) {
    if ((data[i + 1] === 0x08 || data[i + 1] === 0x09) && i + 1 + data[i] <= data.length) return data.toString('utf8', i + 2, i + 1 + data[i])
  }
  return null
}

// A channel to a device: 'data' with each Buffer that comes, 'close' when the other side has closed.
class Channel extends EventEmitter {
  constructor (fd, peer) {
    super()
    this.peer = peer
    this._c = native.channelOpen(fd, data => {
      if (data) this.emit('data', data)
      else { this.close(); this.emit('close') }
    })
  }

  // Send. A channel that has just opened can refuse for a moment: what did not go is sent a little later.
  write (data) {
    if (!this._c) throw new Error('the channel is closed')
    const b = Buffer.isBuffer(data) ? data : Buffer.from(data)
    const sent = native.channelWrite(this._c, b)
    if (sent < b.length) setTimeout(() => { if (this._c) this.write(sent ? b.subarray(sent) : b) }, 50)
  }

  close () {
    if (this._c) { native.channelClose(this._c); this._c = null }
  }
}

class Item {
  constructor (adapter, handle) {
    this._a = adapter
    this._h = handle
    adapter._hold(1)
  }

  get state () { return this._h ? native.state(this._h) : 'removed' }
  get number () { return this._h ? native.number(this._h) : 0 }

  // A new value of a GATT service's characteristic (its index), to the devices that subscribed.
  notify (characteristic, data) {
    if (!this._h) throw new Error('the item was removed')
    native.notify(this._h, characteristic, Buffer.isBuffer(data) ? data : Buffer.from(data))
  }

  remove () {
    if (!this._h) return
    native.remove(this._h)
    this._h = null
    this._a._items.delete(this)
    this._a._hold(-1)
  }
}

class Adapter {
  constructor (options) {
    this._b = native.join(options)
    this._items = new Set()
    this._waiting = 0
  }

  // While there are items or connections under way, the program does not end.
  _hold (n) {
    this._waiting += n
    if (this._b) native.hold(this._b, this._waiting > 0)
  }

  _add (kind, options) {
    const item = new Item(this, native.add(this._b, kind, options))
    this._items.add(item)
    return item
  }

  get address () { return native.info(this._b).address }
  get index () { return native.info(this._b).index }
  get keys () { return native.info(this._b).keys }

  advertise (o = {}) {
    let data = o.data
    if (!data) {
      const n = Buffer.from(o.name || '').subarray(0, 26)
      data = Buffer.concat([Buffer.from([n.length + 1, 0x09]), n])
    }
    return this._add('advert', { ...o, data: Buffer.from(data), scanResponse: o.scanResponse && Buffer.from(o.scanResponse) })
  }

  // found(device): address, random, rssi, connectable, data, name. uuid filters on a service; or adType and value.
  scan (o) {
    const s = { ...o, found: d => { d.name = nameOf(d.data); o.found(d) } }
    if (o.uuid !== undefined) {
      const u = uuid(o.uuid)
      s.value = Buffer.from(u).reverse() // on air the UUID's last byte comes first
      s.adType = u.length === 16 ? 0x07 : 0x03
    } else if (o.value) s.value = Buffer.from(o.value)
    return this._add('scan', s)
  }

  // accepted(channel, peer) for each connection. With serviceUuid, an RFCOMM service that devices can find.
  listen (o) {
    return this._add('listen', {
      ...o,
      serviceUuid: o.serviceUuid !== undefined ? uuid(o.serviceUuid) : undefined,
      accepted: (fd, peer) => { o.accepted(new Channel(fd, peer), peer); return true }
    })
  }

  // allow(peer) -> boolean; paired(peer, ok).
  pairingWindow (o = {}) {
    return this._add('pairing', o)
  }

  // characteristics: [{ uuid, read(peer), write(peer, data), notify, subscribed(peer, on), encrypted }].
  // A read or write that throws refuses the request.
  gattService (o) {
    return this._add('gatt', {
      ...o,
      uuid: uuid(o.uuid),
      characteristics: o.characteristics.map(c => ({
        ...c,
        uuid: uuid(c.uuid),
        read: c.read && (peer => { try { const v = c.read(peer); return Buffer.isBuffer(v) ? v : Buffer.from(v) } catch (e) { return null } }),
        write: c.write && ((peer, data) => { try { c.write(peer, data); return true } catch (e) { return false } })
      }))
    })
  }

  // Open a channel: a promise of the Channel. { address, transport, number, encrypted, pair, random }
  connect (o) {
    return new Promise((resolve, reject) => {
      this._hold(1)
      try {
        native.connect(this._b, o, (err, fd) => {
          this._hold(-1)
          if (err) reject(err)
          else resolve(new Channel(fd, o.address))
          return true
        })
      } catch (e) {
        this._hold(-1)
        reject(e)
      }
    })
  }

  forget (address) { native.forget(this._b, address) }

  leave () {
    if (!this._b) return
    for (const item of this._items) item._h = null // the library removes them with the adapter
    this._items.clear()
    native.leave(this._b)
    this._b = null
  }
}

// Join an adapter ('hci0', its address, or none for the first) under a name that is unique on the
// machine. onAdapter(state) hears 'gone', 'back', 'off' and 'on'. Throws with .errno; 98
// (EADDRINUSE) when bluetoothd or another program that does not share has the adapter.
function join (options) { return new Adapter(options) }

module.exports = { join, Adapter, Item, Channel, abi: native.abi }
