-- test_r44.lua -- Release 44 Packet D behavioral & allocation verification for
-- api_callbacks.lua, api_hooks.lua, rgon.lua (PlayerManager & hot hooks), and
-- api_innate.lua.
--
-- Runs standalone under Lua 5.3+ against the real files in scripts/recomp/rgon:
--   lua53 scripts/recomp/rgon/test_r44.lua scripts/recomp/rgon
--   lua53 scripts/recomp/rgon/test_r44.lua scripts/recomp/rgon legacy

local dir = (arg and arg[1]) or "scripts/recomp/rgon"
local checks, failed = 0, 0
local function T(name, cond, detail)
  checks = checks + 1
  if not cond then failed = failed + 1 end
  print("RGON " .. (cond and "ok   " or "FAIL ") .. name .. (detail ~= nil and (" -- " .. tostring(detail)) or ""))
end

local function read_file(path)
  local f, err = io.open(path, "rb")
  if not f then return nil, "no file " .. path .. " (" .. tostring(err) .. ")" end
  local s = f:read("*a")
  f:close()
  return s
end

local function load_lua(name)
  local path = dir .. "/" .. name
  local src, err = read_file(path)
  if not src then return nil, err end
  return load(src, "@" .. path, "t")
end

-- Return bytes allocated by fn(...), comparing against a warmed baseline so Lua 5.3's
-- CallInfo growth after collectgarbage("collect") doesn't masquerade as table allocs.
local function alloc_bytes(fn, ...)
  collectgarbage("collect")
  collectgarbage("collect")
  collectgarbage("stop")
  local before = collectgarbage("count")
  fn(...)
  local after = collectgarbage("count")
  collectgarbage("restart")
  return (after - before) * 1024
end
local function alloc_bytes_warmed(fn, warm_fn, ...)
  collectgarbage("collect")
  collectgarbage("collect")
  collectgarbage("stop")
  if warm_fn then warm_fn() end
  local before = collectgarbage("count")
  fn(...)
  local after = collectgarbage("count")
  collectgarbage("restart")
  return (after - before) * 1024
end

-- Mark mock luabridge objects (__ud = true) so loaded scripts see type(x) == "userdata",
-- matching the real engine's C++ userdata objects (Entity, Vector, BitSet128, ItemConfig).
local real_type = type
local function ud_type(x)
  if real_type(x) == "table" and rawget(x, "__ud") then return "userdata" end
  return real_type(x)
end

------------------------------------------------------------------------------
-- Minimal faithful mock of Isaac's main.lua + host_rgon.c bridge
------------------------------------------------------------------------------
local mem = {}
local function r8(a) return mem[a] or 0 end
local function w8(a, v) mem[a] = v & 0xff end
local function r16(a) return (r8(a)) | (r8(a + 1) << 8) end
local function w16(a, v) w8(a, v) w8(a + 1, v >> 8) end
local function r32(a)
  return (r8(a)) | (r8(a + 1) << 8) | (r8(a + 2) << 16) | (r8(a + 3) << 24)
end
local function ri32(a)
  local v = r32(a)
  return v >= 0x80000000 and v - 0x100000000 or v
end
local function w32(a, v)
  v = v & 0xffffffff
  w8(a, v) w8(a + 1, v >> 8) w8(a + 2, v >> 16) w8(a + 3, v >> 24)
end
local function fpack(f) return string.unpack("<I4", string.pack("<f", f)) end
local function funpack(u) return string.unpack("<f", string.pack("<I4", u & 0xffffffff)) end
local function rf32(a) return funpack(r32(a)) end
local function wf32(a, f) w32(a, fpack(f)) end

-- Guest object addresses
local G_GAME, G_HUD, G_ROOM, G_LEVEL = 0x200000, 0x210000, 0x220000, 0x230000
local G_ENGINE, G_HOLDER, G_RUNNER_KEY = 0x240000, 0x240100, 77
local G_STATE = 0x240200
local G_SMELTED_BUF = 0x250000
local G_PLAYER = 0x300000
local G_PLAYER_2 = 0x304000
local G_SLOT = 0x310000
local G_NPC_A, G_NPC_B = 0x320000, 0x324000
local G_PICKUP = 0x330000
local G_WISP = 0x340000
local G_ITEM_1 = 0x350000
local G_ESP = 0x400000
local G_VEC = 0x410000

local VTABLE = {
  Entity = 0x00b6730c, EntityPlayer = 0x00b6bdd0, EntityNPC = 0x00b67468, EntityPickup = 0x00b67f24,
  EntityTear = 0x00b64eac, EntityFamiliar = 0x00b6491c, EntityEffect = 0x00b63bdc, EntityBomb = 0x00b670f4,
  EntityLaser = 0x00b7cd40, EntityKnife = 0x00b7cb4c, EntityProjectile = 0x00b64990, Slot = 0x00b64c50,
}
w32(G_PLAYER, VTABLE.EntityPlayer)
w32(G_PLAYER_2, VTABLE.EntityPlayer)
w32(G_NPC_A, VTABLE.EntityNPC)
w32(G_NPC_B, VTABLE.EntityNPC)
w32(G_PICKUP, VTABLE.EntityPickup)
w32(G_WISP, VTABLE.EntityFamiliar)
w32(G_SLOT, VTABLE.Slot)
-- Smelted vector on G_PLAYER: 64 trinket slots
w32(G_PLAYER + 0x1748, G_SMELTED_BUF)
w32(G_PLAYER + 0x174c, G_SMELTED_BUF + 64 * 4)
-- HUD slot 0 pointing back to G_HUD, index 0, player G_PLAYER
w32(G_HUD, G_PLAYER)
w32(G_HUD + 4, G_HUD)
w16(G_HUD + 8, 0)
w32(G_HUD + 0x200, 1)
w32(G_HUD + 0x208, 1)
-- Fake g_LuaEngine holder
w32(0x00c71690, G_ENGINE)
w32(G_ENGINE + 0x10, G_HOLDER)
w32(G_ENGINE + 0x18, G_STATE)
w32(G_HOLDER, G_STATE)
w32(G_HOLDER + 4, G_RUNNER_KEY)

local logs = {}
local counts = { vec_at = 0, vec_new = 0, obj = 0, get_ptr_hash = 0, get_hud = 0, get_callbacks = {} }
local hooked = {}       -- slot -> { before, after, post_if_kept, filter }
local registry = {}

local function make_ud(mt, a, vt)
  return setmetatable({ __ptr = a, __vt = vt or 0x00b00000, __ud = true }, mt)
end

-- Vector & BitSet128 mocks using userdata-like proxy via newproxy? Lua 5.3 has no newproxy;
-- we create real tables where needed, and test type()=="userdata" paths with a light helper
-- or io.tmpfile? Better: wrap userdata check only for is_vector/is_bitset test via file or
-- note in Lua 5.3 `Vector` can stay a table with __add and X/Y; for `is_vector` we test with
-- real Lua userdata via `io.tmpfile()`? Even better: test both non-userdata and real Lua
-- file userdata (throws on .X + .Y) cleanly!
local function make_vec(x, y)
  counts.vec_new = counts.vec_new + 1
  local mt
  mt = {
    __add = function(a, b) return make_vec(a.X + b.X, a.Y + b.Y) end,
    __eq = function(a, b) return a.X == b.X and a.Y == b.Y end,
    __index = function() return nil end,
    __newindex = rawset,
  }
  return setmetatable({ X = x + 0.0, Y = y + 0.0, __ud = true }, mt)
end
Vector = setmetatable({ Zero = make_vec(0, 0), One = make_vec(1, 1) }, {
  __call = function(_, x, y) return make_vec(x or 0, y or 0) end,
})
counts.vec_new = 0
Color = setmetatable({}, { __call = function(_, r, g, b, a) return { R = r, G = g, B = b, A = a, __ud = true } end })
BitSet128 = setmetatable({}, { __call = function(_, l, h) return { l = l or 0, h = h or 0, __ud = true } end })
EntityRef = setmetatable({}, { __call = function(_, e) return { Entity = e, __ptr = 0x450000, __ud = true } end })
EntityPtr = setmetatable({}, { __call = function(_, e) return { Ref = e, __ud = true } end })

-- Globals enums (include all tables enums_ex.lua augments so it loads cleanly with zero errors)
Achievement = {}
DoorSlot = { LEFT0 = 0, UP0 = 1, RIGHT0 = 2, DOWN0 = 3, LEFT1 = 4, UP1 = 5, RIGHT1 = 6, DOWN1 = 7 }
EffectVariant = {}
EntityPartition = {}
EventCounter = {}
GameStateFlag = {}
GridRooms = {}
MainMenuType = {}
Music = {}
RoomType = {}
SoundEffect = {}
ModCallbacks = {
  MC_NPC_UPDATE = 0, MC_POST_UPDATE = 1, MC_POST_RENDER = 2, MC_USE_ITEM = 3,
  MC_POST_PEFFECT_UPDATE = 4, MC_FAMILIAR_UPDATE = 6, MC_ENTITY_TAKE_DMG = 11,
  MC_POST_GAME_STARTED = 15, MC_PRE_GAME_EXIT = 17, MC_POST_CURSE_EVAL = 12,
  MC_PRE_MOD_UNLOAD = 32, MC_POST_ENTITY_REMOVE = 67, MC_POST_PICKUP_SELECTION = 37,
  MC_GET_CARD = 20, MC_PRE_PICKUP_COLLISION = 38, MC_PRE_NPC_COLLISION = 30,
  MC_PRE_PLAYER_COLLISION = 33, MC_PRE_TEAR_COLLISION = 42, MC_PRE_FAMILIAR_COLLISION = 26,
  MC_PRE_BOMB_COLLISION = 60, MC_PRE_KNIFE_COLLISION = 53, MC_PRE_PROJECTILE_COLLISION = 46,
}
CallbackPriority = { IMPORTANT = -200, EARLY = -100, DEFAULT = 0, LATE = 100 }
EntityType = { ENTITY_PLAYER = 1, ENTITY_TEAR = 2, ENTITY_FAMILIAR = 3, ENTITY_BOMB = 4, ENTITY_PICKUP = 5, ENTITY_SLOT = 6, ENTITY_GAPER = 10, ENTITY_FLY = 13 }
PickupVariant = { PICKUP_COLLECTIBLE = 100, PICKUP_HEART = 10 }
CollectibleType = { COLLECTIBLE_SAD_ONION = 1, COLLECTIBLE_BIRTHRIGHT = 619, COLLECTIBLE_GLOWING_HOUR_GLASS = 422 }
TrinketType = { TRINKET_CANCER = 39 }
EntityFlag = { FLAG_NO_QUERY = 1 << 21, FLAG_NO_TARGET = 1 << 22 }
EntityCollisionClass = { ENTCOLL_NONE = 0 }
EntityGridCollisionClass = { GRIDCOLL_NONE = 0 }
AddHealthType = { RED = 0, MAX = 1, SOUL = 2, BLACK = 3, ETERNAL = 4, GOLDEN = 5, BONE = 6, ROTTEN = 7, BROKEN = 8 }
StatusEffect = { POISON = 1, FREEZE = 2, BURN = 3, CHARMED = 4, CONFUSION = 5, FEAR = 6, MIDAS_FREEZE = 7, SHRINK = 8, SLOWING = 9, KNOCKBACK = 10 }
EvaluateStatStage = { TEARS_UP = 0, FLAT_TEARS = 1, DAMAGE_UP = 2, FLAT_DAMAGE = 3 }
SplitTearType = { QUAD = 1, PARASITE = 2, BONE = 3 }

-- Load real enums_ex.lua if available so callback IDs match the real repo
do
  local ex_src = read_file(dir .. "/../../../third_party/REPENTOGON/repentogon/resources/scripts/enums_ex.lua")
  if ex_src then
    local ch = load(ex_src, "@enums_ex.lua", "t")
    if ch then pcall(ch) end
  end
end

-- Faithful main.lua callback tables
local Callbacks = {}
local defaultCallbackMeta = {
  __matchParams = function(a, b)
    return not a or not b or a == -1 or b == -1 or a == b
  end,
}
local ORIGINAL_DEFAULT_MATCH = defaultCallbackMeta.__matchParams
local function _RunCallback(callbackId, param, ...)
  local callbacks = Callbacks[callbackId]
  if callbacks then
    local matchFunc = getmetatable(callbacks).__matchParams or defaultCallbackMeta.__matchParams
    for _, v in ipairs(callbacks) do
      if matchFunc(param, v.Param) then
        local result = v.Function(v.Mod, ...)
        if result ~= nil then return result end
      end
    end
  end
end
registry[G_RUNNER_KEY] = _RunCallback

local player_objs = {}
local function mk_player(idx, addr, ptype, ctrl, parent, items, trinkets, num_items, trig_mult)
  local p = {
    __ptr = addr, __ud = true, ControllerIndex = ctrl, Parent = parent, Variant = 0,
    Position = make_vec(100, 100),
    _type = ptype, _items = items or {}, _trinkets = trinkets or {},
    _num_items = num_items or {}, _trig_mult = trig_mult or {},
    _active = {}, _ghost = false, _eval_count = 0, _costumes = {},
  }
  function p:GetPlayerType() return self._type end
  function p:HasCollectible(id, onlyReal) return (self._items[id] or 0) > 0 end
  function p:GetCollectibleNum(id, onlyReal) return self._num_items[id] or self._items[id] or 0 end
  function p:HasTrinket(id, onlyReal) return (self._trinkets[id] or 0) > 0 end
  function p:GetTrinketMultiplier(id) return self._trig_mult[id] or self._trinkets[id] or 0 end
  function p:IsCoopGhost()
    if self._ghost == "throw" then error("ghost boom") end
    return self._ghost
  end
  function p:GetActiveItem(slot) return self._active[slot] or 0 end
  function p:AddCacheFlags() end
  function p:EvaluateItems() self._eval_count = self._eval_count + 1 end
  function p:AddCostume() end
  function p:RemoveCostume() end
  player_objs[idx] = p
  return p
end

