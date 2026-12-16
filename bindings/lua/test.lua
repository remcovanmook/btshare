-- SPDX-License-Identifier: BSD-2-Clause
-- Tests that need no Bluetooth: the module loads, and calls that cannot work say why.
local btshare = require "btshare"
local failed = false
local function check(what, ok)
  print((ok and "ok: " or "FAIL: ") .. what)
  failed = failed or not ok
end

check("the module loads, with interface " .. tostring(btshare.abi), btshare.abi == 0)
local bt, why, code = btshare.join { name = "not a name" }
check("a bad name is refused, with words and a number", bt == nil and type(why) == "string" and #why > 0 and type(code) == "number")
bt, why = btshare.join { name = "test", adapter = "hci250" }
check("an adapter that is not there: " .. tostring(why), bt == nil and type(why) == "string")
check("a join without a table is an error", not pcall(btshare.join, "test"))
check("a join without a name is an error", not pcall(btshare.join, {}))
check("reading a descriptor that is not open gives nil", btshare.read(987, 0) == nil)
-- The GATT client. A client comes from a connection, so what can be seen here is that it is all there,
-- and that its calls take nothing but a client.
local registry = debug.getregistry()
local adapter, client = registry["btshare.adapter"], registry["btshare.gattc"]
check("an adapter can make a GATT connection", type(adapter) == "table" and type(adapter.gatt_connect) == "function")
check("a GATT connection needs an adapter", not pcall(adapter.gatt_connect, {}, { address = "00:11:22:33:44:55", done = function() end }))
local all = type(client) == "table"
for _, name in ipairs { "characteristics", "descriptors", "mtu", "connected", "read", "write", "subscribe", "close" } do
  all = all and type(client[name]) == "function" and not pcall(client[name], {}, 1, function() end)
    and not pcall(client[name], io.stdout, 1, function() end)
end
check("a GATT client has its calls, and they refuse what is no client", all)
check("a GATT client is not collected by a function of its own", type(client) == "table" and client.__gc == nil)
os.exit(failed and 1 or 0)
