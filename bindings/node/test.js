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
