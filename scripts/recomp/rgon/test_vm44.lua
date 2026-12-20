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

-- Compare line and instruction counts for adjacent table, comparison and
-- method operations with the trace from a pristine 5.3.3 interpreter.
do
    local inner = {flag = true, code = 34, name = 'ok'}
    local captured = {child = inner}
    function inner:read() return self.code end
    local function exercise(tab, code)
        local outer = captured
        local child = outer.child                 -- GETUPVAL, GETTABLE
        local n = captured.child.code             -- GETTABUP, GETTABLE
        if tab.flag then n = n + 1 end            -- GETTABLE, TEST
        if tab.code == code then n = n + 2 end    -- GETTABLE, EQ (register)
        if tab.name == 'ok' then n = n + 4 end    -- GETTABLE, EQ (constant)
        local result = child:read()               -- SELF, CALL
        return n + result
    end
    local dump = string.dump(exercise)
    for i = 1, 32 do
        assert(exercise(inner, 34) == 75)
        assert(exercise({flag = false}, 34) == 68)
        assert(exercise({flag = 0, code = 34.0}, 34) == 71)
    end
    local sethook = debug.sethook
    local function traced(mask, every)
        local lines, instructions = 0, 0
        local function record(ev)
            if ev == 'line' then lines = lines + 1 else instructions = instructions + 1 end
        end
        sethook(record, mask, every)
        local result = exercise(inner, 34)
        sethook()
        assert(result == 75)
        return lines, instructions
    end
    local l1, c1 = traced('l', 0)
    local l2, c2 = traced('', 1)
    local l3, c3 = traced('l', 1)
    assert(l1 >= 8 and c1 == 0 and l2 == 0 and c2 > l1 and l3 > 0 and c3 == c2)
    assert(string.dump(exercise) == dump)
    print('vm45 trace ' .. table.concat({l1, c1, l2, c2, l3, c3}, ','))

    local events = {}
    local function note(s) events[#events + 1] = s end
    local function grow()
        if type(host) == 'table' then assert(host.grow() == 31) end
        collectgarbage()
    end
    local leaf = setmetatable({}, {__index = function(self, key)
        note(key)
        grow()
        if key == 'fetch' then
            return function(receiver) assert(receiver == self) note('call') return 44 end
        end
        return 44
    end})
    local env = setmetatable({}, {__index = function(_, key)
        note(key)
        grow()
        return leaf
    end})
    local lookup = assert(load('return root.number', '@pair', 't', env))
    local dynamic = assert(load('local k=... return root[k]', '@miss', 't', env))
    local function method(receiver)
        local result = receiver:fetch()
        return result
    end
    assert(lookup() == 44 and dynamic('runtime') == 44 and method(leaf) == 44)
    assert(table.concat(events, ',') == 'root,number,root,runtime,fetch,call')
    local callable = setmetatable({}, {__call = function(_, self) note('fallback') return self end})
    local slow = setmetatable({}, {__index = function() note('resolve') return callable end})
    assert(method(slow) == slow and #events == 8 and events[7] == 'resolve' and events[8] == 'fallback')
    if type(host) == 'table' then assert(method({fetch = host.grow}) == 31) end
    -- __index can enable tracing between the two instructions. The line
    -- on the second access must still be seen exactly once.
    local seen = 0
    local function line_hook(_, line)
        local info = debug.getinfo(2, 'S')
        if info.source == '@arm' and line == 2 then seen = seen + 1 end
    end
    local arm = assert(load('return root\n.value', '@arm', 't', setmetatable({}, {
        __index = function()
            sethook(line_hook, 'l')
            return {value = 55}
        end
    })))
    local value = arm()
    sethook()
    assert(value == 55 and seen == 1)

    -- Errors raised by each lookup must name the actual instruction.
    local first = assert(load('return root\n.value', '@pair1', 't', 5))
    local second = assert(load('return root\n.value', '@pair2', 't', {root = 5}))
    local status, msg = pcall(first)
    assert(not status and msg:find('pair1:1:', 1, true), msg)
    status, msg = pcall(second)
    assert(not status and msg:find('pair2:2:', 1, true), msg)
    local function raises(where)
        return function() grow() error(where, 0) end
    end
    for _, where in ipairs{'self', 'call'} do
        local receiver = where == 'self' and setmetatable({}, {__index = raises(where)})
                                         or {fetch = raises(where)}
        status, msg = pcall(method, receiver)
        assert(not status and msg == where)
    end

    local function pause(_, key) return coroutine.yield(key) end
    local function missing() return setmetatable({}, {__index = pause}) end
    local chain = assert(load('return root.value', '@resume', 't', missing()))
    local function resume(thread, expected, ...)
        local success, value = coroutine.resume(thread, ...)
        assert(success and value == expected, tostring(value))
    end
    local thread = coroutine.create(chain)
    resume(thread, 'root')
    resume(thread, 'value', missing())
    resume(thread, 62, 62)
    thread = coroutine.create(function() return method(missing()) end)
    resume(thread, 'fetch')
    resume(thread, 'method', function() return coroutine.yield('method') end)
    resume(thread, 91, 91)
    local eq = {__eq = function() grow() return coroutine.yield('eq') end}
    local function compare(tab, other)
        if tab.value == other then return 'same' else return 'different' end
    end
    for _, same in ipairs{true, false} do
        thread = coroutine.create(compare)
        resume(thread, 'eq', {value = setmetatable({}, eq)}, setmetatable({}, eq))
        resume(thread, same and 'same' or 'different', same)
    end
    eq.__eq = raises('comparison')
    status, msg = pcall(compare, {value = setmetatable({}, eq)}, setmetatable({}, eq))
    assert(not status and msg == 'comparison')

    -- Arithmetic fallback shares call setup across opcodes. The right
    -- operand supplies the method, but arguments stay in source order.
    local ops = {}
    local rhs = setmetatable({}, ops)
    local function add(a, b) return (a + b) * 2 end
    function ops.__add(a, ...)
        assert(a == 17 and select('#', ...) == 1 and (...) == rhs)
        grow()
        return coroutine.yield('add')
    end
    thread = coroutine.create(add)
    resume(thread, 'add', 17, rhs)
    resume(thread, 42, 21)
    ops.__add = raises('arithmetic')
    status, msg = pcall(add, 17, rhs)
    assert(not status and msg == 'arithmetic')
    assert(add(17, 4) == 42)

    -- A protected coroutine continuation can also fail after resumption.
    thread = coroutine.create(function()
        local worked, message = xpcall(function()
            coroutine.yield('protected')
            error('after', 0)
        end, function(m) return 'handled-' .. m end)
        assert(not worked)
        return message
    end)
    resume(thread, 'protected')
    resume(thread, 'handled-after')
end

do
    local saved, tails = {}, 0
    local function recur(n, ...)
        local v = n
        saved[n] = function() return v end
        if n == 0 then return ... end
        return recur(n - 1, ...)
    end
    local function check(depth)
        local a, b, c = recur(depth, 31, nil, 33)
        assert(a == 31 and b == nil and c == 33)
        collectgarbage()
        for i = 0, depth do assert(saved[i]() == i) end
    end
    check(1000)
    debug.sethook(function(ev)
        if ev == 'tail call' then tails = tails + 1 end
    end, 'cr')
    check(13)
    debug.sethook()
    assert(tails == 13)
    local function fixed(a, b, ...) return table.pack(a, b, ...) end
    local function declared(a, b, ...) return a, b end
    local many = {}
    for i = 1, 384 do many[i] = {i} end
    for _, n in ipairs{0, 1, 2, 3, 9, 384} do
        local args = fixed(table.unpack(many, 1, n))
        assert(args.n == math.max(n, 2))
        for i = 1, args.n do assert(args[i] == (i <= n and many[i] or nil)) end
        local a, b = declared(table.unpack(many, 1, n))
        assert(a == args[1] and b == args[2])
    end
    local weak = setmetatable({}, {__mode = 'v'})
    local function drop(a, b, ...)
        weak[1], weak[2] = a, b
        a, b = nil, nil
        collectgarbage()
        assert(weak[1] == nil and weak[2] == nil)
        return ...
    end
    for i = 1, 12 do
        local a, b, c = drop({}, {}, 11, nil, {13})
        assert(a == 11 and b == nil and c[1] == 13)
    end
end

do
    local sparse = {1,2,3,4,5,6,7,8}
    local indices = {0, -1, min, max, 0xdeadbeef, 0x1deadbeef, -2147483648,
                     8, 9, 10, 17, 129, 2^40, 0x4000000000000001}
    for j = 1, 120 do indices[#indices + 1] = j << 32 end
    for round = 1, 3 do
        for i, key in ipairs(indices) do sparse[key] = round * 1000 + i end
        for i, key in ipairs(indices) do
            local expected = round * 1000 + i
            assert(sparse[key] == expected and rawget(sparse, key) == expected)
            if math.tointeger(key + 0.0) == key then
                sparse[key + 0.0] = -expected
                assert(sparse[key] == -expected)
            end
        end
    end
    assert(sparse[-0.0] == sparse[0] and sparse[2^63] == nil)
    assert(sparse[1.5] == nil and sparse[0/0] == nil)
    local misses = 0
    setmetatable(sparse, {__newindex = function(t, k, v)
        misses = misses + 1
        rawset(t, k, v)
    end})
    sparse[0], sparse[min] = nil, nil
    sparse[0], sparse[min] = 88, 99
    assert(misses == 2 and sparse[0] == 88 and sparse[min] == 99)

    local held
    local function field(t) return t.value end
    local function upfield() return held.value end
    local function read(t) local v = t:get() return v end
    for round = 1, 64 do
        held = {value = round, get = field}
        for i = 1, 128 do
            held['k' .. i] = i
            assert(field(held) == round and upfield() == round and read(held) == round)
        end
        held.value = nil
        local mt = {__index = {value = -round}}
        setmetatable(held, mt)
        assert(field(held) == -round and upfield() == -round)
        mt.__index = function() return 'changed' end
        assert(field(held) == 'changed' and read(held) == 'changed')
        held.value = false
        assert(field(held) == false and upfield() == false)
        held.get = function() return 'new' end
        assert(read(held) == 'new')
        local keep = {round}
        held = setmetatable({value = keep}, {__mode = 'v', __index = {value = 'gone'}})
        assert(field(held) == keep and upfield() == keep)
        keep = nil
        collectgarbage()
        assert(field(held) == 'gone' and upfield() == 'gone')
        held = {other = round}
        assert(field(held) == nil and upfield() == nil)
    end
end

do
    local function decimal(n, digits)
        assert(tostring(n) == digits and ('<' .. n .. '>') == '<' .. digits .. '>')
    end
    decimal(0, '0')
    decimal(min, '-9223372036854775808')
    decimal(max, '9223372036854775807')
    decimal(-1, '-1')
    decimal(9007199254740993, '9007199254740993')
    local n = 1
    for i = 1, 19 do
        for j = -1, 1 do
            decimal(n + j, string.format('%d', n + j))
            decimal(-n + j, string.format('%d', -n + j))
        end
        n = n * 10
    end
    for i = 1, 1024 do
        n = n * 6364136223846793005 + 1442695040888963407
        decimal(n, string.format('%d', n))
    end
    assert(tostring(1.0) == '1.0' and '' .. 1.5 == '1.5')

    local mixed, observed = {}, setmetatable({}, {__mode = 'v'})
    -- The only reference can sit at any lane of an otherwise scalar
    -- group, in particular just after three non-collectable tags.
    local ptr = debug.upvalueid(function() return mixed end, 1)
    for lane = 1, 4 do
        for i = 1, 256, 4 do
            mixed[i], mixed[i+1], mixed[i+2], mixed[i+3] = false, ptr, 12, 0.5
            mixed[i+lane-1] = {i}
            observed[i] = mixed[i+lane-1]
        end
        collectgarbage()
        for i = 1, 256, 4 do
            assert(observed[i] == mixed[i+lane-1] and observed[i][1] == i)
        end
    end
    for i = 1, 1024 do mixed[i] = i end
    for i = 1, 1024, 4 do mixed[i], mixed[i+1] = false, nil end
    for start = 1, 4 do
        for i = start, 1024, 17 do
            mixed[i] = {i, 'live' .. i}
            observed[i] = mixed[i]
        end
        collectgarbage('step', 1)
        collectgarbage()
        for i = start, 1024, 17 do
            assert(observed[i] == mixed[i] and mixed[i][1] == i and mixed[i][2] == 'live' .. i)
        end
    end
end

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
