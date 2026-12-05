-- api_objects.lua -- fields of the game's entities that REPENTOGON hands to Lua.
--
-- Where an offset comes from. The base Entity (0x000..0x410) has not moved
-- between the game version REPENTOGON describes and this one: every field the
-- game itself exposes (tools/prop_offsets.py reads the offset out of its
-- getter) sits where REPENTOGON has the field of the same name
-- (tools/struct_deltas.py: Variant 0x2c, Visible 0x171, EntityCollisionClass
-- 0x188, PositionOffset 0x34c, CollisionDamage 0x388, Parent 0x3bc ...
-- SpawnerEntity 0x3c8), and every derived class still starts at 0x410. The
-- status countdowns are checked one by one against this build's own
-- Entity::Add* functions: each writes its countdown at the offset used here
-- (AddFreeze 0x218, AddPoison 0x21c, AddSlowing 0x220, AddCharmed 0x224,
-- AddConfusion 0x228, AddMidasFreeze 0x22c, AddFear 0x230, AddBurn 0x234,
-- AddShrink 0x23c) and all of them test the boss cooldown at 0x238; so do the
-- ones REPENTOGON adds (AddBleeding 0x2e8, AddBaited 0x2f4, AddKnockback 0x2f8
-- and its direction 0x308, AddWeakness 0x2fc, AddIce 0x300, AddBrimstoneMark
-- 0x304), and Entity::TakeDamage reads the two damage cooldowns at 0x210 and
-- 0x214.
-- Lying between two checked fields is NOT taken as evidence: REPENTOGON's own
-- table has the poison and burn damage at offsets this build does not use
-- (below). A field is here because this build's code or a test says so.

local T = ...
local B, R, method, static, wrap, this = T.B, T.R, T.method, T.static, T.wrap, T.this
local ptr, r8, r16, r32, ri32, rf32, w8, w16, w32, wf32, call, log = B.ptr, B.r8, B.r16, B.r32, B.ri32, B.rf32, B.w8, B.w16, B.w32, B.wf32, B.call, B.log
local type, rawget, rawset, getmetatable, setmetatable, pairs, ipairs, tostring = type, rawget, rawset, getmetatable, setmetatable, pairs, ipairs, tostring
local mathtype = math.type

local function int_arg(v, n, what)
  if mathtype(v) == "float" and v == math.floor(v) then v = math.tointeger(v) end
  if mathtype(v) ~= "integer" then error("bad argument #" .. n .. " to '" .. what .. "' (integer expected, got " .. type(v) .. ")", 3) end
  return v
end
local function num_arg(v, n, what)
  if type(v) ~= "number" then error("bad argument #" .. n .. " to '" .. what .. "' (number expected, got " .. type(v) .. ")", 3) end
  return v
end
local function bool_arg(v, n, what)
  if type(v) ~= "boolean" then error("bad argument #" .. n .. " to '" .. what .. "' (boolean expected, got " .. type(v) .. ")", 3) end
  return v
end

-- accessors by kind, for a class: field(cls, "GetX", "SetX", offset, kind)
local READ = {
  i32 = function(a) return ri32(a) end,
  u32 = function(a) return r32(a) end,
  f32 = function(a) return rf32(a) end,
  bool = function(a) return r8(a) ~= 0 end,
  i16 = function(a) local v = r16(a) if v >= 0x8000 then v = v - 0x10000 end return v end,
  u16 = function(a) return r16(a) end,
}
local WRITE = {
  i32 = function(a, v, what) w32(a, int_arg(v, 1, what) & 0xffffffff) end,
  u32 = function(a, v, what) w32(a, int_arg(v, 1, what) & 0xffffffff) end,
  f32 = function(a, v, what) wf32(a, num_arg(v, 1, what)) end,
  bool = function(a, v, what) w8(a, bool_arg(v, 1, what) and 1 or 0) end,
  i16 = function(a, v, what) w16(a, int_arg(v, 1, what) & 0xffff) end,
  u16 = function(a, v, what) w16(a, int_arg(v, 1, what) & 0xffff) end,
}
local function field(cls, get, set, offset, kind)
  local rd, wr = READ[kind], WRITE[kind]
  if get then method(cls, get, function(self) return rd(this(self, get) + offset) end) end
  if set then method(cls, set, function(self, v) wr(this(self, set) + offset, v, set) end) end
end
T.field = field

