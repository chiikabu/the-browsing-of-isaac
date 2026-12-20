-- Lua 5.3.3. The VM checks also run in a standalone interpreter. The host
-- fixture supplies the real native bindings and synthetic guest inputs.
local host = ...
local min, max = math.mininteger, math.maxinteger
local function arithmetic(x, y)
    return x + y, x - y, x * y, x // y, x % y
end
local a, b, c, d, e = arithmetic(min, -1)
assert(a == max and b == min + 1 and c == min and d == min and e == 0)
local nan = 0 / 0
assert(nan ~= nan and not (nan < 1) and not (nan <= 1) and not (1 <= nan))
assert(not pcall(function() local t = {} t[nan] = true end))

local function pair(x) return x, x + 1 end
local function one(x) return x end
local function none() end
local function many(x) return x, x + 1, x + 2 end
local function pass(...) return ... end
local function tail(x) return pair(x) end
local function consume(f, x) local l, h = f(x) return l, h end
local function calls(n)
    for i = 1, n do
        local x, y = pair(i)
        assert(x == i and y == i + 1)
        x, y = none()
        assert(x == nil and y == nil)
        x, y = one(i)
        assert(x == i and y == nil)
        x, y = many(i)
        assert(x == i and y == i + 1)
        x, y = math.modf(i + .25)
        assert(x == i and y == .25)
        x, y = math.abs(-i)
        assert(x == i and y == nil)
        x, y = table.unpack({})
        assert(x == nil and y == nil)
        x, y = table.unpack({i, i + 1, i + 2})
        assert(x == i and y == i + 1)
        x, y = consume(tail, i)
        assert(x == i and y == i + 1)
        x, y = pass(i, i + 1, nil)
        assert(x == i and y == i + 1)
        assert(select('#', pass(many(i))) == 3)
    end
end
calls(500)
local hooks = 0
debug.sethook(function() hooks = hooks + 1 end, 'cr')
calls(5)
debug.sethook()
assert(hooks > 20)
local co = coroutine.create(function()
    local x, y = coroutine.yield('pause', 9)
    return x, y
end)
local ok, x, y = coroutine.resume(co)
assert(ok and x == 'pause' and y == 9)
ok, x, y = coroutine.resume(co, 11, 12)
assert(ok and x == 11 and y == 12)

local backing, writes = {}, 0
local proxy = setmetatable({}, {
    __index = backing,
    __newindex = function(_, k, v) writes = writes + 1 backing[k] = v end
})
local long = string.rep('k', 75)
local function fields()
    proxy.value = 3
    proxy[long] = 9
    proxy[5] = 6
    function proxy:read() return self.value end
    assert(proxy:read() == 3 and proxy[long] == 9 and proxy[5] == 6)
    assert(proxy.missing == nil)
end
fields()
assert(writes == 4)
local t = {read = function(self) return self.x end}
local function keys(tab, i)
    tab.x = i
    assert(tab:read() == i)
    tab[long] = i
    assert(tab[long] == i)
    tab[i] = i + 1
    assert(tab[i] == i + 1)
end
for i = 1, 600 do keys(t, i) end
-- Exercise compiled RK literals and register keys in crowded hash chains.
local src, map = {}, {}
for i = 1, 450 do
    local key = 'field' .. i
    src[i] = ('m.%s = %d assert(m.%s == %d)'):format(key, i, key, i)
end
local chunk = assert(load('local m = ... ' .. table.concat(src, '\n')))
for round = 1, 8 do
    chunk(map)
    for i = 1, 450 do assert(map['field' .. i] == i) end
end
local err = setmetatable({}, {__index = function() error('get_error') end,
                              __newindex = function() error('set_error') end})
assert(not pcall(function() return err.x end))
assert(not pcall(function() err.x = 3 end))
local yielding = setmetatable({}, {__index = function() return coroutine.yield('get') end})
co = coroutine.create(function() return yielding.value end)
ok, x = coroutine.resume(co)
assert(ok and x == 'get')
ok, x = coroutine.resume(co, 99)
assert(ok and x == 99)

-- Keep objects reachable only via old tables, open and closed upvalues,
-- suspended threads and ephemerons while alternating incremental and full GC.
local roots, live = {}, {}
local weak = setmetatable({}, {__mode = 'k'})
local finalized = 0
local fin = {__gc = function() finalized = finalized + 1 end}
local function capture(v) return function() return v end end
local function park(v)
    local thread = coroutine.create(function()
        local function read() return v end
        coroutine.yield(read)
        return v
    end)
    local status, read = coroutine.resume(thread)
    assert(status)
    return {thread, read}
end
collectgarbage()
for i = 1, 500 do
    local k = {}
    weak[k] = {k, i}
    live[i] = k
    roots[i] = capture({i})
    roots.current = {i}
    if i % 10 == 0 then roots['co' .. i] = park({i}) end
    setmetatable({}, fin)
    collectgarbage('step', 1)
    assert(roots.current[1] == i)
end
collectgarbage()
for i = 1, 500 do
    assert(weak[live[i]][2] == i and roots[i]()[1] == i)
    if i % 10 == 0 then
        local entry = roots['co' .. i]
        assert(entry[2]()[1] == i)
        ok, x = coroutine.resume(entry[1])
        assert(ok and x[1] == i)
    end
end
live, roots = nil, nil
collectgarbage()
collectgarbage()
assert(next(weak) == nil and finalized == 500)

-- Repeated transient objects, closures and array/hash resizing for the
-- allocator histogram. Keep the same workload across both SJLJ builds.
for round = 1, 8 do
    local batch = {}
    for i = 1, 850 do
        batch[i] = {i, i+1, i+2, i+3, i+4, i+5, i+6, i+7, i+8, i+9,
                    id = i, label = 'item' .. i, fn = capture(i)}
    end
    assert(batch[333].fn() == 333)
    batch = nil
    collectgarbage()
end

if type(host) == 'table' then
    local function shl(value, b)
        local lo, hi = host.words(value)
        return host.bits(lo << b, (hi << b) | (lo >> (64 - b)))
    end
    local function shr(value, b)
        local lo, hi = host.words(value)
        return host.bits((lo >> b) | (hi << (64 - b)), hi >> b)
    end
    local value = host.bits(0xfedcba9876543210, 0x123456789abcdef1)
    for _, amount in ipairs({min, -129, -128, -96, -65, -64, -63, -1, 0, 1, 31, 63, 64, 65, 127, 128, 129, max}) do
        for _, formula in ipairs({shl, shr}) do
            local lo, hi = host.words(formula(value, amount))
            for mode = 0, 2 do
                local l, h = host.words(host.shift(mode, value, formula == shl, formula, amount))
                assert(l == lo and h == hi)
            end
        end
    end
    local B = host.bridge
    local seen = 0
    B.hook(191, function() return 'kept' end, function(_, _, eax, kept)
        assert(kept == 'kept' and eax == 17)
        assert(not pcall(B.reg, 'eax', 77) and not pcall(B.xmm, 0, 77))
        seen = seen + 1
        if seen % 2 == 0 then error('nested post error') end
        return 19
    end)
    B.hook(190, function()
        B.reg('eax', 123)
        B.xmm(0, 1.25)
        assert(host.nested() == 19 and host.nested() == 17)
        assert(B.reg('eax') == 123 and B.xmm(0) == 1.25)
        B.reg('eax', 124)
    end)
    assert(host.outer(false) == 124 and host.outer(true) == 124 and seen == 4)
    assert(not pcall(B.reg, 'eax'))
    local a1, a2 = host.grow()
    assert(a1 == 31 and a2 == 32)
end
return true
