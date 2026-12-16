// SPDX-License-Identifier: BSD-2-Clause
// A program that uses every part of the module: it scans, advertises, listens and sends back what
// it gets, offers a GATT service, and with an address pairs with that device and connects to it.
// Needs root, or btshare's helper.
//
//   node demo.js ADAPTER [DEVICE PSM]
//
// As a GATT client instead: it connects to a device, prints what the device has, reads what can be
// read, and prints the notifications of some seconds.
//
//   node demo.js gattc ADAPTER ADDRESS
'use strict'
const btshare = require('../index.js')
const gattc = process.argv[2] === 'gattc'
const [adapter, device, psm] = process.argv.slice(gattc ? 3 : 2)
if (!adapter || (gattc && !device)) {
  console.error('usage: node demo.js ADAPTER [DEVICE PSM]\n       node demo.js gattc ADAPTER ADDRESS')
  process.exit(2)
}
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms))
const hex = n => '0x' + n.toString(16).padStart(4, '0')

async function client () {
  const bt = btshare.join({ name: 'nodegattc', adapter, onAdapter: s => console.log('adapter', s) })
  console.log(`joined ${bt.address} hci${bt.index}`)
  try {
    const c = await bt.gattConnect({ address: device })
    console.log(`connected to ${c.address}, packets of ${c.mtu} bytes`)
    c.on('notify', (handle, data) => console.log('notification', hex(handle), data.toString('hex')))
    c.on('disconnect', () => console.log('the device has disconnected'))
    const { read, writeNoAnswer, write, notify, indicate } = btshare.properties
    for (const ch of c.characteristics) {
      const can = [[read, 'read'], [writeNoAnswer, 'write-no-answer'], [write, 'write'], [notify, 'notify'], [indicate, 'indicate']]
        .filter(([bit]) => ch.properties & bit).map(([, name]) => name).join(' ')
      console.log(`characteristic ${hex(ch.handle)} ${ch.uuid} [${can}] in service ${hex(ch.serviceHandle)} ${ch.serviceUuid}`)
    }
    for (const d of c.descriptors) console.log(`descriptor ${hex(d.handle)} ${d.uuid} of ${hex(d.characteristic)}`)
    for (const ch of c.characteristics) {
      if (!(ch.properties & read)) continue
      try {
        const value = await c.read(ch.handle)
        console.log(`read ${hex(ch.handle)}: ${value.toString('hex')} ${JSON.stringify(value.toString())}`)
      } catch (e) { console.log(`read ${hex(ch.handle)}: ${e.message}`) }
    }
    for (const ch of c.characteristics) {
      if (!(ch.properties & (notify | indicate))) continue
      try {
        await c.subscribe(ch.handle)
        console.log(`subscribed to ${hex(ch.handle)}`)
      } catch (e) { console.log(`subscribe ${hex(ch.handle)}: ${e.message}`) }
    }
    await sleep(6000)
    c.close()
    console.log('closed')
  } catch (e) { console.log('gattc:', e.message) }
  bt.leave()
}

async function main () {
  const bt = btshare.join({ name: 'nodedemo', adapter, onAdapter: s => console.log('adapter', s) })
  console.log(`joined ${bt.address} hci${bt.index}, keys for ${bt.keys} devices`)
  try { btshare.join({ name: 'nodedemo', adapter }) } catch (e) { console.log('a second join under the same name:', e.message) }

  const names = {}
  const scan = bt.scan({ active: true, uuid: '6e400001-b5a3-f393-e0a9-e50e24dcca9e', found: d => { if (d.name || !(d.address in names)) names[d.address] = d.name || '' } })
  await sleep(6000)
  scan.remove()
  console.log('scan found:', JSON.stringify(names))

  if (device) { // pair, connect, read what the device says
    try {
      const channel = await bt.connect({ address: device, number: Number(psm), encrypted: true, pair: true })
      const said = new Promise(resolve => { channel.once('data', resolve); setTimeout(() => resolve(Buffer.alloc(0)), 4000) })
      channel.write('\r')
      console.log('the device says:', JSON.stringify((await said).toString()))
      channel.close()
      bt.forget(device)
      console.log('forgotten')
    } catch (e) { console.log('connect:', e.message) }
    bt.leave()
    return
  }

  bt.advertise({ name: 'share-node', connectable: true, minMs: 100, maxMs: 150, onState: s => console.log('advertisement:', s) })
  const listener = bt.listen({ accepted: (channel, peer) => {
    console.log('connection from', peer)
    channel.on('data', data => channel.write(Buffer.concat([Buffer.from('node says: '), data])))
    channel.on('close', () => console.log('the connection has closed'))
  } })
  console.log('listening on PSM 0x' + listener.number.toString(16))

  let value = Buffer.from('hello from node'); let subscribed = false; let n = 0
  const service = bt.gattService({ uuid: 0xff40, characteristics: [
    { uuid: 0xff41, read: () => value, write: (peer, data) => { value = data } },
    { uuid: 0xff42, notify: true, subscribed: (peer, on) => { subscribed = on } }
  ] })
  const timer = setInterval(() => { if (subscribed) service.notify(1, `node ${++n}`) }, 500)
  await sleep(25000)
  clearInterval(timer)
  console.log('the value here is now', JSON.stringify(value.toString()))
  bt.leave()
}

(gattc ? client : main)().catch(e => { console.error('demo:', e.message); process.exit(1) })
