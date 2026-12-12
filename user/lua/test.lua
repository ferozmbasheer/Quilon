-- Lua-on-Quilon self test (ROADMAP3 17.1).  Run: exec lua.elf, then dofile("test.lua")
local fails = 0
local function check(name, ok)
  if not ok then fails = fails + 1; print("lua test FAIL: " .. name) end
end

-- arithmetic: 64-bit integers + doubles
check("int64", 2^53 // 1 == 9007199254740992 and math.maxinteger == 9223372036854775807)
check("int overflow wraps", math.maxinteger + 1 == math.mininteger)
check("float math", math.abs(math.sin(math.pi / 6) - 0.5) < 1e-12 and math.sqrt(2) * math.sqrt(2) > 1.9999999)
check("integer division", 7 // 2 == 3 and -7 // 2 == -4 and 7 % -3 == -2)
check("tostring float", tostring(0.1) == "0.1" and tostring(1e100) == "1e+100" and tostring(3.0) == "3.0")
check("tonumber", tonumber("0x10") == 16 and tonumber("  12  ") == 12 and tonumber("1e2") == 100.0 and tonumber("abc") == nil)
check("string.format", string.format("%5.1f|%-4d|%x|%q", 3.14159, 7, 255, "a\nb") == "  3.1|7   |ff|\"a\\\nb\"")

-- strings and patterns
check("string ops", ("hello"):upper() == "HELLO" and #("abc"):rep(3, ",") == 11 and ("abc"):sub(-2) == "bc")
check("find/match", ("key=value"):match("(%w+)=(%w+)") == "key" and select(2, ("key=value"):match("(%w+)=(%w+)")) == "value")
check("gsub", ("hello world"):gsub("o", "0") == "hell0 w0rld")
check("gmatch", (function() local n = 0 for _ in ("a,b,c"):gmatch("[^,]+") do n = n + 1 end return n end)() == 3)

-- tables, sort, closures, varargs
local t = {}
for i = 1, 200 do t[i] = (i * 7919) % 211 end
table.sort(t)
local sorted = true
for i = 2, #t do if t[i-1] > t[i] then sorted = false end end
check("table.sort", sorted)
check("table.concat", table.concat({1, 2, 3}, "-") == "1-2-3")
local function counter() local c = 0 return function() c = c + 1 return c end end
local c1, c2 = counter(), counter()
c1(); c1()
check("closures", c1() == 3 and c2() == 1)
check("varargs", select("#", table.unpack({1, 2, 3, nil, 5}, 1, 5)) == 5)

-- error handling (setjmp/longjmp)
local ok, err = pcall(function() error("boom") end)
check("pcall error", not ok and err:find("boom"))
local ok2, err2 = pcall(function() local x = nil; return x.y end)
check("runtime error caught", not ok2 and err2:find("index"))
check("error objects", select(2, pcall(error, {code = 42})).code == 42)

-- coroutines
local co = coroutine.wrap(function(a) local b = coroutine.yield(a + 1) return b * 2 end)
check("coroutines", co(1) == 2 and co(10) == 20)

-- metatables
local V = setmetatable({}, {__add = function(a, b) return "added" end, __index = function(_, k) return k .. "!" end})
check("metatables", V + 1 == "added" and V.foo == "foo!")

-- garbage collector under pressure (malloc/realloc/free)
local before = collectgarbage("count")
for i = 1, 20 do
  local big = {}
  for j = 1, 500 do big[j] = ("x"):rep(j % 50 + 1) .. j end
end
collectgarbage()
check("gc reclaims memory", collectgarbage("count") < before + 200)

-- io: write, read back, append, seek
local f = assert(io.open("lua_t.tmp", "w"))
f:write("line1\n", 42, " ", 3.5, "\nlast")
f:close()
local lines = {}
for l in io.lines("lua_t.tmp") do lines[#lines + 1] = l end
check("io.lines", #lines == 3 and lines[1] == "line1" and lines[2] == "42 3.5" and lines[3] == "last")
f = assert(io.open("lua_t.tmp", "r"))
check("io read n", f:read("l") == "line1" and f:read("n") == 42 and f:read("n") == 3.5)
f:seek("set", 0)
check("io seek/read all", #f:read("a") == 17)
f:close()
check("io.open missing", io.open("no_such_file.xyz", "r") == nil)
check("os.remove", os.remove("lua_t.tmp") and io.open("lua_t.tmp") == nil)

-- os
check("os.time", os.time() > 1600000000)
check("os.date", os.date("!%Y-%m-%d", 86400) == "1970-01-02")
check("os.clock", type(os.clock()) == "number")

if fails == 0 then print("LUA TEST: ALL PASS") else print("LUA TEST: " .. fails .. " FAILED") end