------------------------------------------------------------------------------
-- Entity
------------------------------------------------------------------------------
field("Entity", "GetShadowSize", "SetShadowSize", 0x15c, "f32")
field("Entity", nil, "SetDead", 0x173, "bool")
field("Entity", "GetFireDamageCooldown", "SetFireDamageCooldown", 0x210, "i32")
field("Entity", "GetDamageCountdown", "SetDamageCountdown", 0x214, "i32")
field("Entity", "GetFreezeCountdown", "SetFreezeCountdown", 0x218, "i32")
field("Entity", "GetPoisonCountdown", "SetPoisonCountdown", 0x21c, "i32")
field("Entity", "GetSlowingCountdown", "SetSlowingCountdown", 0x220, "i32")
field("Entity", "GetCharmedCountdown", "SetCharmedCountdown", 0x224, "i32")
field("Entity", "GetConfusionCountdown", "SetConfusionCountdown", 0x228, "i32")
field("Entity", "GetMidasFreezeCountdown", "SetMidasFreezeCountdown", 0x22c, "i32")
field("Entity", "GetFearCountdown", "SetFearCountdown", 0x230, "i32")
field("Entity", "GetBurnCountdown", "SetBurnCountdown", 0x234, "i32")
field("Entity", "GetBossStatusEffectCooldown", "SetBossStatusEffectCooldown", 0x238, "i32")
field("Entity", "GetShrinkCountdown", "SetShrinkCountdown", 0x23c, "i32")
field("Entity", "GetPoisonDamageTimer", "SetPoisonDamageTimer", 0x2e0, "i32")
field("Entity", "GetBurnDamageTimer", "SetBurnDamageTimer", 0x2e4, "i32")
field("Entity", "GetBleedingCountdown", "SetBleedingCountdown", 0x2e8, "i32")
field("Entity", "GetBaitedCountdown", "SetBaitedCountdown", 0x2f4, "i32")
field("Entity", "GetKnockbackCountdown", "SetKnockbackCountdown", 0x2f8, "i32")
field("Entity", "GetWeaknessCountdown", "SetWeaknessCountdown", 0x2fc, "i32")
field("Entity", "GetIceCountdown", "SetIceCountdown", 0x300, "i32")
field("Entity", "GetBrimstoneMarkCountdown", "SetBrimstoneMarkCountdown", 0x304, "i32")
field("Entity", "GetPauseTime", "SetPauseTime", 0x31c, "i32")
field("Entity", "GetSpeedMultiplier", "SetSpeedMultiplier", 0x39c, "f32")
field("Entity", nil, "SetInvincible", 0x3b0, "bool")        -- the game has IsInvincible() itself
-- The damage a poison or a burn deals each time. REPENTOGON has these at 0x278 and
-- 0x27c, which is not where this build keeps them: Entity::AddPoison (0x006ad500) stores
-- its damage argument with `movss [esi+0x320], xmm0` and AddBurn (0x006ae280) at 0x324,
-- and test_layer2.lua reads back what the game's own AddPoison was given.
field("Entity", "GetPoisonDamage", "SetPoisonDamage", 0x320, "f32")
field("Entity", "GetBurnDamage", "SetBurnDamage", 0x324, "f32")

-- Entity:GetMinecart() -> the minecart an entity rides, as an EntityNPC when it is one
method("Entity", "GetMinecart", function(self)
  local e = wrap("Entity", r32(this(self, "GetMinecart") + 0x3d4))
  if not e then return nil end
  return e:ToNPC() or e
end)

