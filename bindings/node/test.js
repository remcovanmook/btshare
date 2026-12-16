// SPDX-License-Identifier: BSD-2-Clause
// Tests that need no Bluetooth: the addon loads, and calls that cannot work say why.
'use strict'
const assert = require('assert')
const btshare = require('./index.js')

assert.strictEqual(btshare.abi, 0)
console.log('ok: the addon loads, with interface', btshare.abi)

assert.throws(() => btshare.join({ name: 'not a name' }), e => e.errno === 22 && e.message.length > 0)
console.log('ok: a bad name is refused, with words and a number')

assert.throws(() => btshare.join({ name: 'test', adapter: 'hci250' }), e => typeof e.errno === 'number' && e.message.length > 0)
console.log('ok: an adapter that is not there is refused')

// The GATT client: with no adapter there is no connection, and every call has to say so.
const native = require('./btshare.node')
const notThere = e => e.errno === require('os').constants.errno.ENOTCONN && e.message.length > 0

assert.strictEqual(typeof btshare.GattClient, 'function')
assert.strictEqual(typeof btshare.Adapter.prototype.gattConnect, 'function')
assert.strictEqual(btshare.properties.notify, 0x10)
console.log('ok: the GATT client is there')

assert.throws(() => native.gattConnect(undefined, { address: 'AA:BB:CC:DD:EE:FF' }), /adapter/)
assert.throws(() => native.gattConnect({}, { address: 'AA:BB:CC:DD:EE:FF' }), /adapter/)
console.log('ok: a GATT connection without an adapter is refused')

for (const g of [undefined, null, {}, 7]) {
  assert.throws(() => native.gattcTable(g), notThere)
  assert.throws(() => native.gattcRead(g, 3, () => {}), notThere)
  assert.throws(() => native.gattcWrite(g, 3, Buffer.from('x'), true, () => {}), notThere)
  assert.throws(() => native.gattcSubscribe(g, 3, true, () => {}), notThere)
  native.gattcClose(g)
}
assert.throws(() => native.gattcRead(), TypeError)
native.gattcClose()
console.log('ok: a call on a GATT client that is not one is refused')

const client = new btshare.GattClient(null, 'AA:BB:CC:DD:EE:FF') // as one that has closed, or whose connection has gone
assert.strictEqual(client.connected, false)
assert.strictEqual(client.mtu, 23)
assert.deepStrictEqual(client.characteristics, [])
assert.deepStrictEqual(client.descriptors, [])
client.close()
client.close()
Promise.all([
  assert.rejects(client.read(3), notThere),
  assert.rejects(client.write(3, 'x'), notThere),
  assert.rejects(client.write(3, Buffer.from('x'), false), notThere),
  assert.rejects(client.subscribe(3), notThere),
  assert.rejects(client.subscribe(3, false), notThere)
]).then(() => console.log('ok: a GATT client that is not connected rejects what is asked of it'), e => { console.error(e); process.exit(1) })
