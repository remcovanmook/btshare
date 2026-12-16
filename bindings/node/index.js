// SPDX-License-Identifier: BSD-2-Clause
// btshare for Node.js: several programs on one Bluetooth adapter on Linux, with no daemon in charge.
//
//   const btshare = require('btshare')
//   const bt = btshare.join({ name: 'myprogram', adapter: 'hci0' })
//   bt.advertise({ name: 'my-name', connectable: true })
//   bt.scan({ active: true, found: d => console.log(d.address, d.name) })
//   const channel = await bt.connect({ address: 'AA:BB:CC:DD:EE:FF', number: 0x80 })
//   const client = await bt.gattConnect({ address: 'AA:BB:CC:DD:EE:FF' })
//
// The functions that a program gives are called from Node's event loop, like any other callback.
// README.md has the rest.
'use strict'

const { EventEmitter } = require('events')
const { EIO, ENOTCONN } = require('os').constants.errno // not the same number on every kind of machine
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
  constructor (fd, peer, adapter) {
    super()
    this.peer = peer
    const onData = data => {
      if (data) this.emit('data', data)
      else { this.close(); this.emit('close') }
    }
    // with the adapter that handed the channel out, closing it also ends the library's record of it
    this._c = adapter && adapter._b ? native.channelOpen(fd, onData, adapter._b) : native.channelOpen(fd, onData)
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

// A UUID as people write it: all 128 bits, in lower case.
function uuidString (b) {
  if (!b) return null
  if (b.length === 2) return `0000${b.toString('hex')}-0000-1000-8000-00805f9b34fb`
  const h = b.toString('hex')
  return `${h.slice(0, 8)}-${h.slice(8, 12)}-${h.slice(12, 16)}-${h.slice(16, 20)}-${h.slice(20)}`
}

// What a device's answer to a read, write or subscribe means: nothing when it went, else the Error.
function refusal (status) {
  if (status === 0) return null
  const e = new Error(status > 0 ? `the device refused (ATT error 0x${status.toString(16).padStart(2, '0')})` : 'the connection has gone')
  e.errno = status > 0 ? EIO : ENOTCONN
  e.status = status
  return e
}

function notThere () {
  const e = new Error('the GATT connection is not there')
  e.errno = ENOTCONN
  return e
}

// A connection to another device's GATT server; Adapter.gattConnect() makes one.
//
// characteristics is what the device has: [{ handle, properties, uuid, serviceUuid, serviceHandle }],
// and descriptors what says more about them: [{ handle, characteristic, uuid }]. read, write and
// subscribe take a handle and give a promise, which is rejected with .status when the device
// refuses (its ATT error code) or the connection has gone (-1). It emits 'notify' (handle, data)
// and 'disconnect', when the connection has gone from the other side.
class GattClient extends EventEmitter {
  constructor (adapter, address) {
    super()
    this.address = address
    this.characteristics = []
    this.descriptors = []
    this.mtu = 23
    this._a = adapter
    this._g = null
    this._reject = null
  }

  get connected () { return this._g !== null }

  // The connection is there: what the device has is read once, it does not change.
  _ready (g) {
    const table = native.gattcTable(g)
    this._g = g
    this.mtu = table.mtu
    this.characteristics = table.characteristics.map(c => ({ ...c, uuid: uuidString(c.uuid), serviceUuid: uuidString(c.serviceUuid) }))
    this.descriptors = table.descriptors.map(d => ({ ...d, uuid: uuidString(d.uuid) }))
  }

  // It is over, from whichever side: true the first time.
  _ended () {
    if (!this._a) return false
    this._g = null
    this._a._clients.delete(this)
    this._a._hold(-1)
    this._a = null
    return true
  }

  _ask (ask) {
    return new Promise((resolve, reject) => {
      if (!this._g) throw notThere()
      ask(this._g, (status, value) => {
        const e = refusal(status)
        if (e) reject(e)
        else resolve(value)
      })
    })
  }

  // The value of a characteristic or a descriptor: a promise of the Buffer.
  read (handle) {
    return this._ask((g, done) => native.gattcRead(g, handle, done))
  }

  // Without an answer the data is sent and not confirmed, and has to fit in a packet: mtu - 3 bytes.
  write (handle, data, withAnswer = true) {
    return this._ask((g, done) => native.gattcWrite(g, handle, Buffer.isBuffer(data) ? data : Buffer.from(data), !!withAnswer, done))
  }

  // Ask for a characteristic's notifications, or with on false, stop them.
  subscribe (handle, on = true) {
    return this._ask((g, done) => native.gattcSubscribe(g, handle, !!on, done))
  }

  // End it from this side. What still waits for an answer is rejected; 'disconnect' is not emitted.
  close () {
    if (this._g) native.gattcClose(this._g)
    this._ended()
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
    this._clients = new Set() // GATT clients, alive until they have ended, whatever the program keeps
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
      accepted: (fd, peer) => { o.accepted(new Channel(fd, peer, this), peer); return true }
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
          else resolve(new Channel(fd, o.address, this))
          return true
        })
      } catch (e) {
        this._hold(-1)
        reject(e)
      }
    })
  }

  // Connect to a device's GATT server and read what it has: a promise of the GattClient.
  // { address, random, encrypted, pair }, or the address alone.
  gattConnect (o) {
    if (typeof o === 'string') o = { address: o }
    return new Promise((resolve, reject) => {
      const client = new GattClient(this, o.address)
      const g = native.gattConnect(this._b, {
        address: o.address,
        random: o.random,
        encrypted: o.encrypted,
        pair: o.pair,
        connected: err => {
          client._reject = null
          if (err) { client._ended(); reject(err); return }
          try { client._ready(g) } catch (e) { client.close(); reject(e); return }
          resolve(client)
        },
        disconnected: () => { if (client._ended()) client.emit('disconnect') },
        notified: (handle, data) => client.emit('notify', handle, data)
      })
      client._reject = reject // for a leave while it connects: the library says nothing then
      this._clients.add(client)
      this._hold(1)
    })
  }

  forget (address) { native.forget(this._b, address) }

  leave () {
    if (!this._b) return
    for (const item of this._items) item._h = null // the library removes them with the adapter
    this._items.clear()
    const clients = [...this._clients]
    native.leave(this._b) // the library ends its GATT clients without a word; their requests that wait are rejected
    this._b = null
    for (const client of clients) {
      const reject = client._reject
      client._ended()
      if (reject) reject(notThere())
    }
  }
}

// Join an adapter ('hci0', its address, or none for the first) under a name that is unique on the
// machine. onAdapter(state) hears 'gone', 'back', 'off' and 'on'. Throws with .errno; 98
// (EADDRINUSE) when bluetoothd or another program that does not share has the adapter.
function join (options) { return new Adapter(options) }

// What a characteristic's properties, a number, are made of.
const properties = { read: 0x02, writeNoAnswer: 0x04, write: 0x08, notify: 0x10, indicate: 0x20 }

module.exports = { join, Adapter, Item, Channel, GattClient, properties, abi: native.abi }