------------------------------------------------------------------------------
-- ColorParams, Entity:GetColorParams/SetColorParams, Entity:CopyStatusEffects
------------------------------------------------------------------------------
-- Entity::_colorParams is std::vector<ColorParams> at +0x1ac (+0x1b0 end, +0x1b4 cap),
-- verified against Entity::SetColor (0x006b2fa0) and _Emplace_reallocate (0x006b8160).
-- Each ColorParams record is 0x3c bytes:
--   +0x00 i32 _priority, +0x04 ColorMod (44 bytes), +0x30 i32 _duration1 (Duration),
--   +0x34 i32 _duration2 (Lifespan), +0x38 u8 _fadeout, +0x39 u8 _shared.
do
  local CP_VEC, CP_SIZE, CP_EMPLACE = 0x1ac, 0x3c, 0x006b8160
  local CP, CP_MT = {}, {}
  CP_MT.__index = CP
  CP_MT.__type = "ColorParams"
  CP_MT.__name = "ColorParams"

  local function cp_self(self, what)
    if type(self) ~= "table" or getmetatable(self) ~= CP_MT then
      error("rgon: ColorParams:" .. what .. " called without its object (use ':')", 3)
    end
    return self
  end
  local function color_words(c, n, what)
    local p = type(c) == "userdata" and ptr(c) or 0
    if p == 0 then error("bad argument #" .. n .. " to '" .. what .. "' (Color expected, got " .. type(c) .. ")", 3) end
    local w = {}
    for i = 0, 10 do w[i + 1] = r32(p + i * 4) end
    return w
  end
  local function words_to_color(w)
    local c = Color(1, 1, 1, 1)
    local to = ptr(c)
    for i = 0, 10 do w32(to + i * 4, w[i + 1]) end
    return c
  end

  function CP:GetColor() return words_to_color(cp_self(self, "GetColor")._color) end
  function CP:SetColor(c) cp_self(self, "SetColor")._color = color_words(c, 1, "SetColor") end
  function CP:GetPriority() return cp_self(self, "GetPriority")._priority end
  function CP:SetPriority(v) cp_self(self, "SetPriority")._priority = int_arg(v, 1, "SetPriority") end
  function CP:GetDuration() return cp_self(self, "GetDuration")._duration1 end
  function CP:SetDuration(v) cp_self(self, "SetDuration")._duration1 = int_arg(v, 1, "SetDuration") end
  function CP:GetLifespan() return cp_self(self, "GetLifespan")._duration2 end
  function CP:SetLifespan(v) cp_self(self, "SetLifespan")._duration2 = int_arg(v, 1, "SetLifespan") end
  function CP:GetFadeout() return cp_self(self, "GetFadeout")._fadeout end
  function CP:SetFadeout(v) cp_self(self, "SetFadeout")._fadeout = bool_arg(v, 1, "SetFadeout") end
  function CP:GetShared() return cp_self(self, "GetShared")._shared end
  function CP:SetShared(v) cp_self(self, "SetShared")._shared = bool_arg(v, 1, "SetShared") end

  local function new_cp(color, priority, duration, fadeout, shared)
    local w = color_words(color, 1, "ColorParams")
    priority = int_arg(priority, 2, "ColorParams")
    duration = int_arg(duration, 3, "ColorParams")
    fadeout = bool_arg(fadeout, 4, "ColorParams")
    shared = bool_arg(shared, 5, "ColorParams")
    return setmetatable({
      _priority = priority, _color = w, _duration1 = duration, _duration2 = duration,
      _fadeout = fadeout, _shared = shared,
    }, CP_MT)
  end
  if rawget(_G, "ColorParams") == nil then
    rawset(_G, "ColorParams", setmetatable({}, { __call = function(_, ...) return new_cp(...) end }))
  end
  for k in pairs(CP) do R.Implemented["ColorParams." .. k] = true end

  local function cp_read(at)
    local w = {}
    for i = 0, 10 do w[i + 1] = r32(at + 4 + i * 4) end
    return setmetatable({
      _priority = ri32(at), _color = w,
      _duration1 = ri32(at + 0x30), _duration2 = ri32(at + 0x34),
      _fadeout = r8(at + 0x38) ~= 0, _shared = r8(at + 0x39) ~= 0,
    }, CP_MT)
  end
  local function cp_write(at, cp)
    w32(at, cp._priority & 0xffffffff)
    local w = cp._color
    for i = 0, 10 do w32(at + 4 + i * 4, w[i + 1]) end
    w32(at + 0x30, cp._duration1 & 0xffffffff)
    w32(at + 0x34, cp._duration2 & 0xffffffff)
    w8(at + 0x38, cp._fadeout and 1 or 0)
    w8(at + 0x39, cp._shared and 1 or 0)
    w16(at + 0x3a, 0)
  end
  local cp_scratch
  local function cp_vec(ent, what)
    local vec = ent + CP_VEC
    local first, last, cap = r32(vec), r32(vec + 4), r32(vec + 8)
    if last < first or (last - first) % CP_SIZE ~= 0 or last - first > CP_SIZE * 1024 then
      error("rgon: this entity's color params are not laid out as expected (" .. what .. ")", 3)
    end
    return vec, first, last, cap
  end
  local function cp_push(ent, cp)
    local vec = ent + CP_VEC
    local last, cap = r32(vec + 4), r32(vec + 8)
    if last + CP_SIZE <= cap then
      cp_write(last, cp)
      w32(vec + 4, last + CP_SIZE)
    else
      if not cp_scratch then cp_scratch = B.alloc(CP_SIZE) end
      cp_write(cp_scratch, cp)
      call(CP_EMPLACE, vec, last, cp_scratch)
    end
  end

  method("Entity", "GetColorParams", function(self)
    local _, first, last = cp_vec(this(self, "GetColorParams"), "GetColorParams")
    local out = {}
    for at = first, last - CP_SIZE, CP_SIZE do out[#out + 1] = cp_read(at) end
    return out
  end)

  method("Entity", "SetColorParams", function(self, list)
    local a = this(self, "SetColorParams")
    if type(list) ~= "table" then
      error("bad argument #1 to 'SetColorParams' (table expected, got " .. type(list) .. ")", 2)
    end
    local n = #list
    for i = 1, n do
      local item = list[i]
      if type(item) ~= "table" or getmetatable(item) ~= CP_MT then
        error("bad argument #1 to 'SetColorParams' (entry #" .. i .. " is not a ColorParams)", 2)
      end
    end
    local vec, first = cp_vec(a, "SetColorParams")
    w32(vec + 4, first)
    for i = 1, n do cp_push(a, list[i]) end
  end)

  -- Entity:CopyStatusEffects(target, overwrite = false)
  -- Status flag mask and field list verified against this build's own status-copy
  -- routine at 0x006a8a20 (STATUS_LO = 0x21001fe0, STATUS_HI = 0x015d8000).
  local STATUS_LO, STATUS_HI = 0x21001fe0, 0x015d8000
  local NOT_STATUS_LO, NOT_STATUS_HI = (~STATUS_LO) & 0xffffffff, (~STATUS_HI) & 0xffffffff
  local COUNTDOWNS = {
    0x218, 0x21c, 0x220, 0x224, 0x228, 0x22c, 0x230, 0x234, 0x23c,
    0x2e8, 0x2f0, 0x2f4, 0x2f8, 0x2fc, 0x300, 0x304,
  }
  local SCALARS = { 0x320, 0x324, 0x3b4, 0x3b8 }
  local function copy_one(src, dst, overwrite)
    if dst == 0 or src == dst then return end
    local slo, shi = r32(src + 0x168) & STATUS_LO, r32(src + 0x16c) & STATUS_HI
    if overwrite then
      w32(dst + 0x168, (r32(dst + 0x168) & NOT_STATUS_LO) | slo)
      w32(dst + 0x16c, (r32(dst + 0x16c) & NOT_STATUS_HI) | shi)
      for i = 1, #COUNTDOWNS do local o = COUNTDOWNS[i] w32(dst + o, r32(src + o)) end
      for i = 1, #SCALARS do local o = SCALARS[i] wf32(dst + o, rf32(src + o)) end
      wf32(dst + 0x308, rf32(src + 0x308))
      wf32(dst + 0x30c, rf32(src + 0x30c))
    else
      w32(dst + 0x168, r32(dst + 0x168) | slo)
      w32(dst + 0x16c, r32(dst + 0x16c) | shi)
      for i = 1, #COUNTDOWNS do
        local o = COUNTDOWNS[i]
        if ri32(src + o) ~= 0 then w32(dst + o, r32(src + o)) end
      end
      for i = 1, #SCALARS do
        local o = SCALARS[i]
        local v = rf32(src + o)
        if v ~= 0 then wf32(dst + o, v) end
      end
      local kx, ky = rf32(src + 0x308), rf32(src + 0x30c)
      if kx ~= 0 or ky ~= 0 then wf32(dst + 0x308, kx) wf32(dst + 0x30c, ky) end
    end
    local dt = ri32(dst + 0x28)
    if dt >= 10 and dt < 1000 and (call(0x006ae7a0, dst) & 0xff) ~= 0 then
      local c1 = ri32(src + 0x238)
      if overwrite or c1 > ri32(dst + 0x238) then w32(dst + 0x238, c1 & 0xffffffff) end
    end
    if overwrite then
      local _, dfirst, dlast = cp_vec(dst, "CopyStatusEffects")
      for at = dfirst, dlast - CP_SIZE, CP_SIZE do
        if ri32(at) == 255 and r8(at + 0x38) == 0 and r8(at + 0x39) ~= 0 then w32(at + 0x34, 1) end
      end
    end
    local _, sfirst, slast = cp_vec(src, "CopyStatusEffects")
    for at = sfirst, slast - CP_SIZE, CP_SIZE do
      if ri32(at) == 255 and r8(at + 0x38) == 0 and r8(at + 0x39) ~= 0 then
        cp_push(dst, cp_read(at))
      end
    end
  end

  method("Entity", "CopyStatusEffects", function(self, target, overwrite)
    local a = this(self, "CopyStatusEffects")
    if overwrite ~= nil and type(overwrite) ~= "boolean" then
      error("bad argument #2 to 'CopyStatusEffects' (boolean expected, got " .. type(overwrite) .. ")", 2)
    end
    overwrite = overwrite == true
    if target == nil then
      local child, seen = r32(a + 0x3c0), {}
      local limit = 0
      while child ~= 0 and not seen[child] and limit < 256 do
        seen[child] = true
        limit = limit + 1
        copy_one(a, child, overwrite)
        child = r32(child + 0x3c0)
      end
    else
      local b = type(target) == "userdata" and ptr(target) or 0
      if b == 0 then
        error("bad argument #1 to 'CopyStatusEffects' (Entity expected, got " .. type(target) .. ")", 2)
      end
      copy_one(a, b, overwrite)
    end
  end)
end

------------------------------------------------------------------------------
-- WaterClipFlags (Entity and GridEntity)
------------------------------------------------------------------------------
-- Entity::GetWaterClipInfo (0x006b6ed0, __thiscall, ret 4) and GridEntity's
-- virtual GetWaterClipInfo (vtable + 0x18, base 0x00709f90, ret 4) both write
-- WaterClipInfo { u32 bitFlags; float ... } to their out pointer. Overrides
-- set by SetWaterClipFlags are held per object and cleared by ResetWaterClipFlags.
do
  local wc_buf
  local function buf()
    if not wc_buf then wc_buf = B.alloc(8) end
    return wc_buf
  end
  local ent_ov, grid_ov = {}, {}

  method("Entity", "GetWaterClipFlags", function(self)
    local a = this(self, "GetWaterClipFlags")
    local ov = ent_ov[a]
    if ov and ov.seed == self.InitSeed then return ov.flags end
    local b = buf()
    w32(b, 0) w32(b + 4, 0)
    call(0x006b6ed0, a, b)
    return r32(b)
  end)
  method("Entity", "SetWaterClipFlags", function(self, flags)
    local a = this(self, "SetWaterClipFlags")
    ent_ov[a] = { seed = self.InitSeed, flags = int_arg(flags, 1, "SetWaterClipFlags") & 0xffffffff }
  end)
  method("Entity", "ResetWaterClipFlags", function(self)
    ent_ov[this(self, "ResetWaterClipFlags")] = nil
  end)

  method("GridEntity", "GetWaterClipFlags", function(self)
    local a = this(self, "GetWaterClipFlags")
    local ov = grid_ov[a]
    if ov and ov.idx == self:GetGridIndex() and ov.typ == self:GetType() then return ov.flags end
    local b = buf()
    w32(b, 0) w32(b + 4, 0)
    local vfn = r32(r32(a) + 0x18)
    call(vfn, a, b)
    return r32(b)
  end)
  method("GridEntity", "SetWaterClipFlags", function(self, flags)
    local a = this(self, "SetWaterClipFlags")
    grid_ov[a] = {
      idx = self:GetGridIndex(), typ = self:GetType(),
      flags = int_arg(flags, 1, "SetWaterClipFlags") & 0xffffffff,
    }
  end)
  method("GridEntity", "ResetWaterClipFlags", function(self)
    grid_ov[this(self, "ResetWaterClipFlags")] = nil
  end)
end

------------------------------------------------------------------------------
-- EntityNPC
------------------------------------------------------------------------------
-- Entity_NPC::_shieldStrength at 0xc40 (f32, asm: 0x006b8b86, 0x006d729b, 0x006d742f)
-- Entity_NPC::_championRegenTimer at 0xc74 (u16, asm: 0x006c7190 `inc word [edi+0xc74]`)
field("EntityNPC", "GetShieldStrength", "SetShieldStrength", 0xc40, "f32")
field("EntityNPC", "GetDarkRedChampionRegenTimer", nil, 0xc74, "u16")

------------------------------------------------------------------------------
-- EntitySlot
------------------------------------------------------------------------------
-- The game has slot machines and beggars as a class of their own
-- (Entity_Slot, RTTI) and never gave it to Lua. REPENTOGON does, as
-- EntitySlot, a child of Entity. It is built here the way luabridge builds a
-- class, so a slot can be passed wherever the game's functions take an
-- Entity: a metatable that carries luabridge's identity mark and names Entity
-- as its parent, and whose lookups fall through to Entity's.
--
-- Entity_Slot's own fields, checked against this build's Entity_Slot::Init
-- (0x0065d200, vtable slot 1), which writes state 0x410 := 1 (idle), donation
-- value 0x420 := 0, trigger timer 0x424 := 0, the prize sprite at 0x42c and
-- the prize collectible 0x540 := 0 -- REPENTOGON's offsets, all of them.
do
  local entity_class = T.CLASS.Entity
  local entity_index, entity_newindex = rawget(entity_class, "__index"), rawget(entity_class, "__newindex")
  local mark                                   -- luabridge's identity key: a light userdata key whose value is true
  for k, v in pairs(entity_class) do
    if type(k) == "userdata" and v == true then mark = k break end
  end
  if type(entity_index) ~= "function" or not mark then
    log("api_objects: Entity's class table is not what luabridge makes; EntitySlot is left out")
  else
    local S = {}
    local function at(self, what)
      local p = ptr(self)
      if p == 0 then error("rgon: EntitySlot:" .. what .. " called without its object (use ':')", 3) end
      return p
    end
    local function sfield(get, set, offset, kind)
      local rd, wr = READ[kind], WRITE[kind]
      S[get] = function(self) return rd(at(self, get) + offset) end
      if set then S[set] = function(self, v) wr(at(self, set) + offset, v, set) end end
    end
    sfield("GetState", "SetState", 0x410, "i32")
    sfield("GetPrizeType", "SetPrizeType", 0x414, "i32")
    sfield("GetShellGameAnimationIndex", "SetShellGameAnimationIndex", 0x41a, "i16")
    sfield("GetTimeout", "SetTimeout", 0x41c, "i16")
    sfield("GetDonationValue", "SetDonationValue", 0x420, "i32")
    sfield("GetTriggerTimerNum", "SetTriggerTimerNum", 0x424, "u32")
    sfield("GetTouch", "SetTouch", 0x42a, "u16")
    sfield("GetPrizeCollectible", nil, 0x540, "i32")
    function S:GetPrizeSprite() return wrap("Sprite", at(self, "GetPrizeSprite") + 0x42c) end
    function S:ToSlot() return self end

    local SLOT = {
      __index = function(self, k)
        local m = S[k]
        if m ~= nil then return m end
        return entity_index(self, k)
      end,
      __newindex = entity_newindex,
      __parent = entity_class,
      __propget = {}, __propset = {},
      __type = "EntitySlot", __name = "EntitySlot",
      __eq = rawget(entity_class, "__eq"),
      -- no __gc: the userdata is a vtable word and a pointer and owns nothing. Entity's own
      -- finaliser must not be borrowed: it insists on an object of exactly Entity's class and
      -- raises a Lua error on anything else, and an error from a finaliser surfaces wherever
      -- the collector happens to run -- outside any protected call, that ends the game.
      [mark] = true,
    }
    SLOT.__class = SLOT
    SLOT.__const = SLOT
    local obj, vt_ptr = B.obj, T.vt_ptr
    local function slot_obj(address)
      if address == 0 then return nil end
      return obj(SLOT, address, vt_ptr())
    end
    T.slot_obj = slot_obj
    for k in pairs(S) do R.Implemented["EntitySlot." .. k] = true end

    -- Entity:ToSlot() -> the entity as an EntitySlot, or nil when it is not one (EntityType.ENTITY_SLOT is 6)
    method("Entity", "ToSlot", function(self)
      local a = this(self, "ToSlot")
      if r32(a + 0x28) ~= 6 then return nil end
      return slot_obj(a)
    end)
  end
end

------------------------------------------------------------------------------
-- bombs, tears, lasers, knives, familiars
------------------------------------------------------------------------------
-- Each class below keeps REPENTOGON's offsets only where this build's own
-- getters around the field agree with it (tools/struct_deltas.py):
--   Entity_Tear   0x410..0x460 (Height, FallingSpeed, HomingFriction, WaitFrames, Rotation, KnockbackMultiplier)
--   Entity_Laser  0x458..0x515 (Timeout, SampleLaser, Shrink, HomingLaser, MaxDistance, HomingType, OneHit)
--   Entity_Familiar 0x410, 0xd74..0xd88 (Player, IsFollower, IsDelayed, State)
--   Entity_Effect 0x450..0x460 (State, Timeout, LifeSpan)
-- A REPENTOGON field outside such a stretch is not offered until it has
-- evidence of its own.
