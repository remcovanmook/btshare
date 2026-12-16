-- SPDX-License-Identifier: BSD-2-Clause
-- A program that uses every part of the module: it scans, advertises, listens and sends back what
-- it gets, offers a GATT service, and with an address pairs with that device and connects to it.
-- As a GATT client it connects to a device, shows what it has, reads what can be read, and prints
-- what the device notifies. Needs root, or btshare's helper.
--
--   lua demo.lua ADAPTER [DEVICE PSM]
--   lua demo.lua gattc ADAPTER ADDRESS
local btshare = require "btshare"
io.stdout:setvbuf("line")

local function hex(data)
  return (data:gsub(".", function(c) return ("%02x"):format(c:byte()) end))
end

local function names(set)
  local list = {}
  for name in pairs(set) do list[#list + 1] = name end
  table.sort(list)
  return table.concat(list, ",")
end

-- The GATT client: the services of another device.
local function gattc(adapter, address)
  local bt = assert(btshare.join { name = "luademo", adapter = adapter })
  local client, why
  local over, gone = false, false
  assert(bt:gatt_connect { address = address, done = function(c, w)
    client, why, over = c, w, true
  end, notified = function(handle, data)
    print(("notification from %#06x: %s"):format(handle, hex(data)))
  end, disconnected = function()
    print("the device has disconnected")
    gone = true
  end })
  bt:run(60, function() return over end)
  if not client then
    print("gatt_connect: " .. tostring(why))
    bt:leave()
    return
  end
  print(("connected to %s, with packets of %d bytes"):format(address, client:mtu()))
  for _, c in ipairs(client:characteristics()) do
    print(("characteristic %#06x %s (%s) in service %s at %#06x"):format(c.handle, c.uuid, names(c.properties), c.service_uuid, c.service_handle))
  end
  for _, d in ipairs(client:descriptors()) do
    print(("descriptor %#06x %s of characteristic %#06x"):format(d.handle, d.uuid, d.characteristic_handle))
  end
  local waiting = 0
  local function asked(ok, err)
    if ok then waiting = waiting + 1 else print("  not asked: " .. tostring(err)) end
  end
  for _, c in ipairs(client:characteristics()) do
    if c.properties.read then
      asked(client:read(c.handle, function(data, status)
        waiting = waiting - 1
        print(("read %#06x: %s"):format(c.handle, data and hex(data) or ("status %d"):format(status)))
      end))
    end
    if c.properties.notify or c.properties.indicate then
      asked(client:subscribe(c.handle, true, function(status)
        waiting = waiting - 1
        print(("subscribe %#06x: status %d"):format(c.handle, status))
      end))
    end
  end
  bt:run(6, function() return gone end)
  if waiting > 0 and not gone then print(waiting .. " answers have not come") end
  client:close()
  bt:run(0.2) -- the library ends the connection from its dispatch
  bt:leave()
end

if arg[1] == "gattc" then
  if not (arg[2] and arg[3]) then
    io.stderr:write("usage: lua demo.lua gattc ADAPTER ADDRESS\n")
    os.exit(2)
  end
  gattc(arg[2], arg[3])
  return
end

local adapter, device, psm = arg[1], arg[2], arg[3]
if not adapter then
  io.stderr:write("usage: lua demo.lua ADAPTER [DEVICE PSM]\n       lua demo.lua gattc ADAPTER ADDRESS\n")
  os.exit(2)
end

local bt = assert(btshare.join { name = "luademo", adapter = adapter, on_adapter = function(s) print("adapter " .. s) end })
local info = bt:info()
print(("joined %s hci%d, keys for %d devices"):format(info.address, info.index, info.keys))
print("a second join under the same name: " .. tostring(select(2, btshare.join { name = "luademo", adapter = adapter })))

local names = {}
local scan = assert(bt:scan { active = true, uuid = "6e400001-b5a3-f393-e0a9-e50e24dcca9e", found = function(d)
  if d.name or not names[d.address] then names[d.address] = d.name or "" end
end })
bt:run(6)
scan:remove()
local list = {}
for address, name in pairs(names) do list[#list + 1] = address .. " " .. name end
table.sort(list)
print("scan found: " .. table.concat(list, ", "))

if device then -- pair, connect, read what the device says
  local fd, why
  local over = false
  assert(bt:connect { address = device, number = tonumber(psm), encrypted = true, pair = true, done = function(f, w)
    fd, why, over = f, w, true
  end })
  bt:run(60, function() return over end)
  if not fd then
    print("connect: " .. tostring(why))
  else
    btshare.write(fd, "\r")
    print(("the device says: %q"):format(btshare.read(fd, 4) or ""))
    bt:disconnect(fd)
    print("forget: " .. tostring(bt:forget(device)))
  end
  bt:leave()
  return
end

assert(bt:advertise { name = "share-lua", connectable = true, min_ms = 100, max_ms = 150, state = function(s) print("advertisement: " .. s) end })
local channels = {}
local listener = assert(bt:listen { accepted = function(fd, peer)
  print("connection from " .. peer)
  channels[#channels + 1] = fd
end })
print(("listening on PSM %#x"):format(listener:number()))

local value, subscribed, n = "hello from lua", false, 0
local service = assert(bt:gatt_service { uuid = 0xff40, characteristics = {
  { uuid = 0xff41, read = function() return value end, write = function(_, data) value = data end },
  { uuid = 0xff42, notify = true, subscribed = function(_, on) subscribed = on end },
} })
local finish = os.time() + 25
while os.time() < finish do
  bt:run(0.5)
  if subscribed then
    n = n + 1
    service:notify(2, "lua " .. n)
  end
  for i = #channels, 1, -1 do -- what a connection sent goes back to it
    local data = btshare.read(channels[i], 0)
    if data == "" then
      bt:disconnect(table.remove(channels, i))
    elseif data then
      btshare.write(channels[i], "lua says: " .. data)
    end
  end
end
print(("the value here is now %q"):format(value))
bt:leave()
