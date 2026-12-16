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
os.exit(failed and 1 or 0)