local p0 = mk_player(0, G_PLAYER, 0, 0, nil, { [1] = 1 }, {}, { [1] = 1 }, {})
local p1 = mk_player(1, G_PLAYER_2, 1, 0, nil, { [2] = 1, [619] = 1 }, { [39] = 1 }, { [2] = 3 }, { [39] = 2 })
local pm_order = {}
local pm_num = 2
local hud_obj = { __ptr = G_HUD }
local room_obj = { __ptr = G_ROOM }
local level_obj = {
  __ptr = G_LEVEL,
  GetCurrentRoomIndex = function() return 84 end,
  GetRoomByIdx = function(_, idx) return { __ptr = G_ROOM } end,
}
local seeds_obj = { GetStartSeed = function() return 12345 end }
local game_obj = {
  __ptr = G_GAME,
  GetNumPlayers = function() return pm_num end,
  GetPlayer = function(_, i) pm_order[#pm_order + 1] = i return player_objs[i] end,
  GetHUD = function() counts.get_hud = counts.get_hud + 1 return hud_obj end,
  GetRoom = function() return room_obj end,
  GetLevel = function() return level_obj end,
  GetSeeds = function() return seeds_obj end,
  IsGreedMode = function() return false end,
  Spawn = function(_, et, var, pos, vel, spawner, sub, seed)
    local w = {
      __ptr = G_WISP, Type = et, Variant = var, SubType = sub, InitSeed = seed,
      Visible = true, _exists = true,
      AddEntityFlags = function() end, RemoveFromOrbit = function() end,
      Exists = function(self) return self._exists end,
      Remove = function(self) self._exists = false end,
      ToFamiliar = function(self) return self end,
    }
    return w
  end,
}
Game = function() return game_obj end
Random = function() return 0x12340000 end
GetPtrHash = function(x)
  counts.get_ptr_hash = counts.get_ptr_hash + 1
  if type(x) == "table" and x.__ptr then return x.__ptr end
  error("GetPtrHash bad object")
end

local item_cfg_1 = { __ptr = G_ITEM_1, __ud = true, AddCostumeOnPickup = false, CacheFlags = 0 }
local item_config = {
  GetCollectible = function(_, id)
    if id == 1 or id == 2 or id == 3 then return item_cfg_1 end
    return nil
  end,
  GetTrinket = function(_, id)
    if id == 39 or id == 40 then return { __ptr = G_ITEM_1 + 0x100, AddCostumeOnPickup = false, CacheFlags = 0 } end
    return nil
  end,
  GetNullItem = function() return nil end,
}

local builtin_state = {}
Isaac = {
  GetCallbacks = function(id, createIfMissing)
    counts.get_callbacks[id] = (counts.get_callbacks[id] or 0) + 1
    if createIfMissing and not Callbacks[id] then
      Callbacks[id] = setmetatable({}, defaultCallbackMeta)
    end
    return Callbacks[id] or {}
  end,
  SetBuiltInCallbackState = function(id, on) builtin_state[id] = on and true or nil end,
  AddPriorityCallback = function(mod, id, priority, fn, param)
    if type(priority) ~= "number" then error("bad argument #3 (number expected)") end
    if type(fn) ~= "function" then error("bad argument #4 (function expected)") end
    local cbs = Isaac.GetCallbacks(id, true)
    local wasEmpty = #cbs == 0
    local pos = #cbs + 1
    for i = #cbs, 1, -1 do
      if cbs[i].Priority <= priority then break else pos = pos - 1 end
    end
    table.insert(cbs, pos, { Mod = mod, Function = fn, Priority = priority, Param = param })
    if wasEmpty and type(id) == "number" then Isaac.SetBuiltInCallbackState(id, true) end
  end,
  AddCallback = function(mod, id, fn, param)
    if type(fn) ~= "function" then error("bad argument #3 (function expected)") end
    Isaac.AddPriorityCallback(mod, id, CallbackPriority.DEFAULT, fn, param)
  end,
  RemoveCallback = function(mod, id, fn)
    if type(fn) ~= "function" then error("bad argument #3 (function expected)") end
    local cbs = Callbacks[id]
    if cbs then
      for i = #cbs, 1, -1 do
        if cbs[i].Function == fn then table.remove(cbs, i) end
      end
      if not next(cbs) and type(id) == "number" then Isaac.SetBuiltInCallbackState(id, false) end
    end
  end,
  RunCallbackWithParam = _RunCallback,
  RunCallback = function(id, ...) return _RunCallback(id, nil, ...) end,
  DebugString = function(s) logs[#logs + 1] = s end,
  ConsoleOutput = function() end,
  GetItemConfig = function() return item_config end,
  RegisterMod = function() end,
}

function _UnloadMod(mod)
  for id, cbs in pairs(Callbacks) do
    for i = #cbs, 1, -1 do
      if cbs[i] and cbs[i].Mod == mod then table.remove(cbs, i) end
    end
    if #cbs == 0 and type(id) == "number" then Isaac.SetBuiltInCallbackState(id, false) end
  end
end

function RegisterMod(name, ver)
  return {
    Name = name,
    AddCallback = function(self, id, fn, param) Isaac.AddCallback(self, id, fn, param) end,
    AddPriorityCallback = function(self, id, prio, fn, param) Isaac.AddPriorityCallback(self, id, prio, fn, param) end,
    RemoveCallback = function(self, id, fn) Isaac.RemoveCallback(self, id, fn) end,
  }
end

-- Class static tables for rgon.lua
local function make_class(name)
  local cls = { __index = function() return nil end, __propget = {}, __propset = {} }
  local mt = { __class = cls, __const = cls }
  _G[name] = setmetatable({}, mt)
  return cls
end
for _, cname in ipairs({ "Entity", "EntityPlayer", "EntityNPC", "EntityPickup", "EntityTear", "EntityFamiliar",
  "EntityEffect", "EntityBomb", "EntityLaser", "EntityKnife", "EntityProjectile", "Sprite", "Level", "Room",
  "GridEntity", "GridEntityDesc", "TearParams" }) do
  make_class(cname)
end
EntityPickup.GetRandomPickupVelocity = nil
PlayerTypes = { ActiveItemDesc = setmetatable({}, { __class = { __propget = {}, __propset = {} } }) }

local B = {
  API = 1, HOOKS = 192, INSN = 1,
  ptr = function(x)
    if type(x) == "table" and x.__ptr then return x.__ptr end
    if x == nil then return 0 end
    error("ptr bad value")
  end,
  ud = function(x) return 0x500000 end,
  r8 = r8, r16 = r16, r32 = r32, ri32 = ri32, rf32 = rf32, rf64 = function() return 0 end,
  w8 = w8, w16 = w16, w32 = w32, wf32 = wf32, wf64 = function() end,
  f2i = fpack, i2f = funpack,
  str = function() return "" end, stdstr = function() return "" end,
  alloc = function() return 0x480000 end, free = function() end,
  call = function(va, self, ref)
    if va == 0x006acd10 and counts.ignores then return counts.ignores(self, ref) end
    return 0, 0, 0
  end,
  cfn = function(f) return f end,
  obj = function(mt, addr, vt)
    counts.obj = counts.obj + 1
    if addr == 0 then return nil end
    if addr == G_PLAYER then return p0 end
    if addr == G_PLAYER_2 then return p1 end
    return make_ud(mt, addr, vt)
  end,
  vec_at = function(mt, addr, vt)
    counts.vec_at = counts.vec_at + 1
    return make_vec(rf32(addr), rf32(addr + 4))
  end,
  hook = function(slot, before, after)
    local h = hooked[slot] or {}
    h.before, h.after = before, after
    hooked[slot] = h
  end,
  hook_post_if_kept = function(slot, on)
    local h = hooked[slot] or {}
    h.post_if_kept = on
    hooked[slot] = h
  end,
  hook_filter = function(slot, off, all, set)
    local h = hooked[slot] or {}
    h.filter = { off = off, all = all, set = set }
    hooked[slot] = h
  end,
  gate = function(r) _G.REPENTOGON = r end,
  log = function(s) logs[#logs + 1] = s end,
  env = function(k)
    if k == "ISAAC_RGON_AUTO" then return "0" end
    if k == "ISAAC_RGON_HOOKS" and arg then return arg[3] end
  end,
  registry = function(key, fn)
    local old = registry[key]
    if fn ~= nil then registry[key] = fn end
    return old
  end,
  reg = function() return 0 end,
  xmm = function() return 0 end,
  load = function(name)
    if name == "enums_ex.lua" then
      return load_lua("../../../third_party/REPENTOGON/repentogon/resources/scripts/enums_ex.lua")
    end
    if name == "api_callbacks.lua" or name == "api_hooks.lua" or name == "api_innate.lua" or name == "hook_slots.lua" then
      return load_lua(name)
    end
    if name == "api_misc.lua" then
      return function(T)
        local layer_mod = { Name = "REPENTOGON" }
        T.listen = function(id, fn, prio)
          Isaac.AddPriorityCallback(layer_mod, id, prio or CallbackPriority.DEFAULT, fn)
        end
        T.slot_obj = function(addr)
          counts.obj = counts.obj + 1
          return { __ptr = addr, __ud = true, Variant = r32(addr + 0x2c) }
        end
      end
    end
    return nil, "no file " .. name
  end,
}

-- Model the host's independent PRE filter and frame ownership. Run the
-- same suite with "legacy" to exercise a bridge without these four methods.
local c_frames, c_seq = {}, 0
if not arg or arg[2] ~= "legacy" then
  function B.hook_col_pre(slot, id, off, all, set)
    local h = hooked[slot] or {}
    h.pre_filter = id and { id = id, off = off, all = all, set = set } or nil
    hooked[slot] = h
  end
  function B.col_c_depth() return #c_frames end
  function B.col_c_take(id, ent, param)
    local f = c_frames[#c_frames]
    if f and not f.consumed and f.id == id and f.self == ent and (f.any or f.param == param) then
      f.consumed = true
      return f.tok
    end
  end
  function B.col_c_set(tok, ov)
    assert(ov == 0 or ov == 1)
    for i = #c_frames, 1, -1 do
      local f = c_frames[i]
      if f.tok == tok and f.consumed then f.override = ov return end
    end
  end
end

local rgon_chunk, rgon_err = load_lua("rgon.lua")
assert(rgon_chunk, rgon_err)
type = ud_type
rgon_chunk(B)
type = real_type
local load_errs = {}
for i = 1, #logs do
  if logs[i]:find("stopped:") or logs[i]:find("did not load:") or logs[i]:find("is missing") then
    load_errs[#load_errs + 1] = logs[i]
  end
end
T("rgon.lua loaded enums_ex, api_callbacks, api_innate, and api_hooks with zero errors",
  #load_errs == 0 and type(REPENTOGON) == "table" and type(PlayerManager) == "table"
    and type(REPENTOGON.Extras.Misc.CallbackIndex) == "table",
  table.concat(load_errs, " | "))

local stats = REPENTOGON.Extras.Misc.CallbackIndex
local mod = RegisterMod("test_r44", 1)
local mod2 = RegisterMod("test_r44_2", 1)

-- Pull slot map from real hook_slots.lua
local slot_chunk = load_lua("hook_slots.lua")
local SLOTS = slot_chunk()
local function slot_of(name)
  local s = SLOTS[name]
  if type(s) == "string" then s = SLOTS[s] end
  return s[1]
end

-- A native PRE registration alone can switch on a wrapper. Check the
-- diagnostic slot allowlist before running the unrestricted suite.
if arg and arg[3] then
  mod:AddCallback(ModCallbacks.MC_PRE_NPC_COLLISION, function() end)
  mod:AddCallback(ModCallbacks.MC_PRE_TEAR_COLLISION, function() end)
  local npc = hooked[slot_of("Entity_NPC::HandleCollision")]
  local tear = hooked[slot_of("Entity_Tear::HandleCollision")]
  T("restricted hook slots gate both C and Lua", not tear.before and not tear.pre_filter
    and (npc.before ~= nil) == (arg[3] ~= "0") and (npc.pre_filter ~= nil) == (arg[3] ~= "0"))
  print("RGON END " .. checks .. " " .. failed)
  if failed > 0 then os.exit(1) end
  return
end

------------------------------------------------------------------------------
-- 1. api_callbacks.lua: nil shortcut, per-list invalidation, zero-alloc audit, diff
------------------------------------------------------------------------------
do
  -- Verify param == nil skips DEFAULT_META.__matchParams in all hot runners & iterator
  local match_calls = 0
  local function spy_hook(ev)
    local info = debug.getinfo(2, "f")
    if info and info.func == ORIGINAL_DEFAULT_MATCH then match_calls = match_calls + 1 end
  end
  local function count_match(fn, ...)
    match_calls = 0
    debug.sethook(spy_hook, "c")
    local ok, res = pcall(fn, ...)
    debug.sethook()
    if not ok then error(res, 0) end
    return res, match_calls
  end

  local id_first = "R44_FIRST"
  local id_noret = ModCallbacks.MC_POST_ADD_COLLECTIBLE
  local id_fbreak = ModCallbacks.MC_CAN_SELECT_CHARACTER
  local id_prerend = ModCallbacks.MC_PRE_NPC_RENDER
  local id_fold = ModCallbacks.MC_EVALUATE_STAT
  local order = {}
  mod:AddPriorityCallback(id_first, CallbackPriority.EARLY, function() order[#order + 1] = "e" end, 1)
  mod:AddPriorityCallback(id_first, CallbackPriority.DEFAULT, function() order[#order + 1] = "d" end, 2)
  mod:AddPriorityCallback(id_first, CallbackPriority.LATE, function() order[#order + 1] = "l" return "hit" end)

  local p0_stat, f0_stat, b0_stat = stats.plain, stats.fast, stats.built
  order = {}
  local res, mc = count_match(Isaac.RunCallbackWithParam, id_first, nil)
  T("run_first(nil) returns hit in priority order, skips __matchParams, bumps plain only",
    res == "hit" and table.concat(order, "") == "edl" and mc == 0
      and stats.plain == p0_stat + 1 and stats.fast == f0_stat and stats.built == b0_stat,
    string.format("res=%s order=%s match_calls=%d", tostring(res), table.concat(order, ""), mc))

  local noret1 = function() order[#order + 1] = "n1" return 99 end
  local noret2 = function() order[#order + 1] = "n2" error("boom") end
  local noret3 = function() order[#order + 1] = "n3" end
  mod:AddCallback(id_noret, noret1, 5)
  mod:AddCallback(id_noret, noret2, 6)
  mod:AddCallback(id_noret, noret3)
  order = {}
  local rn, mcn = count_match(Isaac.RunCallbackWithParam, id_noret, nil)
  T("run_no_return(nil) runs all (even after error), returns nil, skips __matchParams",
    rn == nil and table.concat(order, ",") == "n1,n2,n3" and mcn == 0,
    string.format("order=%s match_calls=%d", table.concat(order, ","), mcn))
  mod:RemoveCallback(id_noret, noret1)
  mod:RemoveCallback(id_noret, noret2)
  mod:RemoveCallback(id_noret, noret3)

  mod:AddCallback(id_fbreak, function() order[#order + 1] = "f1" return true end, 1)
  mod:AddCallback(id_fbreak, function() order[#order + 1] = "f2" return false end, 2)
  mod:AddCallback(id_fbreak, function() order[#order + 1] = "f3" end, 3)
  order = {}
  local rf, mcf = count_match(Isaac.RunCallbackWithParam, id_fbreak, nil)
  T("run_false_break(nil) stops only on false, skips __matchParams",
    rf == false and table.concat(order, ",") == "f1,f2" and mcf == 0,
    string.format("res=%s order=%s match_calls=%d", tostring(rf), table.concat(order, ","), mcf))

  mod:AddCallback(id_prerend, function() order[#order + 1] = "r1" end, 1)
  mod:AddCallback(id_prerend, function() order[#order + 1] = "r2" return false end, 2)
  mod:AddCallback(id_prerend, function() order[#order + 1] = "r3" end, 3)
  order = {}
  local rr, mcr = count_match(Isaac.RunCallbackWithParam, id_prerend, nil, {}, make_vec(1, 2))
  T("run_pre_render(nil) stops on false, skips __matchParams",
    rr == false and table.concat(order, ",") == "r1,r2" and mcr == 0,
    string.format("res=%s order=%s match_calls=%d", tostring(rr), table.concat(order, ","), mcr))

  mod:AddCallback(id_fold, function(_, p, s, v) return v + 10 end, 1)
  mod:AddCallback(id_fold, function(_, p, s, v) return v * 2 end, 2)
  local rfold, mcfold = count_match(Isaac.RunCallbackWithParam, id_fold, nil, p0, 0, 5)
  T("iterator(nil) via fold rule threads arg 3 and skips __matchParams",
    rfold == 30 and mcfold == 0, string.format("res=%s match_calls=%d", tostring(rfold), mcfold))

  local r2, mc2 = count_match(Isaac.RunCallbackWithTwoParams, id_fold, nil, 99, p0, 0, 5)
  T("RunCallbackWithTwoParams(nil, 99) skips __matchParams", r2 == 30 and mc2 == 0,
    string.format("res=%s match_calls=%d", tostring(r2), mc2))

  -- Custom metatable __matchParams MUST still be called even with param == nil
  local id_custom = "R44_CUSTOM_MT"
  local custom_calls = 0
  local custom_list = Isaac.GetCallbacks(id_custom, true)
  custom_list[1] = { Mod = mod, Function = function() return "custom_hit" end, Priority = 0, Param = 42 }
  setmetatable(custom_list, {
    __matchParams = function(a, b)
      custom_calls = custom_calls + 1
      return a == b
    end,
  })
  local rc_nil = Isaac.RunCallbackWithParam(id_custom, nil)
  local rc_42 = Isaac.RunCallbackWithParam(id_custom, 42)
  T("custom __matchParams is still called for param==nil and can reject nil",
    rc_nil == nil and rc_42 == "custom_hit" and custom_calls == 2,
    string.format("nil=%s 42=%s calls=%d", tostring(rc_nil), tostring(rc_42), custom_calls))

  -- NaN, false, -1, 0, string, float 2.0
  local id_edge = "R44_EDGE"
  local seen = {}
  local function reg_edge(tag, p) mod:AddCallback(id_edge, function() seen[#seen + 1] = tag end, p) end
  reg_edge("any", nil); reg_edge("m1", -1); reg_edge("z", 0); reg_edge("two", 2); reg_edge("s", "s")
  local function fire_edge(p) seen = {} Isaac.RunCallbackWithParam(id_edge, p) return table.concat(seen, ",") end
  T("edge params: false, -1, NaN match all; 0, 2.0, string match exact + any/-1",
    fire_edge(false) == "any,m1,z,two,s"
      and fire_edge(-1) == "any,m1,z,two,s"
      and fire_edge(0 / 0) == "any,m1"
      and fire_edge(0) == "any,m1,z"
      and fire_edge(2.0) == "any,m1,two"
      and fire_edge("s") == "any,m1,s",
    table.concat({ fire_edge(false), fire_edge(-1), fire_edge(0 / 0), fire_edge(0), fire_edge(2.0), fire_edge("s") }, " | "))

  -- Per-list invalidation: mutating idB must NOT flush idA
  local idA, idB = "R44_GEN_A", "R44_GEN_B"
  local fa = function() return 1 end
  local fb = function() return 2 end
  mod:AddCallback(idA, fa, 1)
  mod:AddCallback(idB, fb, 1)
  Isaac.RunCallbackWithParam(idA, 1)
  Isaac.RunCallbackWithParam(idB, 1)
  local b_before, f_before = stats.built, stats.fast
  local fb2 = function() return 3 end
  mod:AddCallback(idB, fb2, 1)
  mod:AddPriorityCallback(idB, CallbackPriority.LATE, function() return 4 end, 1)
  mod:RemoveCallback(idB, fb2)
  -- Erroring known mutation must not break per-list scoping
  pcall(Isaac.AddPriorityCallback, mod, idB, "bad", fb2, 1)
  local ra = Isaac.RunCallbackWithParam(idA, 1)
  T("known mutations on idB do not flush idA's index",
    ra == 1 and stats.fast == f_before + 1 and stats.built == b_before,
    string.format("built +%d fast +%d", stats.built - b_before, stats.fast - f_before))
  Isaac.RunCallbackWithParam(idB, 1)
  T("idB rebuilds after its own mutations", stats.built == b_before + 1, stats.built - b_before)

  -- Unknown __newindex write falls back to global epoch invalidation
  local b_unk = stats.built
  local lb = Isaac.GetCallbacks(idB)
  lb[#lb + 1] = { Mod = mod, Function = function() return 9 end, Priority = 999, Param = 1 }
  Isaac.RunCallbackWithParam(idA, 1)
  Isaac.RunCallbackWithParam(idB, 1)
  T("unknown __newindex write flushes both idA and idB", stats.built == b_unk + 2, stats.built - b_unk)
  table.remove(lb)

  -- _UnloadMod falls back to global epoch invalidation
  Isaac.RunCallbackWithParam(idA, 1)
  Isaac.RunCallbackWithParam(idB, 1)
  local b_unl = stats.built
  _UnloadMod(mod2)
  Isaac.RunCallbackWithParam(idA, 1)
  Isaac.RunCallbackWithParam(idB, 1)
  T("_UnloadMod flushes both idA and idB", stats.built == b_unl + 2, stats.built - b_unl)

  -- Nested reentrant firing of same callback with inner mutation
  local id_nest = "R44_NEST_CB"
  local nlog, inner_fired = {}, false
  local g2
  local g1 = function()
    nlog[#nlog + 1] = "o1"
    if not inner_fired then
      inner_fired = true
      mod:RemoveCallback(id_nest, g2)
      Isaac.RunCallbackWithParam(id_nest, 7)
    end
  end
  g2 = function() nlog[#nlog + 1] = "o2" end
  local g3 = function() nlog[#nlog + 1] = "o3" end
  mod:AddCallback(id_nest, g1, 7)
  mod:AddCallback(id_nest, g2, 7)
  mod:AddCallback(id_nest, g3, 7)
  Isaac.RunCallbackWithParam(id_nest, 7)
  T("nested reentrant callback with inner removal stays consistent with live list",
    table.concat(nlog, ",") == "o1,o1,o3,o3", table.concat(nlog, ","))

  -- Locate upvalue recursively across wrapped closures
  local function find_uv(fn, target, seen_fn)
    seen_fn = seen_fn or {}
    if type(fn) ~= "function" or seen_fn[fn] then return nil end
    seen_fn[fn] = true
    for i = 1, 80 do
      local uname, uval = debug.getupvalue(fn, i)
      if not uname then break end
      if uname == target then return uval end
      if type(uval) == "function" then
        local found = find_uv(uval, target, seen_fn)
        if found ~= nil then return found end
      end
    end
  end

  do
    local run = Isaac.RunCallbackWithParam
    local by_id, by_list = find_uv(run, "index_by_id"), find_uv(run, "index")
    local layer = find_uv(run, "T")
    T("callback index has a direct id cache and no list_gen", type(by_id) == "table"
      and type(by_list) == "table" and find_uv(run, "list_gen") == nil)

    -- Force any table-key read to miss and count it, including reads inside
    -- the walk. The direct hit must not consult the weak index at all.
    for _, id in ipairs({ "W2_FIRST", id_noret, id_fbreak, id_prerend }) do
      local hits, change = 0, false
      local function tail() hits = hits + 1 end
      local function head()
        if change then change = false mod:AddCallback(id, tail, 9231) end
      end
      mod:AddCallback(id, head, 9231)
      run(id, 9231)
      local list, ix = Isaac.GetCallbacks(id), by_id[id]
      local mt, reads = getmetatable(by_list), 0
      rawset(by_list, list, nil)
      mt.__index = function() reads = reads + 1 return ix end
      run(id, 9231)
      local it = Isaac.GetCallbackIterator(id, 9231)
      local found = it()
      mt.__index = nil
      rawset(by_list, list, ix)
      T("warm dispatch and iterator bypass the weak index for " .. id,
        reads == 0 and found.Function == head and ix.list == list and by_id[id] == ix, reads)
      local left = stats.left
      change = true
      run(id, 9231)
      T("mid-walk append retires the shared index for " .. id,
        hits == 1 and ix.stale and by_id[id] == nil and by_list[list] == nil
          and it().Function == tail and it() == nil and stats.left == left + 2)
      mod:RemoveCallback(id, head)
      mod:RemoveCallback(id, tail)
    end

    local id = "W2_REPLACE"
    mod:AddCallback(id, function() end, 8)
    mod:AddCallback(id, function() return 2 end, 8)
    local it = Isaac.GetCallbackIterator(id, 8)
    local ix, list = by_id[id], Callbacks[id]
    it()
    local notified, notify = 0, layer.on_list_mutated
    layer.on_list_mutated = function(l, k)
      if l == list and k == id then notified = notified + 1 end
      return notify(l, k)
    end
    list[2] = { Mod = mod, Function = function() return 3 end, Param = 8, Priority = 0 }
    local live = it()
    layer.on_list_mutated = notify
    T("changed kept entry evicts both caches and notifies hooks", live == list[2] and ix.stale
      and not by_id[id] and not by_list[list] and notified == 1 and run(id, 8) == 3)
    local old = by_id[id]
    Callbacks[id] = setmetatable({ list[1], { Mod = mod, Function = function() return 4 end,
        Param = 8, Priority = 0 } }, defaultCallbackMeta)
    local ret = run(id, 8)
    layer.invalidate_list(list)
    T("replacing a list at equal length preserves its new id entry on old-list invalidation",
      old.stale and ret == 4 and by_id[id] == by_list[Callbacks[id]] and by_id[id].list == Callbacks[id])
  end

  -- Sanity-check that alloc_bytes_warmed detects real allocations
  local probe_alloc = alloc_bytes_warmed(function() return { 1, 2, 3 } end, function() end)
  T("alloc_bytes_warmed detects real table allocations", probe_alloc > 0, string.format("probe=%.1f", probe_alloc))

  -- 1) Prove via debug hook on a dedicated list that call 256 does NOT enter audit_same and call 257 DOES.
  local id_aud_spy = "R44_AUDIT_SPY"
  mod:AddCallback(id_aud_spy, function() end, 7)
  local audit_fn = find_uv(Isaac.RunCallbackWithParam, "audit_same")
  assert(type(audit_fn) == "function", "failed to locate audit_same upvalue")
  local audit_calls = 0
  local function audit_spy()
    local info = debug.getinfo(2, "f")
    if info and info.func == audit_fn then audit_calls = audit_calls + 1 end
  end
  for _ = 1, 255 do Isaac.RunCallbackWithParam(id_aud_spy, 7) end
  audit_calls = 0
  debug.sethook(audit_spy, "c")
  Isaac.RunCallbackWithParam(id_aud_spy, 7) -- call 256 (uses=255)
  debug.sethook()
  local audit_on_256 = audit_calls
  audit_calls = 0
  debug.sethook(audit_spy, "c")
  Isaac.RunCallbackWithParam(id_aud_spy, 7) -- call 257 (uses=256)
  debug.sethook()
  local audit_on_257 = audit_calls

  -- 2) Measure call 257 WITHOUT debug.sethook overhead (warm CallInfo with audit_same on a throwaway list first).
  local id_aud = "R44_AUDIT"
  local alog, record = {}, false
  local function reg_a(tag, p) mod:AddCallback(id_aud, function() if record then alog[#alog + 1] = tag end end, p) end
  reg_a("a", 7); reg_a("b", 8); reg_a("c", 7)
  local la = Isaac.GetCallbacks(id_aud)
  for _ = 1, 256 do Isaac.RunCallbackWithParam(id_aud, 7) end
  local h_clean = stats.healed
  local bytes_257 = alloc_bytes_warmed(Isaac.RunCallbackWithParam, function()
    -- Call 257 on id_aud_spy triggers audit_same? No, already at 257; run 256 more to warm CallInfo through audit_same!
    for _ = 1, 256 do Isaac.RunCallbackWithParam(id_aud_spy, 7) end
  end, id_aud, 7)
  T("256th cached use (call 257) actually enters audit_same, allocates 0 bytes, and does not heal",
    audit_on_256 == 0 and audit_on_257 == 1 and bytes_257 == 0 and stats.healed == h_clean,
    string.format("audit256=%d audit257=%d bytes=%.1f healed=%d", audit_on_256, audit_on_257, bytes_257, stats.healed - h_clean))

  -- Silent entry replacement at an unvisited slot (index 2, Param 8 -> Param 7)
  record = true
  local h0 = stats.healed
  local audit_cache = find_uv(Isaac.RunCallbackWithParam, "index_by_id")
  local audited = audit_cache[id_aud]
  local audit_layer = find_uv(Isaac.RunCallbackWithParam, "T")
  local notified, notify = 0, audit_layer.on_list_mutated
  audit_layer.on_list_mutated = function(l, k)
    if l == la and k == id_aud then notified = notified + 1 end
    return notify(l, k)
  end
  Isaac.RunCallbackWithParam(idA, 1)
  local unrelated = audit_cache[idA]
  local saved2 = la[2]
  la[2] = { Mod = mod, Function = function() if record then alog[#alog + 1] = "X" end end, Priority = 0, Param = 7 }
  local seen_at
  for n = 1, 256 do
    alog = {}
    Isaac.RunCallbackWithParam(id_aud, 7)
    if table.concat(alog, "") == "aXc" then seen_at = n break end
  end
  audit_layer.on_list_mutated = notify
  Isaac.RunCallbackWithParam(idA, 1)
  T("audit notifies hooks once and leaves unrelated lists cached",
    notified == 1 and audit_cache[idA] == unrelated and not unrelated.stale)
  T("silent in-place entry overwrite at unvisited slot heals within 256 uses",
    seen_at ~= nil and seen_at <= 256 and stats.healed == h0 + 1 and audited.stale
      and audit_cache[id_aud] ~= audited, tostring(seen_at) .. " uses")

  -- Silent Param mutation in place (7 -> 8)
  local h1 = stats.healed
  la[2].Param = 8
  local seen_p
  for n = 1, 256 do
    alog = {}
    Isaac.RunCallbackWithParam(id_aud, 7)
    if table.concat(alog, "") == "ac" then seen_p = n break end
  end
  T("silent in-place Param edit heals within 256 uses",
    seen_p ~= nil and seen_p <= 256 and stats.healed == h1 + 1, tostring(seen_p) .. " uses")
  la[2] = saved2

  -- Randomized differential trace against reference walk (incl. exceptions & mutations)
  local seed = 0x51a7b3c9
  local function rnd(n)
    seed = (seed * 1103515245 + 12345) & 0x7fffffff
    return ((seed >> 16) % n) + 1
  end
  local PARAMS = { false, -1, 0, 1, 2, 3, "s" }
  local FIRES = { false, -1, 0, 1, 2, 2.0, 3, 0 / 0, "s", "t" }
  local PRIOS = { -200, -100, 0, 0, 100 }
  local function ref_walk(id, param, ...)
    local list = Isaac.GetCallbacks(id)
    local i = 0
    while true do
      i = i + 1
      local cb = list[i]
      if cb == nil then return nil end
      local b = cb.Param
      if not param or not b or param == -1 or b == -1 or param == b then
        local ok, ret = pcall(cb.Function, cb.Mod, ...)
        if ok and ret ~= nil then return ret end
      end
    end
  end
  local diff_bad, diff_why = 0, nil
  for t = 1, 80 do
    local n = 3 + rnd(12)
    local plan = { first = n }
    for k = 1, n + 4 do
      local spec = { param = PARAMS[rnd(#PARAMS)], prio = PRIOS[rnd(#PRIOS)] }
      if k <= n then
        local r = rnd(10)
        if r == 1 then spec.act, spec.at = "self", rnd(3)
        elseif r == 2 then spec.act, spec.at, spec.who = "other", rnd(3), rnd(n)
        elseif r == 3 then spec.act, spec.at, spec.new = "add", rnd(3), n + rnd(4)
        elseif r == 4 then spec.act, spec.at = "err", rnd(3)
        elseif r == 5 then spec.answer = rnd(3)
        elseif r == 6 then spec.answer, spec.val = rnd(3), false end
      end
      plan[k] = spec
    end
    local function run_side(id, is_ref)
      local fns, tr = {}, {}
      local function mk(k)
        local spec, runs = plan[k], 0
        local f
        f = function(_, a)
          runs = runs + 1
          tr[#tr + 1] = k .. ":" .. tostring(a)
          if spec.act and runs == spec.at then
            if spec.act == "self" then mod:RemoveCallback(id, f)
            elseif spec.act == "other" and fns[spec.who] then mod:RemoveCallback(id, fns[spec.who])
            elseif spec.act == "add" and not fns[spec.new] then
              fns[spec.new] = mk(spec.new)
              local np = plan[spec.new].param
              Isaac.AddPriorityCallback(mod, id, plan[spec.new].prio, fns[spec.new], np == false and nil or np)
            elseif spec.act == "err" then error("trial err") end
          end
          if spec.answer and runs >= spec.answer then
            if spec.val == false then return false end
            return k
          end
        end
        return f
      end
      for k = 1, plan.first do
        fns[k] = mk(k)
        local np = plan[k].param
        Isaac.AddPriorityCallback(mod, id, plan[k].prio, fns[k], np == false and nil or np)
      end
      return tr
    end
    local ida, idb = "R44_DA_" .. t, "R44_DB_" .. t
    local ta, tb = run_side(ida, false), run_side(idb, true)
    local aa, ab = {}, {}
    for fi = 1, 14 do
      local fp = FIRES[rnd(#FIRES)]
      if fp == false then fp = nil end
      ta[#ta + 1] = "F:" .. tostring(fp)
      tb[#tb + 1] = "F:" .. tostring(fp)
      aa[fi] = tostring((Isaac.RunCallbackWithParam(ida, fp, fi)))
      ab[fi] = tostring((ref_walk(idb, fp, fi)))
    end
    if table.concat(ta, ",") ~= table.concat(tb, ",") or table.concat(aa, ",") ~= table.concat(ab, ",") then
      diff_bad = diff_bad + 1
      diff_why = diff_why or ("trial " .. t .. ": answers " .. table.concat(aa, ",") .. " vs " .. table.concat(ab, ","))
    end
  end
  T("80 differential callback trials (nil/false/-1/0/NaN/2.0/str, errors, mutations)", diff_bad == 0, diff_why)
end

------------------------------------------------------------------------------
-- 2. api_hooks.lua: nested HandleCollision, slot 98, wants(), closure-free pcall
------------------------------------------------------------------------------
do
  local M = ModCallbacks
  local npc_slot = slot_of("Entity_NPC::HandleCollision")
  local plr_slot = slot_of("Entity_Player::HandleCollision")
  local slot98 = slot_of("Room::RenderEntityPass_004199d0")
  local hud_act_slot = slot_of("PlayerHUD::RenderActiveItem")
  local hud_tr_slot = slot_of("PlayerHUD::RenderTrinket")
  local eslot_ren = slot_of("Entity_Slot::Render")
  local eslot_col = slot_of("Entity_Slot::HandleCollision")
  local head_slot = slot_of("Entity_Player::RenderHead")

  -- Helper to call a hooked slot the exact way host_rgon.c does (including native filter check!)
  local function filter_allows(flt, self)
    if not flt or flt.all then return true end
    local param = r32(self + flt.off)
    return flt.set and flt.set[param] == true
  end
  local function sim_hook(slot, self, esp, body_fn, edx)
    local h = hooked[slot]
    if not h or not h.before and not h.after and not h.pre_filter then
      local body_eax = body_fn and body_fn(nil) or 0
      return false, body_eax, nil, "unhooked"
    end
    if not filter_allows(h.filter, self) then
      local pre = h.pre_filter
      if not pre or not filter_allows(pre, self) then
        local body_eax = body_fn and body_fn(nil) or 0
        return false, body_eax, nil, "filtered"
      end
      if #c_frames < 64 then
        c_seq = c_seq + 1
        local any = pre.off == 0xffffffff
        local frame = { id = pre.id, self = self, tok = c_seq, any = any,
                        param = not any and r32(self + pre.off) }
        c_frames[#c_frames + 1] = frame
        local body_eax = body_fn and body_fn(nil) or 0
        assert(c_frames[#c_frames] == frame)
        c_frames[#c_frames] = nil
        return false, frame.override or body_eax, nil, "C"
      end
    end
    local skip, eax, retn
    if h.before then skip, eax, retn = h.before(self, esp, edx or 0) end
    if skip == true then return true, eax, retn end
    local body_eax = body_fn and body_fn(skip) or 0
    if h.post_if_kept and skip == nil then return false, body_eax, nil, "post_skipped" end
    if h.after then
      local new_eax = h.after(self, esp, body_eax, skip)
      if new_eax ~= nil then body_eax = new_eax end
    end
    return false, body_eax, nil, skip
  end

  -- Nested HandleCollision: A (outer) -> B (inner, skip) -> A (inner, identical self, Collide=true)
  local col_log = {}
  local pre_step = 0
  w32(G_NPC_A + 0x28, 10)
  w32(G_NPC_B + 0x28, 11)
  local npc_pre = function(_, ent)
    pre_step = pre_step + 1
    if pre_step == 1 then return { Collide = false } end -- outer A: override 1, keep POST
    if pre_step == 2 then return { Collide = true } end  -- inner A: override 0, keep POST
    return nil
  end
  local npc_post = function(_, ent) col_log[#col_log + 1] = "POST_NPC:" .. string.format("%x", ent.__ptr) end
  local plr_pre = function() return true end -- inner B: true = ignore (override 1, skip effects & POST)
  local plr_post = function() col_log[#col_log + 1] = "POST_PLR" end
  mod:AddCallback(M.MC_PRE_NPC_COLLISION, npc_pre)
  mod:AddCallback(M.MC_POST_NPC_COLLISION, npc_post)
  mod:AddCallback(M.MC_PRE_PLAYER_COLLISION, plr_pre)
  mod:AddCallback(M.MC_POST_PLAYER_COLLISION, plr_post)

  w32(G_ESP + 4, G_PLAYER) w8(G_ESP + 8, 1)
  local _, ov_outer, _, tok_outer = sim_hook(npc_slot, G_NPC_A, G_ESP, function(tok1)
    local skip_a = registry[G_RUNNER_KEY](M.MC_PRE_NPC_COLLISION, 10, make_ud({}, G_NPC_A))
    assert(skip_a == nil)
    -- Nested B
    local _, ov_b = sim_hook(plr_slot, G_PLAYER, G_ESP, function()
      local skip_b = registry[G_RUNNER_KEY](M.MC_PRE_PLAYER_COLLISION, 0, p0)
      assert(skip_b == true) -- false => ignore (1) => skip_b == true
      -- Nested A (identical self G_NPC_A!)
      local _, ov_in = sim_hook(npc_slot, G_NPC_A, G_ESP, function()
        local skip_a2 = registry[G_RUNNER_KEY](M.MC_PRE_NPC_COLLISION, 10, make_ud({}, G_NPC_A))
        assert(skip_a2 == nil)
        return 9
      end)
      col_log[#col_log + 1] = "OV_IN:" .. tostring(ov_in)
      return 8
    end)
    col_log[#col_log + 1] = "OV_B:" .. tostring(ov_b)
    return 7
  end)
  col_log[#col_log + 1] = "OV_OUTER:" .. tostring(ov_outer)
  T("nested HandleCollision (A -> B -> A) preserves outer override & POST and suppresses B's POST",
    table.concat(col_log, ",") == "POST_NPC:320000,OV_IN:0,OV_B:8,POST_NPC:320000,OV_OUTER:1" and type(tok_outer) == "number",
    table.concat(col_log, ",") .. " tok=" .. type(tok_outer))

  -- Verify clean stack depth and zero retained refs in HandleCollision upvalues
  local col_after_ref = hooked[npc_slot].after
  local function inspect_col_stack()
    local depth, tables = nil, {}
    for i = 1, 40 do
      local uname, uval = debug.getupvalue(col_after_ref, i)
      if not uname then break end
      if uname == "col_depth" then depth = uval end
      if uname:match("^col_") and type(uval) == "table" then tables[uname] = uval end
    end
    local leftover = {}
    for uname, tbl in pairs(tables) do
      if next(tbl) ~= nil then leftover[#leftover + 1] = uname end
    end
    return depth, leftover
  end
  local d1, left1 = inspect_col_stack()
  T("HandleCollision stack depth is 0 and all stack tables are empty after A->B->A",
    d1 == 0 and #left1 == 0, "depth=" .. tostring(d1) .. " leftover=" .. table.concat(left1, ","))

  -- Unsubscribed inner frame cleanup: outer A pushes, inner B pushes and its after is dropped, outer A unwinds both!
  col_log = {}
  pre_step = 0
  local tok_out2 = hooked[npc_slot].before(G_NPC_A, G_ESP, 0)
  registry[G_RUNNER_KEY](M.MC_PRE_NPC_COLLISION, 10, make_ud({}, G_NPC_A)) -- sets override=1 on frame 1
  local tok_b_drop = hooked[plr_slot].before(G_PLAYER, G_ESP, 0) -- pushed frame 2; after intentionally dropped
  assert(type(tok_b_drop) == "number" and tok_b_drop ~= tok_out2)
  -- Replay check on outer A after dropped inner B
  local ov_out2 = hooked[npc_slot].after(G_NPC_A, G_ESP, 0, tok_out2)
  local d2, left2 = inspect_col_stack()
  -- Replaying stale dropped token or outer token must be a harmless no-op
  local stale_ret = hooked[plr_slot].after(G_PLAYER, G_ESP, 0, tok_b_drop)
  local stale_ret2 = hooked[npc_slot].after(G_NPC_A, G_ESP, 0, tok_out2)
  T("outer HandleCollision unwinds dropped inner frame, keeps outer override/POST, rejects stale tokens",
    ov_out2 == 1 and table.concat(col_log, ",") == "POST_NPC:320000" and d2 == 0 and #left2 == 0
      and stale_ret == nil and stale_ret2 == nil,
    string.format("ov=%s log=%s d=%s left=%s", tostring(ov_out2), table.concat(col_log, ","), tostring(d2), table.concat(left2, ",")))

  -- Slot 98: post_if_kept, non-matching skipped, matching returns false (not table) and fires POST
  local s98_hits = 0
  mod:AddCallback(M.MC_POST_ROOM_RENDER_ENTITIES, function() s98_hits = s98_hits + 1 end)
  w32(G_ESP, 0x00810000)
  local _, _, _, st_miss = sim_hook(slot98, G_ROOM, G_ESP)
  w32(G_ESP, 0x00810c97)
  local _, _, _, st_hit = sim_hook(slot98, G_ROOM, G_ESP)
  T("slot 98 uses post_if_kept, returns false (no table sentinel) at 0x00810c97, skips other return sites",
    hooked[slot98].post_if_kept == true and st_miss == "post_skipped" and st_hit == false and s98_hits == 1,
    string.format("pik=%s miss=%s hit=%s hits=%d", tostring(hooked[slot98].post_if_kept), tostring(st_miss), tostring(st_hit), s98_hits))

  -- wants() semantics for nil/-1/false + per-callback invalidation
  local w_id_a, w_id_b = M.MC_PRE_NPC_RENDER, M.MC_PRE_PICKUP_RENDER
  mod:AddCallback(w_id_a, function() end, 10)
  mod:AddCallback(w_id_b, function() end, 20)
  local function find_uv(fn, target, seen_fn)
    seen_fn = seen_fn or {}
    if type(fn) ~= "function" or seen_fn[fn] then return nil end
    seen_fn[fn] = true
    for i = 1, 40 do
      local uname, uval = debug.getupvalue(fn, i)
      if not uname then break end
      if uname == target then return uval end
      if type(uval) == "function" then
        local found = find_uv(uval, target, seen_fn)
        if found ~= nil then return found end
      end
    end
  end
  local wants_fn = find_uv(hooked[slot_of("Entity_NPC::Render")].before, "wants")
  assert(type(wants_fn) == "function", "failed to locate wants() upvalue")
  T("wants(id, nil/-1/false) returns true when only Param=10 listener exists",
    wants_fn(w_id_a, nil) == true and wants_fn(w_id_a, -1) == true and wants_fn(w_id_a, false) == true
      and wants_fn(w_id_a, 99) == false and wants_fn(w_id_a, 10) == true)
  local gcb_a0 = counts.get_callbacks[w_id_a] or 0
  local fb_extra = function() end
  mod:AddCallback(w_id_b, fb_extra, 21)
  mod:RemoveCallback(w_id_b, fb_extra)
  assert(wants_fn(w_id_a, 10) == true)
  T("mutating w_id_b does not invalidate w_id_a's wants() cache",
    (counts.get_callbacks[w_id_a] or 0) == gcb_a0,
    tostring((counts.get_callbacks[w_id_a] or 0) - gcb_a0))
  _UnloadMod(mod2)
  local gcb_after_unl = counts.get_callbacks[w_id_a] or 0
  assert(wants_fn(w_id_a, 10) == true)
  T("_UnloadMod invalidates wants() cache via global epoch",
    (counts.get_callbacks[w_id_a] or 0) == gcb_after_unl + 1,
    tostring((counts.get_callbacks[w_id_a] or 0) - gcb_after_unl))

  -- wants() before allocations in RenderActiveItem, RenderTrinket, Entity_Slot::Render,
  -- Entity_Slot::HandleCollision, head_body
  mod:AddCallback(M.MC_PRE_PLAYERHUD_RENDER_ACTIVE_ITEM, function() end, 999)
  mod:AddCallback(M.MC_PRE_PLAYERHUD_TRINKET_RENDER, function() end, 1)
  mod:AddCallback(M.MC_PRE_SLOT_RENDER, function() end, 77)
  mod:AddCallback(M.MC_PRE_SLOT_COLLISION, function() end, 77)
  mod:AddCallback(M.MC_PRE_RENDER_PLAYER_HEAD, function() end, 99)
  w32(G_SLOT + 0x2c, 1)
  w32(G_ESP + 4, 0) w32(G_ESP + 8, G_VEC) wf32(G_VEC, 3) wf32(G_VEC + 4, 4)
  counts.vec_at, counts.vec_new, counts.obj, counts.get_hud = 0, 0, 0, 0
  hooked[hud_act_slot].before(G_HUD, G_ESP, 0)
  hooked[hud_tr_slot].before(G_HUD, G_ESP, 0)
  hooked[eslot_ren].before(G_SLOT, G_ESP, 0)
  hooked[eslot_col].before(G_SLOT, G_ESP, 0)
  hooked[head_slot].before(G_PLAYER, G_ESP, 0)
  T("uninterested RenderActiveItem/RenderTrinket/SlotRender/SlotCollision/RenderHead skip vec_at/Vector/HUD allocs",
    counts.vec_at == 0 and counts.vec_new == 0 and counts.get_hud == 1,
    string.format("vec_at=%d vec_new=%d get_hud=%d obj=%d", counts.vec_at, counts.vec_new, counts.get_hud, counts.obj))

  -- Closure-free protected helpers: is_vector / is_bitset / item_at / RenderActiveItem throwing IsCoopGhost
  local dummy_tfe, dummy_ae = function() end, function() end
  mod:AddCallback(M.MC_PRE_APPLY_TEARFLAG_EFFECTS, dummy_tfe)
  mod:AddCallback(M.MC_POST_PLAYER_ADD_EFFECT, dummy_ae)
  local is_vec = find_uv(hooked[slot_of("Entity_Tear::ApplyTearFlagEffects")].before, "is_vector")
  local is_bs = find_uv(hooked[slot_of("Entity_Tear::ApplyTearFlagEffects")].before, "is_bitset")
  local item_at = find_uv(hooked[slot_of("TemporaryEffects::AddEffect")].before, "item_at")
  mod:RemoveCallback(M.MC_PRE_APPLY_TEARFLAG_EFFECTS, dummy_tfe)
  mod:RemoveCallback(M.MC_POST_PLAYER_ADD_EFFECT, dummy_ae)
  assert(is_vec and is_bs and item_at, "failed to locate is_vector/is_bitset/item_at upvalues")
  -- Temporarily enable ud_type while exercising userdata-checking helpers
  local bad_ud = io.tmpfile()
  T("is_vector / is_bitset accept valid objects and reject throwing userdata cleanly",
    is_vec(make_vec(1, 2)) == true and is_vec(bad_ud) == false and is_vec({}) == false
      and is_bs(BitSet128(1, 2)) == true and is_bs(bad_ud) == false and is_bs({}) == false)
  bad_ud:close()
  w32(G_ITEM_1 + 4, 1)
  local got_item = item_at(G_ITEM_1, "test")
  local wrong_item = item_at(G_ITEM_1 + 0x40, "test_wrong")
  T("item_at resolves matching ItemConfig object and returns false for wrong address",
    got_item == item_cfg_1 and wrong_item == false)

  p0._ghost = "throw"
  p0._active[0] = 999
  local ok_gh = pcall(hooked[hud_act_slot].before, G_HUD, G_ESP, 0)
  p0._ghost = false
  p0._active[0] = 0
  T("RenderActiveItem survives throwing IsCoopGhost without per-call closure", ok_gh == true)

  -- Cleanup
  mod:RemoveCallback(M.MC_PRE_NPC_COLLISION, npc_pre)
  mod:RemoveCallback(M.MC_POST_NPC_COLLISION, npc_post)
  mod:RemoveCallback(M.MC_PRE_PLAYER_COLLISION, plr_pre)
  mod:RemoveCallback(M.MC_POST_PLAYER_COLLISION, plr_post)

  -- R44-A1: note() captures frame BEFORE game_run so an abandoned inner collision (even identical self!)
  -- cannot swallow the outer PRE result.
  do
  col_log = {}
  local inner_done = false
  local outer_npc_pre, outer_npc_post
  outer_npc_post = function(_, ent) col_log[#col_log + 1] = "OUTER_POST:" .. string.format("%x", ent.__ptr) end
  outer_npc_pre = function(_, ent)
    if not inner_done then
      inner_done = true
      -- Nested identical-self collision pushes frame 2; its after is intentionally abandoned.
      local tok_in = hooked[npc_slot].before(G_NPC_A, G_ESP, 0)
      assert(type(tok_in) == "number")
      -- Inner PRE removes a POST listener (leaving outer frame's abandoned inner frame on top of stack!)
      mod:RemoveCallback(M.MC_POST_NPC_COLLISION, outer_npc_post)
      return { Collide = false } -- outer override = 1
    end
    return nil
  end
  mod:AddCallback(M.MC_PRE_NPC_COLLISION, outer_npc_pre)
  mod:AddCallback(M.MC_POST_NPC_COLLISION, outer_npc_post)
  local tok_a1 = hooked[npc_slot].before(G_NPC_A, G_ESP, 0)
  local skip_a1 = registry[G_RUNNER_KEY](M.MC_PRE_NPC_COLLISION, 10, make_ud({}, G_NPC_A))
  local ov_a1 = hooked[npc_slot].after(G_NPC_A, G_ESP, 7, tok_a1)
  local d_a1, left_a1 = inspect_col_stack()
  T("note() captures outer collision frame before game_run (survives abandoned identical-self inner frame)",
    skip_a1 == nil and ov_a1 == 1 and d_a1 == 0 and #left_a1 == 0,
    string.format("skip=%s ov=%s d=%s left=%s", tostring(skip_a1), tostring(ov_a1), tostring(d_a1), table.concat(left_a1, ",")))
  mod:RemoveCallback(M.MC_PRE_NPC_COLLISION, outer_npc_pre)
  end

  -- R44-A2: removing the final POST listener during PRE keeps collision slot armed until after runs,
  -- drains stack cleanly, then disarms (repeated cycles); also verify physical override survives final
  -- POST removal and physical-only PRE override with zero POST subscribers.
  do
  for cycle = 1, 2 do
    local p_post_cb = function() end
    local p_pre_cb = function()
      mod:RemoveCallback(M.MC_POST_PLAYER_COLLISION, p_post_cb)
      return nil
    end
    mod:AddCallback(M.MC_POST_PLAYER_COLLISION, p_post_cb)
    mod:AddCallback(M.MC_PRE_PLAYER_COLLISION, p_pre_cb)
    local tok_c = hooked[plr_slot].before(G_PLAYER, G_ESP, 0)
    registry[G_RUNNER_KEY](M.MC_PRE_PLAYER_COLLISION, 0, p0)
    local stayed_armed = hooked[plr_slot].after ~= nil
    hooked[plr_slot].after(G_PLAYER, G_ESP, 5, tok_c)
    local held_for_pre = hooked[plr_slot].after ~= nil and hooked[plr_slot].before ~= nil
    local d_c, left_c = inspect_col_stack()
    mod:RemoveCallback(M.MC_PRE_PLAYER_COLLISION, p_pre_cb)
    local disarmed_after = hooked[plr_slot].after == nil and hooked[plr_slot].before == nil
    T("cycle " .. cycle .. ": final POST removed in PRE stays armed, drains stack, then disarms when PRE clears",
      stayed_armed and held_for_pre and disarmed_after and d_c == 0 and #left_c == 0,
      string.format("stay=%s held=%s disarm=%s d=%s", tostring(stayed_armed), tostring(held_for_pre), tostring(disarmed_after), tostring(d_c)))
  end
  -- Final POST removed in PRE while PRE also returns { Collide = false }: PRE keeps the slot armed.
  local p_post_ov = function() end
  local p_pre_ov = function()
    mod:RemoveCallback(M.MC_POST_PLAYER_COLLISION, p_post_ov)
    return { Collide = false }
  end
  mod:AddCallback(M.MC_POST_PLAYER_COLLISION, p_post_ov)
  mod:AddCallback(M.MC_PRE_PLAYER_COLLISION, p_pre_ov)
  local tok_ov = hooked[plr_slot].before(G_PLAYER, G_ESP, 0)
  registry[G_RUNNER_KEY](M.MC_PRE_PLAYER_COLLISION, 0, p0)
  local stayed_ov = hooked[plr_slot].after ~= nil
  local ov_ret = hooked[plr_slot].after(G_PLAYER, G_ESP, 5, tok_ov)
  local kept_for_ov = hooked[plr_slot].after ~= nil
  local d_ov, left_ov = inspect_col_stack()
  mod:RemoveCallback(M.MC_PRE_PLAYER_COLLISION, p_pre_ov)
  T("final POST removed in PRE with {Collide=false} preserves override=1 and keeps slot armed",
    stayed_ov and ov_ret == 1 and kept_for_ov and d_ov == 0 and #left_ov == 0,
    string.format("stay=%s ov=%s kept=%s d=%s", tostring(stayed_ov), tostring(ov_ret), tostring(kept_for_ov), tostring(d_ov)))
  -- Physical-only PRE override with zero POST subscribers on Entity_Tear:
  -- must work on the VERY FIRST collision without priming!
  local tear_slot = slot_of("Entity_Tear::HandleCollision")
  local G_TEAR = 0x328000
  w32(G_TEAR, VTABLE.EntityTear) w32(G_TEAR + 0x2c, 3)
  local tear_pre = function() return { Collide = false } end
  mod:AddCallback(M.MC_PRE_TEAR_COLLISION, tear_pre)
  local armed_t = hooked[tear_slot] ~= nil and hooked[tear_slot].before ~= nil
  local _, ov_t1, _, path_t1 = sim_hook(tear_slot, G_TEAR, G_ESP, function()
    registry[G_RUNNER_KEY](M.MC_PRE_TEAR_COLLISION, 3, make_ud({}, G_TEAR))
    return 4
  end)
  mod:RemoveCallback(M.MC_PRE_TEAR_COLLISION, tear_pre)
  local disarmed_t = hooked[tear_slot].before == nil and hooked[tear_slot].after == nil
  local d_t, left_t = inspect_col_stack()
  T("physical-only PRE override with no POST subscriber works on the VERY FIRST collision and disarms cleanly",
    armed_t and ov_t1 == 1 and disarmed_t and d_t == 0 and #left_t == 0,
    string.format("armed=%s ov=%s disarm=%s d=%s", tostring(armed_t), tostring(ov_t1), tostring(disarmed_t), tostring(d_t)))
  T("first physical-only override uses the selected bridge and releases its frame",
    B.hook_col_pre and path_t1 == "C" and not hooked[tear_slot].pre_filter and #c_frames == 0
      or not B.hook_col_pre and type(path_t1) == "number", path_t1)

  -- Filtered nested same-entity collision (no inner frame pushed) must NOT mark outer frame answered!
  local filt_post_hits = 0
  local filt_outer_pre_ran = false
  local filt_post = function() filt_post_hits = filt_post_hits + 1 end
  local filt_pre = function()
    if not filt_outer_pre_ran then
      filt_outer_pre_ran = true
      -- Simulate a nested filtered same-entity collision hitting note() with NO frame pushed, returning true (skip)
      local inner_skip = registry[G_RUNNER_KEY](M.MC_PRE_NPC_COLLISION, 10, make_ud({}, G_NPC_A))
      assert(inner_skip == true)
      return nil -- outer collision runs normally and MUST still fire POST!
    end
    return true
  end
  mod:AddCallback(M.MC_PRE_NPC_COLLISION, filt_pre)
  mod:AddCallback(M.MC_POST_NPC_COLLISION, filt_post)
  w32(G_NPC_A + 0x28, 10)
  w32(G_ESP + 4, G_PLAYER) w8(G_ESP + 8, 0)
  sim_hook(npc_slot, G_NPC_A, G_ESP, function()
    local outer_skip = registry[G_RUNNER_KEY](M.MC_PRE_NPC_COLLISION, 10, make_ud({}, G_NPC_A))
    assert(outer_skip == nil)
    return 0
  end)
  mod:RemoveCallback(M.MC_PRE_NPC_COLLISION, filt_pre)
  mod:RemoveCallback(M.MC_POST_NPC_COLLISION, filt_post)
  T("filtered nested same-entity collision does not mark outer frame answered",
    filt_post_hits == 1, filt_post_hits)
  end

  do
    local pre, post = M.MC_PRE_NPC_COLLISION, M.MC_POST_NPC_COLLISION
    local function physical() return { Collide = true } end
    local function observe() end
    mod:AddCallback(pre, physical, 10)
    local h = hooked[npc_slot]
    -- Exercise the Lua overflow/legacy handler directly and cross sequence 8191.
    local valid, wrapped, last = true, false, nil
    local before_reads = counts.get_callbacks[pre]
    for i = 1, 8193 do
      local tok = h.before(G_NPC_A, G_ESP, 0)
      if math.type(tok) ~= "integer" or tok < 0x10001 or tok > 0x1fffffff then valid = false break end
      if last == 0x1fff0001 and tok == 0x10001 then wrapped = true end
      h.after(G_NPC_A, G_ESP, 0, tok)
      last = tok
    end
    T("Lua collision tokens wrap from 8191 to 1 in the inline range", valid and wrapped)
    T("vanilla PRE interest reuses the cached parameter set", counts.get_callbacks[pre] - before_reads <= 1)

    if B.hook_col_pre then
      local run = registry[G_RUNNER_KEY]
      local ent = make_ud({}, G_NPC_A)
      T("hook_col_pre leaves the Lua POST filter empty on PRE-only slots",
        h.pre_filter.id == pre and h.pre_filter.off == 0x28 and not h.pre_filter.all
          and h.pre_filter.set[10] and not h.filter.all and next(h.filter.set) == nil)
      local _, body, _, miss = sim_hook(npc_slot, G_NPC_B, G_ESP, function() return 9 end)
      local _, untouched, _, no_note = sim_hook(npc_slot, G_NPC_A, G_ESP, function() return 8 end)
      T("PRE misses and collisions without a runner preserve guest EAX",
        miss == "filtered" and body == 9 and no_note == "C" and untouched == 8 and #c_frames == 0)
      local _, result = sim_hook(npc_slot, G_NPC_A, G_ESP, function()
        assert(B.col_c_depth() == 1)
        assert(not B.col_c_take(pre + 1, G_NPC_A, 10) and not B.col_c_take(pre, G_NPC_B, 10)
          and not B.col_c_take(pre, G_NPC_A, 11))
        run(pre, 10, ent)
        assert(not B.col_c_take(pre, G_NPC_A, 10))
        return 9
      end)
      T("C take validates id, self and param, consumes once and preserves override zero", result == 0)
      mod:AddCallback(post, observe, 11)
      local _, _, _, path_pre = sim_hook(npc_slot, G_NPC_A, G_ESP)
      local _, _, _, path_post = sim_hook(npc_slot, G_NPC_B, G_ESP)
      T("disjoint PRE and POST params choose C and Lua independently",
        path_pre == "C" and type(path_post) == "number" and h.filter.set[11] and not h.filter.set[10])
      mod:RemoveCallback(post, observe)

      local function nest(n)
        local _, eax, _, path = sim_hook(npc_slot, G_NPC_A, G_ESP, function()
          if n == 65 then
            assert(B.col_c_depth() == 64)
            run(pre, 10, ent)
          else
            nest(n + 1)
          end
          return 9
        end)
        if n == 65 then return assert(type(path) == "number" and eax == 0) end
        assert(path == "C" and eax == 9)
      end
      nest(1)
      T("the 65th collision uses Lua without consuming frame 64", #c_frames == 0 and inspect_col_stack() == 0)
    end
    mod:RemoveCallback(pre, physical)
  end

  if B.hook_col_pre then
    local pre, post = M.MC_PRE_NPC_COLLISION, M.MC_POST_NPC_COLLISION
    local run, ent = registry[G_RUNNER_KEY], make_ud({}, G_NPC_A)
    local stage, inner, middle = 0
    local function observe() end
    local function body()
      run(pre, 10, ent)
      return 7
    end
    local function mixed()
      stage = stage + 1
      if stage == 1 then
        mod:AddCallback(post, observe)
        local _, eax, _, path = sim_hook(npc_slot, G_NPC_A, G_ESP, body)
        middle = type(path) == "number" and eax
        return { Collide = false }
      elseif stage == 2 then
        mod:RemoveCallback(post, observe)
        local _, eax, _, path = sim_hook(npc_slot, G_NPC_A, G_ESP, body)
        inner = path == "C" and eax
        return { Collide = true }
      end
      return { Collide = false }
    end
    mod:AddCallback(pre, mixed)
    local _, outer, _, path = sim_hook(npc_slot, G_NPC_A, G_ESP, body)
    mod:RemoveCallback(pre, mixed)
    local depth, left = inspect_col_stack()
    T("mixed C -> Lua -> C collisions with identical self keep all three overrides",
      stage == 3 and path == "C" and outer == 1 and middle == 0 and inner == 1
        and depth == 0 and #left == 0 and #c_frames == 0 and not hooked[npc_slot].pre_filter)

    local calls = 0
    local function reenter()
      calls = calls + 1
      if calls == 1 then run(pre, 10, ent) return nil end
      return { Collide = true }
    end
    mod:AddCallback(pre, reenter)
    local _, unchanged = sim_hook(npc_slot, G_NPC_A, G_ESP, body)
    mod:RemoveCallback(pre, reenter)
    T("a recursive runner without a new wrapper cannot take the C frame twice", calls == 2 and unchanged == 7)

    local function skip() return { SkipCollisionEffects = true, Collide = false } end
    mod:AddCallback(pre, skip)
    local _, raw = sim_hook(npc_slot, G_NPC_A, G_ESP, function()
      assert(run(pre, 10, ent) == true)
      return 6
    end)
    mod:RemoveCallback(pre, skip)
    T("skipped effects return a boolean to the engine without a physical-only override", raw == 6)

    local knife, knife_slot = M.MC_PRE_KNIFE_COLLISION, slot_of("Entity_Knife::HandleCollision")
    local function knife_pre()
      mod:RemoveCallback(knife, knife_pre)
      return { Collide = false }
    end
    mod:AddCallback(knife, knife_pre, 777)
    local k = hooked[knife_slot]
    local off = k.pre_filter.off
    local _, ov, _, where = sim_hook(knife_slot, G_NPC_A, G_ESP, function()
      run(knife, 777, ent)
      return 7
    end)
    T("knife PRE ignores the entity variant and survives removal during the callback",
      off == 0xffffffff and where == "C" and ov == 1 and not k.pre_filter and not k.before and #c_frames == 0)
  end

  -- The engine runs PRE even when a stale wrapper filter passed over the call.
  do
    local pre, run = M.MC_PRE_NPC_COLLISION, registry[G_RUNNER_KEY]
    local h, ent = hooked[npc_slot], make_ud({}, G_NPC_B)
    local hits = 0
    local function physical() hits = hits + 1 return { Collide = true } end
    local function body()
      assert(run(pre, 11, ent) == nil)
      return 7
    end
    local function collide()
      local _, eax, _, path = sim_hook(npc_slot, G_NPC_B, G_ESP, body)
      return eax, path
    end
    local function pre_filter() return B.hook_col_pre and h.pre_filter or h.filter end
    mod:AddCallback(pre, physical, 10)
    local list = Isaac.GetCallbacks(pre)
    assert(wants_fn(pre, 10) and not wants_fn(pre, 11))
    assert(Isaac.RunCallbackWithParam(pre, 10, ent).Collide == true)
    hits = 0
    list[1].Param = 11
    local first, missed = collide()
    local second, path = collide()
    local third = collide()
    T("silent NPC PRE Param edit recovers physical overrides on the next collision",
      missed == "filtered" and first == 7 and second == 0 and third == 0 and hits == 3
        and (B.hook_col_pre and path == "C" and next(h.filter.set) == nil and not h.filter.all
          or not B.hook_col_pre and type(path) == "number"), path)
    T("PRE recovery invalidates old callback positions and cached interest",
      wants_fn(pre, 11) and not wants_fn(pre, 10) and Isaac.RunCallbackWithParam(pre, 10, ent) == nil)
    -- Resynchronizing after a different registration must retain recovered
    -- params alongside the live list until the last listener is removed.
    local function extra() end
    list[1].Param = 10
    mod:AddCallback(pre, extra, 12)
    local f = pre_filter()
    T("PRE resync unions recovered and live parameters", not f.all and f.set[10] and f.set[11] and f.set[12])
    mod:RemoveCallback(pre, extra)
    mod:RemoveCallback(pre, physical)
    T("last PRE removal clears recovery and disarms the slot", not h.before and not h.after and not h.pre_filter)

    -- A cached empty destination delays the runner until its regular audit.
    mod:AddCallback(pre, physical, 10)
    assert(not pre_filter().set[11] and Isaac.RunCallbackWithParam(pre, 11, ent) == nil)
    Isaac.GetCallbacks(pre)[1].Param = 11
    local healed = stats.healed
    for i = 1, 256 do collide() end
    T("callback audit refreshes the PRE filter for a cached empty destination",
      stats.healed == healed + 1 and pre_filter().set[11] and collide() == 0)
    mod:RemoveCallback(pre, physical)

    -- A wildcard registered silently can receive a key that cannot be
    -- represented by an entity field (in particular, NaN is not a table key).
    for _, key in ipairs({ "custom", 0 / 0 }) do
      mod:AddCallback(pre, physical, 10)
      Isaac.GetCallbacks(pre)[1].Param = nil
      local function unkeyed()
        run(pre, key, ent)
        return 7
      end
      sim_hook(npc_slot, G_NPC_B, G_ESP, unkeyed)
      local _, eax = sim_hook(npc_slot, G_NPC_B, G_ESP, unkeyed)
      T("unkeyed PRE recovery accepts " .. tostring(key), pre_filter().all and eax == 0)
      mod:RemoveCallback(pre, physical)
    end
  end

  -- R44-A3: custom __matchParams in wants() and sync_slot
  do
  local sfx_custom_hits = 0
  local sfx_cm_fn = function() sfx_custom_hits = sfx_custom_hits + 1 end
  mod:AddCallback(M.MC_PRE_SFX_PLAY, sfx_cm_fn, 105)
  local sfx_list = Isaac.GetCallbacks(M.MC_PRE_SFX_PLAY)
  local orig_sfx_mt = getmetatable(sfx_list)
  setmetatable(sfx_list, {
    __matchParams = function(a, b) return a ~= nil and b ~= nil and b == a + 100 end,
  })
  w32(G_ESP + 4, 5) wf32(G_ESP + 8, 1.0) w32(G_ESP + 12, 0) w8(G_ESP + 16, 0) wf32(G_ESP + 20, 1.0) wf32(G_ESP + 24, 0.0)
  local sfx_cm_tok = hooked[9].before(0, G_ESP, 0)
  hooked[9].after(0, G_ESP, 0, sfx_cm_tok)
  setmetatable(sfx_list, orig_sfx_mt)
  mod:RemoveCallback(M.MC_PRE_SFX_PLAY, sfx_cm_fn)
  T("custom __matchParams works through gated PRE_SFX_PLAY hook", sfx_custom_hits == 1, sfx_custom_hits)

  local npc_up_slot = slot_of("Entity_NPC::Update")
  local fup = function() end
  mod:AddCallback(M.MC_PRE_FAMILIAR_UPDATE, fup, 105)
  local fup_list = Isaac.GetCallbacks(M.MC_PRE_FAMILIAR_UPDATE)
  local orig_fup_mt = getmetatable(fup_list)
  setmetatable(fup_list, { __matchParams = function(a, b) return b == a + 100 end })
  local fam_up_slot = slot_of("Entity_Familiar::Update")
  _UnloadMod(mod2) -- triggers sync_all_filters()
  local custom_filter_all = hooked[fam_up_slot].filter and hooked[fam_up_slot].filter.all == true
  setmetatable(fup_list, orig_fup_mt)
  mod:RemoveCallback(M.MC_PRE_FAMILIAR_UPDATE, fup)
  T("sync_slot sets match_all for custom __matchParams lists", custom_filter_all == true, tostring(custom_filter_all))
  end

  -- R44-A4: reentrant wants() during AddPriorityCallback (and error path) must not cache stale interest
  do
  local sfx_re_keep = function() end
  local sfx_re_new_hits = 0
  local sfx_re_new = function() sfx_re_new_hits = sfx_re_new_hits + 1 end
  mod:AddCallback(M.MC_PRE_SFX_PLAY, sfx_re_keep, 1)
  local real_set_state = Isaac.SetBuiltInCallbackState
  local reentered = false
  local orig_sfx_mt = getmetatable(Isaac.GetCallbacks(M.MC_PRE_SFX_PLAY))
  local orig_sfx_newindex = orig_sfx_mt.__newindex
  orig_sfx_mt.__newindex = function(t, k, v)
    if not reentered and t == Isaac.GetCallbacks(M.MC_PRE_SFX_PLAY) then
      reentered = true
      -- Reenter wants() BEFORE the new entry is stored at index k!
      local stale = wants_fn(M.MC_PRE_SFX_PLAY, 42)
      assert(stale == false)
    end
    return orig_sfx_newindex(t, k, v)
  end
  mod:AddPriorityCallback(M.MC_PRE_SFX_PLAY, CallbackPriority.LATE, sfx_re_new, 42)
  orig_sfx_mt.__newindex = orig_sfx_newindex
  w32(G_ESP + 4, 42)
  local sfx_re_tok = hooked[9].before(0, G_ESP, 0)
  hooked[9].after(0, G_ESP, 0, sfx_re_tok)
  -- Erroring reentrant registration must also leave interest fresh
  local prev_add = Isaac.AddPriorityCallback
  local ok_re_err = pcall(Isaac.AddPriorityCallback, mod, M.MC_PRE_SFX_PLAY, "not_a_num", sfx_re_new, 43)
  assert(not ok_re_err and prev_add == Isaac.AddPriorityCallback)
  assert(wants_fn(M.MC_PRE_SFX_PLAY, 42) == true)
  mod:RemoveCallback(M.MC_PRE_SFX_PLAY, sfx_re_keep)
  mod:RemoveCallback(M.MC_PRE_SFX_PLAY, sfx_re_new)
  Isaac.SetBuiltInCallbackState = real_set_state
  T("reentrant registration invalidates interest after completion so new listener fires",
    reentered and sfx_re_new_hits == 1, string.format("re=%s hits=%d", tostring(reentered), sfx_re_new_hits))
  end

  -- R44-A5: silent in-place Param edit heals through gated PRE_SFX_PLAY within <= 256 negative hits
  -- even when destination id=11 was already indexed as empty in api_callbacks!
  do
  local sfx_sil_hits = 0
  local sfx_sil_cb = function() sfx_sil_hits = sfx_sil_hits + 1 end
  mod:AddCallback(M.MC_PRE_SFX_PLAY, sfx_sil_cb, 5)
  -- Prime api_callbacks index for id=11 as empty before the silent edit
  Isaac.RunCallbackWithParam(M.MC_PRE_SFX_PLAY, 11)
  local sl_sil = Isaac.GetCallbacks(M.MC_PRE_SFX_PLAY)
  w32(G_ESP + 4, 11)
  local t0 = hooked[9].before(0, G_ESP, 0) hooked[9].after(0, G_ESP, 0, t0)
  assert(sfx_sil_hits == 0)
  sl_sil[1].Param = 11
  local healed_call
  for n = 1, 256 do
    local tk = hooked[9].before(0, G_ESP, 0)
    hooked[9].after(0, G_ESP, 0, tk)
    if sfx_sil_hits > 0 then healed_call = n break end
  end
  mod:RemoveCallback(M.MC_PRE_SFX_PLAY, sfx_sil_cb)
  T("silent in-place Param edit heals within <= 256 calls even with pre-indexed empty destination",
    healed_call ~= nil and healed_call <= 256, tostring(healed_call))
  end

  -- R44-A6: POST registered during PRE fires for RenderActiveItem (with pristine pos/bar),
  -- ApplyTearFlagEffects, BombDamage, and BombTearflagEffects.
  do
  local act_post_pos, act_post_bar
  local act_post_cb = function(_, _, _, pos, _, _, bar) act_post_pos, act_post_bar = pos, bar end
  local act_pre_cb = function(_, _, _, pos, _, _, bar)
    mod:AddCallback(M.MC_POST_PLAYERHUD_RENDER_ACTIVE_ITEM, act_post_cb, 10)
    pos.X = 999
    bar.X = 888
  end
  p0._active[0] = 10
  mod:AddCallback(M.MC_PRE_PLAYERHUD_RENDER_ACTIVE_ITEM, act_pre_cb, 10)
  w32(G_ESP + 4, 0) w32(G_ESP + 8, G_VEC) wf32(G_VEC, 12) wf32(G_VEC + 4, 34)
  w32(G_ESP + 12, 0) wf32(G_ESP + 16, 1.0) wf32(G_ESP + 20, 1.0)
  local _, _, _, act_k = sim_hook(hud_act_slot, G_HUD, G_ESP)
  mod:RemoveCallback(M.MC_PRE_PLAYERHUD_RENDER_ACTIVE_ITEM, act_pre_cb)
  mod:RemoveCallback(M.MC_POST_PLAYERHUD_RENDER_ACTIVE_ITEM, act_post_cb)
  p0._active[0] = 0
  T("RenderActiveItem fires POST registered during PRE with pristine pos/bar",
    act_post_pos ~= nil and act_post_pos.X == 12 and act_post_pos.Y == 34 and act_post_bar.X == 46 and act_post_bar.Y == 51,
    string.format("pos=%s,%s bar=%s,%s", tostring(act_post_pos and act_post_pos.X), tostring(act_post_pos and act_post_pos.Y),
      tostring(act_post_bar and act_post_bar.X), tostring(act_post_bar and act_post_bar.Y)))

  local tfe_slot = slot_of("Entity_Tear::ApplyTearFlagEffects")
  local tfe_post_hits = 0
  local tfe_post_cb = function() tfe_post_hits = tfe_post_hits + 1 end
  local tfe_pre_cb = function() mod:AddCallback(M.MC_POST_APPLY_TEARFLAG_EFFECTS, tfe_post_cb) end
  mod:AddCallback(M.MC_PRE_APPLY_TEARFLAG_EFFECTS, tfe_pre_cb)
  w32(G_ESP + 4, 0) w32(G_ESP + 8, 0) w32(G_ESP + 12, 0) w32(G_ESP + 16, 0) w32(G_ESP + 20, 0) wf32(G_ESP + 24, 3.5)
  local tfe_sk, _, _, tfe_k = (function()
    local h = hooked[tfe_slot]
    local k = h.before(G_NPC_A, G_ESP, G_VEC)
    if h.after then h.after(G_NPC_A, G_ESP, 0, k) end
    return k == true, 0, 0, k
  end)()
  mod:RemoveCallback(M.MC_PRE_APPLY_TEARFLAG_EFFECTS, tfe_pre_cb)
  mod:RemoveCallback(M.MC_POST_APPLY_TEARFLAG_EFFECTS, tfe_post_cb)
  T("ApplyTearFlagEffects fires POST registered during PRE", tfe_post_hits == 1, tfe_post_hits)

  local bd_slot = slot_of("Game::BombDamage")
  local bd_post_hits = 0
  local bd_post_cb = function() bd_post_hits = bd_post_hits + 1 end
  local bd_pre_cb = function() mod:AddCallback(M.MC_POST_BOMB_DAMAGE, bd_post_cb) end
  mod:AddCallback(M.MC_PRE_BOMB_DAMAGE, bd_pre_cb)
  w32(G_ESP + 4, G_VEC) wf32(G_ESP + 8, 100) wf32(G_ESP + 12, 50) w8(G_ESP + 16, 0) w32(G_ESP + 20, 0)
  w32(G_ESP + 24, 0) w32(G_ESP + 28, 0) w32(G_ESP + 32, 0) w32(G_ESP + 36, 0)
  w32(G_ESP + 40, 0) w32(G_ESP + 44, 0) w8(G_ESP + 48, 0)
  sim_hook(bd_slot, G_GAME, G_ESP)
  mod:RemoveCallback(M.MC_PRE_BOMB_DAMAGE, bd_pre_cb)
  mod:RemoveCallback(M.MC_POST_BOMB_DAMAGE, bd_post_cb)
  T("BombDamage fires POST registered during PRE", bd_post_hits == 1, bd_post_hits)

  local bt_slot = slot_of("Game::BombTearflagEffects")
  local bt_post_hits = 0
  local bt_post_cb = function() bt_post_hits = bt_post_hits + 1 end
  local bt_pre_cb = function() mod:AddCallback(M.MC_POST_BOMB_TEARFLAG_EFFECTS, bt_post_cb) end
  mod:AddCallback(M.MC_PRE_BOMB_TEARFLAG_EFFECTS, bt_pre_cb)
  w32(G_ESP + 4, G_VEC) wf32(G_ESP + 8, 50) w32(G_ESP + 12, 0) w32(G_ESP + 16, 0) w32(G_ESP + 20, 0)
  w32(G_ESP + 24, 0) w32(G_ESP + 28, 0) wf32(G_ESP + 32, 1.0)
  sim_hook(bt_slot, G_GAME, G_ESP)
  mod:RemoveCallback(M.MC_PRE_BOMB_TEARFLAG_EFFECTS, bt_pre_cb)
  mod:RemoveCallback(M.MC_POST_BOMB_TEARFLAG_EFFECTS, bt_post_cb)
  T("BombTearflagEffects fires POST registered during PRE", bt_post_hits == 1, bt_post_hits)
  end

  -- The active item and the caller's vector can both change inside the body.
  do
    local pre, post = M.MC_PRE_PLAYERHUD_RENDER_ACTIVE_ITEM, M.MC_POST_PLAYERHUD_RENDER_ACTIVE_ITEM
    local pre_hits, post_hits, got = 0, 0
    local function before(_, _, _, pos, _, _, bar)
      pre_hits = pre_hits + 1
      pos.X, bar.Y = -9, -8
    end
    local function after(_, player, slot, pos, alpha, scale, bar)
      post_hits = post_hits + 1
      got = player == p0 and slot == 1 and alpha == 0.25 and scale == 0.5
        and pos.X == 12 and pos.Y == 34 and bar.X == 11 and bar.Y == 42.5
    end
    local function render()
      p0._active[1] = 10
      w32(G_ESP + 4, 1) w32(G_ESP + 8, G_VEC) w32(G_ESP + 12, 0)
      wf32(G_VEC, 12) wf32(G_VEC + 4, 34) wf32(G_ESP + 16, 1) wf32(G_ESP + 20, 0.25)
      sim_hook(hud_act_slot, G_HUD, G_ESP, function()
        p0._active[1] = 99
        wf32(G_VEC, 100) wf32(G_VEC + 4, 200)
        wf32(G_ESP + 16, 3) wf32(G_ESP + 20, 1)
        mod:AddCallback(post, after, 10)
      end)
      mod:RemoveCallback(post, after)
    end
    mod:AddCallback(pre, before, 10)
    render()
    T("RenderActiveItem delivers pristine arguments to POST registered in the body",
      pre_hits == 1 and post_hits == 1 and got)
    mod:RemoveCallback(pre, before)
    -- The slot is still armed for the unrelated PRE item 999.
    got = false
    render()
    T("RenderActiveItem retains the snapshot even on an unmatched PRE",
      pre_hits == 1 and post_hits == 2 and got)
    p0._active[1] = 0

    local order = {}
    local function observe(_, _, _, pos) order[#order + 1] = pos.X end
    mod:AddCallback(post, observe, 0)
    wf32(G_VEC, 15)
    sim_hook(hud_act_slot, G_HUD, G_ESP, function()
      wf32(G_VEC, 30)
      sim_hook(hud_act_slot, G_HUD, G_ESP)
    end)
    mod:RemoveCallback(post, observe)
    T("nested HUD draws keep independent snapshots", #order == 2 and order[1] == 30 and order[2] == 15)
    local function unmatched() sim_hook(hud_act_slot, G_HUD, G_ESP) end
    local vecs = counts.vec_at + counts.vec_new
    local bytes = alloc_bytes_warmed(unmatched, unmatched)
    T("unmatched HUD draws reuse snapshots without allocating vectors or tables",
      vecs == counts.vec_at + counts.vec_new and bytes == 0, bytes)
  end

  do
    local pre, post = M.MC_PRE_APPLY_TEARFLAG_EFFECTS, M.MC_POST_APPLY_TEARFLAG_EFFECTS
    local tear = slot_of("Entity_Tear::ApplyTearFlagEffects")
    local charm = slot_of("Entity::AddCharmed")
    local status = M.MC_POST_STATUS_EFFECT_APPLY
    local ignored, in_body, probes, pre_hits, post_hits, status_hits, correct
    counts.ignores = function(self, ref)
      probes = probes + 1
      correct = correct and not in_body and self == G_NPC_A and ref == 0x450000
      return ignored and 0x101 or 0x100  -- only AL controls eligibility
    end
    local function flip()
      status_hits = status_hits + 1
      ignored = not ignored
    end
    local function before() pre_hits = pre_hits + 1 end
    local function after(_, npc, pos, flags, source, damage)
      post_hits = post_hits + 1
      correct = correct and npc.__ptr == G_NPC_A and source.__ptr == G_NPC_B
        and pos.X == 4 and pos.Y == 5 and flags.l == 3 and damage == 3.5
    end
    mod:AddCallback(status, flip, StatusEffect.CHARMED)
    mod:AddCallback(post, after, 11)
    for _, with_pre in ipairs({ false, true }) do
      if with_pre then mod:AddCallback(pre, before, 11) end
      for _, blocked in ipairs({ false, true }) do
        ignored, in_body, probes, pre_hits, post_hits, status_hits, correct = blocked, false, 0, 0, 0, 0, true
        wf32(G_VEC, 4) wf32(G_VEC + 4, 5)
        w32(G_ESP + 4, 3) w32(G_ESP + 8, 0) w32(G_ESP + 12, 0) w32(G_ESP + 16, 0)
        w32(G_ESP + 20, G_NPC_B) wf32(G_ESP + 24, 3.5)
        local _, _, _, path = sim_hook(tear, G_NPC_A, G_ESP, function()
          in_body = true
          w32(G_ESP + 20, G_PLAYER) wf32(G_VEC, 42) wf32(G_ESP + 24, 0)
          w32(G_ESP + 0x104, 0) w32(G_ESP + 0x108, 150)
          sim_hook(charm, G_NPC_A, G_ESP + 0x100)
        end, G_VEC)
        T("tear eligibility precedes nested charm changes, PRE=" .. tostring(with_pre) .. " ignored=" .. tostring(blocked),
          correct and probes == 1 and status_hits == 1 and ignored ~= blocked
            and pre_hits == (with_pre and not blocked and 1 or 0) and post_hits == (blocked and 0 or 1)
            and (path == "post_skipped") == blocked)
      end
    end
    mod:RemoveCallback(pre, before)
    mod:RemoveCallback(post, after)
    mod:RemoveCallback(status, flip)
    counts.ignores = nil
  end

  -- R44-A7: NaN param and sparse callback list in wants() and sync_slot
  do
  local nan_cb = function() end
  mod:AddCallback(M.MC_PRE_SFX_PLAY, nan_cb, 0 / 0)
  mod:AddCallback(M.MC_PRE_FAMILIAR_UPDATE, nan_cb, 0 / 0)
  local ok_nan_w, nan_nil = pcall(wants_fn, M.MC_PRE_SFX_PLAY, nil)
  local ok_nan_5, nan_5 = pcall(wants_fn, M.MC_PRE_SFX_PLAY, 5)
  local ok_nan_n, nan_n = pcall(wants_fn, M.MC_PRE_SFX_PLAY, 0 / 0)
  local ok_nan_sync = pcall(_UnloadMod, mod2)
  mod:RemoveCallback(M.MC_PRE_SFX_PLAY, nan_cb)
  mod:RemoveCallback(M.MC_PRE_FAMILIAR_UPDATE, nan_cb)
  T("NaN Param does not throw in wants() or sync_slot and matches nil only",
    ok_nan_w and nan_nil == true and ok_nan_5 and nan_5 == false and ok_nan_n and nan_n == false and ok_nan_sync)

  local sp_cb = function() end
  mod:AddCallback(M.MC_PRE_SFX_PLAY, sp_cb, 1)
  local sp_list = Isaac.GetCallbacks(M.MC_PRE_SFX_PLAY)
  local orig_sp1 = sp_list[1]
  rawset(sp_list, 1, nil)
  rawset(sp_list, 2, { Mod = mod, Function = sp_cb, Priority = 0, Param = 9 })
  _UnloadMod(mod2)
  local ok_sp_empty, sp_empty = pcall(wants_fn, M.MC_PRE_SFX_PLAY, 9)
  rawset(sp_list, 1, orig_sp1)
  rawset(sp_list, 2, nil)
  rawset(sp_list, 3, { Mod = mod, Function = sp_cb, Priority = 0, Param = 9 })
  _UnloadMod(mod2)
  local ok_sp_hole, sp_after_hole = pcall(wants_fn, M.MC_PRE_SFX_PLAY, 9)
  local sp_before_hole = wants_fn(M.MC_PRE_SFX_PLAY, 1)
  rawset(sp_list, 3, nil)
  mod:RemoveCallback(M.MC_PRE_SFX_PLAY, sp_cb)
  T("sparse callback list stops at first nil hole in wants() and sync_slot",
    ok_sp_empty and sp_empty == false and ok_sp_hole and sp_after_hole == false and sp_before_hole == true)
  end

  -- R44-A8: RenderHead / RenderBody player-type change & Entity_Slot variant change do not drop POST
  do
  local body_slot = slot_of("Entity_Player::RenderBody")
  local rh_post_hits, rb_post_hits = 0, 0
  local rh_post = function(_, _, _) rh_post_hits = rh_post_hits + 1 end
  local rb_post = function(_, _, _) rb_post_hits = rb_post_hits + 1 end
  mod:AddCallback(M.MC_POST_RENDER_PLAYER_HEAD, rh_post, 5)
  mod:AddCallback(M.MC_POST_RENDER_PLAYER_BODY, rb_post, 5)
  p0._type = 0
  w32(G_ESP + 4, G_VEC) wf32(G_VEC, 1) wf32(G_VEC + 4, 2)
  sim_hook(head_slot, G_PLAYER, G_ESP, function() p0._type = 5 end)
  p0._type = 0
  sim_hook(body_slot, G_PLAYER, G_ESP, function() p0._type = 5 end)
  p0._type = 0
  mod:RemoveCallback(M.MC_POST_RENDER_PLAYER_HEAD, rh_post)
  mod:RemoveCallback(M.MC_POST_RENDER_PLAYER_BODY, rb_post)
  T("RenderHead and RenderBody keep POST state when player type changes during call",
    rh_post_hits == 1 and rb_post_hits == 1, rh_post_hits .. "," .. rb_post_hits)

  local sr_post_hits, sc_post_hits = 0, 0
  local sr_post = function() sr_post_hits = sr_post_hits + 1 end
  local sc_post = function() sc_post_hits = sc_post_hits + 1 end
  mod:AddCallback(M.MC_POST_SLOT_RENDER, sr_post, 7)
  mod:AddCallback(M.MC_POST_SLOT_COLLISION, sc_post, 7)
  local slot_ren_all = hooked[eslot_ren].filter and hooked[eslot_ren].filter.all == true
  local slot_col_all = hooked[eslot_col].filter and hooked[eslot_col].filter.all == true
  T("Entity_Slot Render and HandleCollision native filters set match_all when any POST listener exists",
    slot_ren_all and slot_col_all, tostring(slot_ren_all) .. "," .. tostring(slot_col_all))
  w32(G_SLOT + 0x2c, 1)
  w32(G_ESP + 4, G_VEC)
  sim_hook(eslot_ren, G_SLOT, G_ESP, function() w32(G_SLOT + 0x2c, 7) end)
  w32(G_SLOT + 0x2c, 1)
  w32(G_ESP + 4, G_PLAYER) w8(G_ESP + 8, 0)
  sim_hook(eslot_col, G_SLOT, G_ESP, function() w32(G_SLOT + 0x2c, 7) end)
  mod:RemoveCallback(M.MC_POST_SLOT_RENDER, sr_post)
  mod:RemoveCallback(M.MC_POST_SLOT_COLLISION, sc_post)
  T("Entity_Slot Render and HandleCollision keep POST state when slot variant changes during call",
    sr_post_hits == 1 and sc_post_hits == 1, sr_post_hits .. "," .. sc_post_hits)
  end

  -- R44-T2: guest-body POST registration works on AddHearts, RenderHead, TriggerRoomClear, TryOpenChest, BombDamage
  do
    local ah_slot = slot_of("Entity_Player::AddHearts")
    local rc_slot = slot_of("Entity_Player::TriggerRoomClear")
    local oc_slot = slot_of("Entity_Pickup::TryOpenChest")
    local bd_slot = slot_of("Game::BombDamage")
    local dummy_pre = function() end

    -- AddHearts: PRE registered for a different kind (SOUL), guest body registers POST for RED
    local ah_got
    local ah_post = function(_, _, amt) ah_got = amt end
    mod:AddCallback(M.MC_PRE_PLAYER_ADD_HEARTS, dummy_pre, AddHealthType.SOUL)
    w32(G_ESP + 4, 2) w8(G_ESP + 8, 0)
    sim_hook(ah_slot, G_PLAYER, G_ESP, function() mod:AddCallback(M.MC_POST_PLAYER_ADD_HEARTS, ah_post, AddHealthType.RED) end)
    mod:RemoveCallback(M.MC_PRE_PLAYER_ADD_HEARTS, dummy_pre)
    mod:RemoveCallback(M.MC_POST_PLAYER_ADD_HEARTS, ah_post)

    -- RenderHead: PRE registered for type 99, guest body registers POST for type 0
    local rh_got
    local rh_post = function(_, _, pos) rh_got = pos end
    mod:AddCallback(M.MC_PRE_RENDER_PLAYER_HEAD, dummy_pre, 99)
    p0._type = 0
    w32(G_ESP + 4, G_VEC) wf32(G_VEC, 7) wf32(G_VEC + 4, 8)
    sim_hook(head_slot, G_PLAYER, G_ESP, function() mod:AddCallback(M.MC_POST_RENDER_PLAYER_HEAD, rh_post, 0) end)
    mod:RemoveCallback(M.MC_PRE_RENDER_PLAYER_HEAD, dummy_pre)
    mod:RemoveCallback(M.MC_POST_RENDER_PLAYER_HEAD, rh_post)

    -- TriggerRoomClear: PRE registered for variant 99, guest body registers POST for variant 0
    local rc_hits = 0
    local rc_post = function() rc_hits = rc_hits + 1 end
    mod:AddCallback(M.MC_PRE_PLAYER_TRIGGER_ROOM_CLEAR, dummy_pre, 99)
    sim_hook(rc_slot, G_PLAYER, G_ESP, function() mod:AddCallback(M.MC_POST_PLAYER_TRIGGER_ROOM_CLEAR, rc_post, 0) end)
    mod:RemoveCallback(M.MC_PRE_PLAYER_TRIGGER_ROOM_CLEAR, dummy_pre)
    mod:RemoveCallback(M.MC_POST_PLAYER_TRIGGER_ROOM_CLEAR, rc_post)

    -- TryOpenChest: PRE registered for variant 99, guest body registers POST for variant 10
    local oc_hits = 0
    local oc_post = function() oc_hits = oc_hits + 1 end
    w32(G_PICKUP + 0x2c, 10) w32(G_ESP + 4, G_PLAYER)
    mod:AddCallback(M.MC_PRE_OPEN_CHEST, dummy_pre, 99)
    sim_hook(oc_slot, G_PICKUP, G_ESP, function() mod:AddCallback(M.MC_POST_OPEN_CHEST, oc_post, 10) end)
    mod:RemoveCallback(M.MC_PRE_OPEN_CHEST, dummy_pre)
    mod:RemoveCallback(M.MC_POST_OPEN_CHEST, oc_post)

    -- BombDamage: PRE registered for source type 99, guest body registers POST for nil source
    local bd_got
    local bd_post = function(_, pos, dmg) bd_got = { pos, dmg } end
    w32(G_ESP + 4, G_VEC) wf32(G_VEC, 3) wf32(G_VEC + 4, 4)
    wf32(G_ESP + 8, 55) wf32(G_ESP + 12, 40) w8(G_ESP + 16, 1) w32(G_ESP + 20, 0)
    w32(G_ESP + 24, 0) w32(G_ESP + 28, 0) w32(G_ESP + 32, 0) w32(G_ESP + 36, 0)
    w32(G_ESP + 40, 0) w32(G_ESP + 44, 0) w8(G_ESP + 48, 0)
    mod:AddCallback(M.MC_PRE_BOMB_DAMAGE, dummy_pre, 99)
    sim_hook(bd_slot, G_GAME, G_ESP, function() mod:AddCallback(M.MC_POST_BOMB_DAMAGE, bd_post) end)
    mod:RemoveCallback(M.MC_PRE_BOMB_DAMAGE, dummy_pre)
    mod:RemoveCallback(M.MC_POST_BOMB_DAMAGE, bd_post)

    T("guest-body POST registration works on AddHearts, RenderHead, TriggerRoomClear, TryOpenChest, BombDamage",
      ah_got == 2 and rh_got ~= nil and rh_got.X == 7 and rh_got.Y == 8
        and rc_hits == 1 and oc_hits == 1 and bd_got ~= nil and bd_got[1].X == 3 and bd_got[2] == 55,
      string.format("ah=%s rh=%s rc=%d oc=%d bd=%s", tostring(ah_got), tostring(rh_got and rh_got.X),
        rc_hits, oc_hits, tostring(bd_got and bd_got[2])))
  end
end

------------------------------------------------------------------------------
-- 3. rgon.lua: PlayerManager zero-table queries & hot hooks (SfxPlay, PickupMorph, AddCollectible)
------------------------------------------------------------------------------
do
  pm_order = {}
  local own_c = PlayerManager.FirstCollectibleOwner(2)
  T("PlayerManager.FirstCollectibleOwner returns p1 and scans 0..n-1",
    own_c == p1 and table.concat(pm_order, ",") == "0,1", table.concat(pm_order, ","))
  local p1_has_calls = 0
  local orig_p1_has = p1.HasCollectible
  p1.HasCollectible = function(self, id, r) p1_has_calls = p1_has_calls + 1 return orig_p1_has(self, id, r) end
  pm_order = {}
  local has_c = PlayerManager.AnyoneHasCollectible(1)
  p1.HasCollectible = orig_p1_has
  T("PlayerManager.AnyoneHasCollectible short-circuits at p0",
    has_c == true and p1_has_calls == 0 and table.concat(pm_order, ",") == "0,1",
    string.format("p1_calls=%d order=%s", p1_has_calls, table.concat(pm_order, ",")))
  T("PlayerManager.AnyoneHasTrinket / FirstTrinketOwner / GetNumCollectibles / GetTotalTrinketMultiplier",
    PlayerManager.AnyoneHasTrinket(39) == true and PlayerManager.FirstTrinketOwner(39) == p1
      and PlayerManager.GetNumCollectibles(2) == 3 and PlayerManager.GetTotalTrinketMultiplier(39) == 2)
  T("PlayerManager.FirstPlayerByType / AnyoneIsPlayerType / AnyPlayerTypeHasBirthright",
    PlayerManager.FirstPlayerByType(1) == p1 and PlayerManager.AnyoneIsPlayerType(1) == true
      and PlayerManager.AnyPlayerTypeHasBirthright(1) == true and PlayerManager.AnyPlayerTypeHasBirthright(0) == false)

  -- IsCoopPlay with same controller, child player with different controller, and true 2nd controller
  p1.ControllerIndex = 0
  local same_ctrl = PlayerManager.IsCoopPlay()
  p1.ControllerIndex = 1
  p1.Parent = p0
  local child_diff = PlayerManager.IsCoopPlay()
  p1.Parent = nil
  local true_coop = PlayerManager.IsCoopPlay()
  T("PlayerManager.IsCoopPlay matches distinct top-level ControllerIndex only",
    same_ctrl == false and child_diff == false and true_coop == true,
    string.format("same=%s child=%s coop=%s", tostring(same_ctrl), tostring(child_diff), tostring(true_coop)))

  -- GetPlayers still returns a fresh table each call
  local pl_a, pl_b = PlayerManager.GetPlayers(), PlayerManager.GetPlayers()
  pl_a[1] = nil
  T("PlayerManager.GetPlayers returns a fresh table each call", pl_a ~= pl_b and pl_b[1] == p0 and #pl_b == 2)

  -- Internal queries allocate 0 bytes
  local b_any = alloc_bytes_warmed(PlayerManager.AnyoneHasCollectible, function() PlayerManager.AnyoneHasCollectible(999) end, 999)
  local b_num = alloc_bytes_warmed(PlayerManager.GetNumCollectibles, function() PlayerManager.GetNumCollectibles(2) end, 2)
  local b_coop = alloc_bytes_warmed(PlayerManager.IsCoopPlay, function() PlayerManager.IsCoopPlay() end)
  T("PlayerManager internal queries allocate 0 bytes",
    b_any == 0 and b_num == 0 and b_coop == 0,
    string.format("any=%.1f num=%.1f coop=%.1f", b_any, b_num, b_coop))

  -- rgon.lua hot hooks: SfxPlay (9), PickupMorph (2), AddCollectible (0)
  -- Reusable per-depth slot pools: zero table allocation in steady state, integer token,
  -- AND preserve exact pre-call args when a POST listener is registered during the guest body!
  local M = ModCallbacks
  local sfx_pre_only = function() end
  mod:AddCallback(M.MC_PRE_SFX_PLAY, sfx_pre_only, 5)
  w32(G_ESP + 4, 5) wf32(G_ESP + 8, 1.0) w32(G_ESP + 12, 0) w8(G_ESP + 16, 0) wf32(G_ESP + 20, 1.0) wf32(G_ESP + 24, 0.0)
  local ret_sfx_no_post = hooked[9].before(0, G_ESP, 0)
  local sfx_late_got
  local record_sfx = true
  local sfx_late_post = function(_, id, vol) if record_sfx then sfx_late_got = { id, vol } end end
  mod:AddCallback(M.MC_POST_SFX_PLAY, sfx_late_post, 5) -- registered during simulated guest body!
  hooked[9].after(0, G_ESP, 0, ret_sfx_no_post)
  record_sfx = false
  local sfx_bytes = alloc_bytes_warmed(function()
    local tk = hooked[9].before(0, G_ESP, 0)
    hooked[9].after(0, G_ESP, 0, tk)
  end, function()
    local tk = hooked[9].before(0, G_ESP, 0)
    hooked[9].after(0, G_ESP, 0, tk)
  end)
  mod:RemoveCallback(M.MC_PRE_SFX_PLAY, sfx_pre_only)
  mod:RemoveCallback(M.MC_POST_SFX_PLAY, sfx_late_post)
  local sfx_post_got
  local sfx_remap = function(_, id) return { 9, 0.5, 0, false, 1.0, 0.0 } end
  local sfx_post_cb = function(_, id, vol) sfx_post_got = { id, vol } end
  mod:AddCallback(M.MC_PRE_SFX_PLAY, sfx_remap, 5)
  mod:AddCallback(M.MC_POST_SFX_PLAY, sfx_post_cb, 9)
  local ret_sfx_post = hooked[9].before(0, G_ESP, 0)
  hooked[9].after(0, G_ESP, 0, ret_sfx_post)
  T("SfxPlay uses reusable token pool (0-byte steady state), keeps guest-body POST & PRE remap",
    type(ret_sfx_no_post) == "number" and sfx_late_got and sfx_late_got[1] == 5 and sfx_bytes == 0
      and type(ret_sfx_post) == "number" and sfx_post_got and sfx_post_got[1] == 9,
    string.format("tok=%s late=%s bytes=%.1f remap=%s", type(ret_sfx_no_post),
      tostring(sfx_late_got and sfx_late_got[1]), sfx_bytes, tostring(sfx_post_got and sfx_post_got[1])))
  mod:RemoveCallback(M.MC_PRE_SFX_PLAY, sfx_remap)
  mod:RemoveCallback(M.MC_POST_SFX_PLAY, sfx_post_cb)

  local morph_pre = function()
    -- Mutate pickup variant and set signed SubType = -1 during PRE (captured immediately before super!)
    w32(G_PICKUP + 0x2c, 42)
    w32(G_PICKUP + 0x30, 0xffffffff)
  end
  mod:AddCallback(M.MC_PRE_PICKUP_MORPH, morph_pre)
  w32(G_PICKUP + 0x28, 5) w32(G_PICKUP + 0x2c, 20) w32(G_PICKUP + 0x30, 3)
  w32(G_ESP + 4, 5) w32(G_ESP + 8, 10) w32(G_ESP + 12, 1) w8(G_ESP + 16, 1) w8(G_ESP + 20, 0) w8(G_ESP + 24, 0)
  local ret_morph = hooked[2].before(G_PICKUP, G_ESP, 0)
  -- Guest body changes pickup fields AND registers POST listener!
  w32(G_PICKUP + 0x28, 99) w32(G_PICKUP + 0x2c, 99) w32(G_PICKUP + 0x30, 99)
  local morph_late_got
  local morph_late_post = function(_, _, ot, ov, os) morph_late_got = { ot, ov, os } end
  mod:AddCallback(M.MC_POST_PICKUP_MORPH, morph_late_post)
  hooked[2].after(G_PICKUP, G_ESP, 0, ret_morph)
  T("PickupMorph captures post-PRE signed fields (SubType=-1, Variant=42) for guest-body POST",
    type(ret_morph) == "number" and morph_late_got and morph_late_got[1] == 5
      and morph_late_got[2] == 42 and morph_late_got[3] == -1,
    morph_late_got and table.concat(morph_late_got, ",") or "nil")
  mod:RemoveCallback(M.MC_PRE_PICKUP_MORPH, morph_pre)
  mod:RemoveCallback(M.MC_POST_PICKUP_MORPH, morph_late_post)

  -- Malformed SfxPlay PRE return must raise error WITHOUT leaking pool depth or stranding disarm
  local sfx_bad_pre = function() return { "not_a_number", 1, 0, false, 1, 0 } end
  mod:AddCallback(M.MC_PRE_SFX_PLAY, sfx_bad_pre, 5)
  w32(G_ESP + 4, 5) wf32(G_ESP + 8, 1.0) w32(G_ESP + 12, 0) w8(G_ESP + 16, 0) wf32(G_ESP + 20, 1.0) wf32(G_ESP + 24, 0.0)
  local ok_bad_sfx = pcall(hooked[9].before, 0, G_ESP, 0)
  mod:RemoveCallback(M.MC_PRE_SFX_PLAY, sfx_bad_pre)
  local sfx_disarmed = hooked[9].before == nil and hooked[9].after == nil
  T("malformed SfxPlay PRE return errors without leaking pool depth or stranding disarm",
    not ok_bad_sfx and sfx_disarmed, string.format("ok=%s disarmed=%s", tostring(ok_bad_sfx), tostring(sfx_disarmed)))

  local ac_pre = function() end
  mod:AddCallback(M.MC_PRE_ADD_COLLECTIBLE, ac_pre, 1)
  w32(G_ESP + 4, 2) w32(G_ESP + 8, 4) w8(G_ESP + 12, 1) w32(G_ESP + 16, 0) w32(G_ESP + 20, 0)
  counts.obj = 0
  local ret_ac_skip = hooked[0].before(G_PLAYER, G_ESP, 0)
  local obj_before_guest_post = counts.obj
  -- Guest body registers POST listener for item 2!
  local ac_late_got
  local ac_late_post = function(_, item, charge) ac_late_got = { item, charge } end
  mod:AddCallback(M.MC_POST_ADD_COLLECTIBLE, ac_late_post, 2)
  hooked[0].after(G_PLAYER, G_ESP, 0, ret_ac_skip)
  T("AddCollectible skips wrapping player before guest body, still fires guest-body POST with exact args",
    type(ret_ac_skip) == "number" and obj_before_guest_post == 0 and ac_late_got and ac_late_got[1] == 2 and ac_late_got[2] == 4,
    string.format("obj=%d got=%s", obj_before_guest_post, tostring(ac_late_got and ac_late_got[1])))
  mod:RemoveCallback(M.MC_PRE_ADD_COLLECTIBLE, ac_pre)
  mod:RemoveCallback(M.MC_POST_ADD_COLLECTIBLE, ac_late_post)

  -- Verify AddCollectible keeps updated item when PRE remaps into POST
  local ac_post_got
  local ac_remap = function() return 3 end
  local ac_post = function(_, item) ac_post_got = item end
  mod:AddCallback(M.MC_PRE_ADD_COLLECTIBLE, ac_remap, 1)
  mod:AddCallback(M.MC_POST_ADD_COLLECTIBLE, ac_post, 3)
  w32(G_ESP + 4, 1) w32(G_ESP + 8, 0) w8(G_ESP + 12, 1) w32(G_ESP + 16, 0) w32(G_ESP + 20, 0)
  local ret_ac_post = hooked[0].before(G_PLAYER, G_ESP, 0)
  hooked[0].after(G_PLAYER, G_ESP, 0, ret_ac_post)
  T("AddCollectible passes remapped item to POST",
    type(ret_ac_post) == "number" and ac_post_got == 3, tostring(ac_post_got))
  mod:RemoveCallback(M.MC_PRE_ADD_COLLECTIBLE, ac_remap)
  mod:RemoveCallback(M.MC_POST_ADD_COLLECTIBLE, ac_post)

  -- Verify AddCollectible PRE removing itself and cancelling with false pops & disarms cleanly
  local ac_self_cancel
  ac_self_cancel = function() mod:RemoveCallback(M.MC_PRE_ADD_COLLECTIBLE, ac_self_cancel) return false end
  mod:AddCallback(M.MC_PRE_ADD_COLLECTIBLE, ac_self_cancel, 1)
  w32(G_ESP + 4, 1)
  local ac_skip, ac_eax, ac_retn = hooked[0].before(G_PLAYER, G_ESP, 0)
  T("AddCollectible self-removing cancel returns skip and disarms cleanly",
    ac_skip == true and ac_eax == 0 and ac_retn == 0x18 and hooked[0].before == nil)

  -- R44-A10: PlayerManager preserves HEAD snapshot semantics (mid-loop removal sum == 4)
  -- AND survives nil entries without crashing.
  p0._num_items[2] = 1
  local orig_get_num = p0.GetCollectibleNum
  p0.GetCollectibleNum = function(self, id)
    if id == 2 then pm_num = 1 end -- simulate CustomHealthAPI removing p1 mid-loop
    return orig_get_num(self, id)
  end
  pm_num = 2
  local snap_sum = PlayerManager.GetNumCollectibles(2)
  p0.GetCollectibleNum = orig_get_num
  p0._num_items[2] = nil
  pm_num = 2
  T("PlayerManager.GetNumCollectibles preserves exact snapshot sum (4) on mid-loop removal",
    snap_sum == 4, snap_sum)

  local orig_get_player = game_obj.GetPlayer
  game_obj.GetPlayer = function(_, i)
    if i == 0 then
      pm_num = 1
      return nil
    end
    return player_objs[i]
  end
  pm_num = 2
  local ok_pm_rem = pcall(function()
    assert(PlayerManager.FirstCollectibleOwner(2) == nil)
    pm_num = 2 assert(PlayerManager.AnyoneHasCollectible(2) == false)
    pm_num = 2 assert(PlayerManager.FirstTrinketOwner(39) == nil)
    pm_num = 2 assert(PlayerManager.AnyoneHasTrinket(39) == false)
    pm_num = 2 assert(PlayerManager.GetNumCollectibles(2) == 0)
    pm_num = 2 assert(PlayerManager.GetTotalTrinketMultiplier(39) == 0)
    pm_num = 2 assert(PlayerManager.FirstPlayerByType(1) == nil)
    pm_num = 2 assert(PlayerManager.AnyPlayerTypeHasBirthright(1) == false)
    pm_num = 2 assert(PlayerManager.IsCoopPlay() == false)
  end)
  game_obj.GetPlayer = orig_get_player
  pm_num = 2
  T("PlayerManager queries survive mid-loop player removal without nil dereference", ok_pm_rem == true)

  -- Reentrant + throwing PlayerManager query leaves snap_buf intact and resets snap_busy for 0-byte steady state
  local orig_p0_has = p0.HasCollectible
  local inner_sum
  p0.HasCollectible = function(self, id, r)
    if id == 2 and inner_sum == nil then inner_sum = PlayerManager.GetNumCollectibles(2) end
    if id == 777 then error("pm boom") end
    return orig_p0_has(self, id, r)
  end
  local re_owner = PlayerManager.FirstCollectibleOwner(2)
  local ok_throw = pcall(PlayerManager.AnyoneHasCollectible, 777)
  p0.HasCollectible = orig_p0_has
  local b_after_err = alloc_bytes_warmed(PlayerManager.AnyoneHasCollectible, function() PlayerManager.AnyoneHasCollectible(999) end, 999)
  T("PlayerManager reentrant and throwing queries preserve outer snapshot and restore 0-byte scratch reuse",
    re_owner == p1 and inner_sum == 3 and not ok_throw and b_after_err == 0,
    string.format("owner=%s inner=%s ok=%s bytes=%.1f", tostring(re_owner == p1), tostring(inner_sum), tostring(ok_throw), b_after_err))
end

------------------------------------------------------------------------------
-- 4. api_innate.lua: zero-wisp early exit & lazy expiration ordering
------------------------------------------------------------------------------
do
  local M = ModCallbacks
  local ep_cls = getmetatable(EntityPlayer).__class
  setmetatable(p0, { __index = ep_cls })
  setmetatable(p1, { __index = ep_cls })
  -- Ensure zero wisps initially: MC_FAMILIAR_UPDATE & MC_ENTITY_TAKE_DMG must not call GetPtrHash
  counts.get_ptr_hash = 0
  local fake_fam = { Type = EntityType.ENTITY_FAMILIAR, Variant = 237, Visible = true }
  Isaac.RunCallbackWithParam(M.MC_FAMILIAR_UPDATE, 237, fake_fam)
  Isaac.RunCallbackWithParam(M.MC_ENTITY_TAKE_DMG, 3, fake_fam)
  T("api_innate exits early before GetPtrHash when n_wisps == 0",
    counts.get_ptr_hash == 0, "GetPtrHash calls=" .. counts.get_ptr_hash)

  -- Timed expiration ordering & zero allocation on non-expiring frame
  local exp_log = {}
  mod:AddCallback(M.MC_POST_REMOVE_INNATE_COLLECTIBLE, function(_, pl, id, key, amt, expired)
    exp_log[#exp_log + 1] = "c:" .. key .. ":" .. id .. ":" .. amt .. ":" .. tostring(expired)
  end)
  mod:AddCallback(M.MC_POST_REMOVE_INNATE_TRINKET, function(_, pl, id, key, amt, expired)
    exp_log[#exp_log + 1] = "t:" .. key .. ":" .. id .. ":" .. amt .. ":" .. tostring(expired)
  end)
  pm_num = 1
  p0:AddInnateCollectible(1, 1, "G1", 2)
  p0:AddInnateCollectible(2, 2, "G1", 2)
  p0:AddInnateTrinket(39, 1, "G1", 2)

  -- Frame 1: nothing expires yet (2 -> 1); no removal callbacks, lazy expired stays nil
  local bytes_noexp = alloc_bytes_warmed(Isaac.RunCallbackWithParam, function()
    -- Warm up CallInfo without touching timers (different player with no record)
    Isaac.RunCallbackWithParam(M.MC_POST_PEFFECT_UPDATE, 0, p1)
  end, M.MC_POST_PEFFECT_UPDATE, 0, p0)
  T("api_innate MC_POST_PEFFECT_UPDATE fires nothing and allocates 0 bytes when no entry expires",
    #exp_log == 0 and bytes_noexp == 0, string.format("log=%d bytes=%.1f", #exp_log, bytes_noexp))

  -- While wisps are live, MC_FAMILIAR_UPDATE hides the wisp and MC_ENTITY_TAKE_DMG returns false
  local live_fam = { __ptr = G_WISP, Type = EntityType.ENTITY_FAMILIAR, Variant = 237, Visible = true }
  local other_fam = { __ptr = G_WISP + 0x100, Type = EntityType.ENTITY_FAMILIAR, Variant = 237, Visible = true }
  Isaac.RunCallbackWithParam(M.MC_FAMILIAR_UPDATE, 237, live_fam)
  Isaac.RunCallbackWithParam(M.MC_FAMILIAR_UPDATE, 237, other_fam)
  local dmg_live = Isaac.RunCallbackWithParam(M.MC_ENTITY_TAKE_DMG, 3, live_fam)
  local dmg_other = Isaac.RunCallbackWithParam(M.MC_ENTITY_TAKE_DMG, 3, other_fam)
  T("api_innate protects and hides live wisps only",
    live_fam.Visible == false and other_fam.Visible == true and dmg_live == false and dmg_other == nil)

  -- Frame 2: all 3 expire (collectibles oldest-first in G1, then trinket in G1)
  Isaac.RunCallbackWithParam(M.MC_POST_PEFFECT_UPDATE, 0, p0)
  T("api_innate expires entries in exact order with expired=true and clears groups",
    table.concat(exp_log, ",") == "c:G1:1:1:true,c:G1:2:2:true,t:G1:39:1:true"
      and p0:GetInnateCollectibleCount(1, "G1") == 0
      and p0:GetInnateCollectibleCount(2, "G1") == 0
      and p0:GetInnateTrinketCount(39, "G1") == 0,
    table.concat(exp_log, ","))

  -- After wisp removal, n_wisps is back to 0 so GetPtrHash is skipped again
  counts.get_ptr_hash = 0
  Isaac.RunCallbackWithParam(M.MC_FAMILIAR_UPDATE, 237, fake_fam)
  Isaac.RunCallbackWithParam(M.MC_ENTITY_TAKE_DMG, 3, fake_fam)
  T("api_innate returns to zero-wisp early exit after wisps expire",
    counts.get_ptr_hash == 0, "GetPtrHash calls=" .. counts.get_ptr_hash)
end

print("RGON END " .. checks .. " " .. failed)
if failed > 0 then os.exit(1) end
