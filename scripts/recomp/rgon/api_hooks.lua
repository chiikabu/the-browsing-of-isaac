-- api_hooks.lua -- the callbacks that are a handler before or after a game
-- function (hook_slots.lua lists the functions; tools/hook_table.py checks
-- every address against the executable and writes that list).
--
-- A handler reads the hooked call's arguments off the guest stack: [esp] is
-- the return address, [esp+4] the first stack argument, `self` (ECX) the
-- object. What each callback passes and accepts follows REPENTOGON's
-- documentation of it; the code is this layer's.

local T = ...
local B, R, wrap, listening, bool_at = T.B, T.R, T.wrap, T.listening, T.bool_at
local r8, r32, ri32, rf32, w32, wf32, ptr, log = B.r8, B.r32, B.ri32, B.rf32, B.w32, B.wf32, B.ptr, B.log
local type, ipairs, pairs, rawget, rawset, tostring, select, getmetatable = type, ipairs, pairs, rawget, rawset, tostring, select, getmetatable
local mathtype = math.type
local GetCallbacks = Isaac.GetCallbacks
local M = ModCallbacks
local function run(...) return T.run(...) end

local SLOTS
do
  local chunk, why = B.load("hook_slots.lua")
  if not chunk then log("api_hooks: no hook_slots.lua (" .. tostring(why) .. "): no hooked callbacks") return end
  SLOTS = chunk()
end
if B.HOOKS < 192 then log("api_hooks: this engine has " .. B.HOOKS .. " hook slots; the callbacks here need a newer one") return end

-- Entity fields (the base class has not moved since REPENTOGON's version:
-- Variant 0x2c and SubType 0x30 are this build's own getters, Type sits before them)
local E_TYPE, E_VARIANT, E_SUBTYPE = 0x28, 0x2c, 0x30

------------------------------------------------------------------------------
-- several callbacks on one function
------------------------------------------------------------------------------
-- on("Entity_Player::TakeDamage", { ids }, before, after): handlers of one
-- function run in the order given. A `before` that answers for the function
-- (returns true, eax) ends the chain; the `after` handlers of those that ran
-- still do not run, as the function did not. What a `before` returns
-- otherwise is handed to its own `after`.
local chains = {}               -- slot -> { ids = {}, list = { {ids, before, after, opts} }, pops }
local slot_filter = {}          -- slot -> { off = offset, ids = { ... } } (C-side pre-filter)
local id_to_slots = {}          -- callback id -> { slot, ... }
local cbfilter_on = B.hook_filter ~= nil and B.env("ISAAC_RGON_CBFILTER") ~= "0"
local col_c_on = cbfilter_on and B.hook_col_pre ~= nil and B.col_c_depth ~= nil
                 and B.col_c_take ~= nil and B.col_c_set ~= nil

local DEFAULT_META = T.DEFAULT_META or getmetatable(GetCallbacks(ModCallbacks.MC_POST_UPDATE, true))
local DEFAULT_MATCH = T.DEFAULT_MATCH or (DEFAULT_META and rawget(DEFAULT_META, "__matchParams"))

local function is_default_list(list)
  if DEFAULT_MATCH == nil then return false end
  local mt = getmetatable(list)
  return mt == DEFAULT_META and mt.__matchParams == DEFAULT_MATCH
end

local function scan_list(list)
  if not is_default_list(list) then
    -- Custom __matchParams: conservative — treat any non-empty list as matching.
    local has = list[1] ~= nil
    return has, has, {}, false
  end
  local any, has, set = false, false, {}
  local i = 0
  while true do
    i = i + 1
    local cb = list[i]
    if cb == nil then break end
    has = true
    local p = cb.Param
    if p == nil or p == -1 or p == false then
      any = true
    elseif p == p then
      set[p] = true
    end
  end
  return any, has, set, true
end

local function scan_id_into(id, set)
  local list = GetCallbacks(id, false)
  if not is_default_list(list) then return list[1] ~= nil end
  local j = 0
  while true do
    j = j + 1
    local cb = list[j]
    if cb == nil then break end
    local p = cb.Param
    if p == nil or p == -1 or p == false then return true end
    if p == p then set[p] = true end
  end
  return false
end

-- The engine still runs PRE when the wrapper filter misses. Keep any
-- physical overrides it discovered alongside the current registrations.
-- Only the legacy bridge needs PRE interest in the Lua wrapper filter.
local function sync_col_pre(info, off, post_params)
  if not info.pre_active then
    if col_c_on then B.hook_col_pre(info.slot) end
    return false
  end
  local params = col_c_on and {} or post_params
  local unkeyed = info.any_param or info.all
  local all = scan_id_into(info.pre, params) or unkeyed
  if info.params then
    for param in pairs(info.params) do params[param] = true end
  end
  if not col_c_on then return all end
  B.hook_col_pre(info.slot, info.pre, unkeyed and 0xffffffff or off, all, params)
  return false
end

local function sync_slot(slot)
  local f = slot_filter[slot]
  if not f then return end
  local any, set = false, {}
  for i = 1, #f.ids do
    local id = f.ids[i]
    if id ~= T.ALWAYS and listening[id] then
      if scan_id_into(id, set) then any = true break end
    end
  end
  if not any and f.any_if_id and listening[f.any_if_id] then
    if GetCallbacks(f.any_if_id, false)[1] ~= nil then any = true end
  end
  if f.collision and sync_col_pre(f.collision, f.off, set) then any = true end
  B.hook_filter(slot, f.off, any, set)
end
local function sync_id(id)
  local slots = id_to_slots[id]
  if not slots then return end
  for i = 1, #slots do sync_slot(slots[i]) end
end
local function sync_all_filters()
  for slot in pairs(slot_filter) do sync_slot(slot) end
end

local function on(fname, ids, before, after, opts)
  local s = SLOTS[fname]
  if type(s) == "string" then s = SLOTS[s] end
  if not s then log("api_hooks: no hook slot for " .. fname) return end
  for _, id in ipairs(ids) do
    if type(id) ~= "number" then log("api_hooks: a callback of " .. fname .. " has no number (enums_ex.lua is older?)") return end
  end
  local slot, pops = s[1], s[2]
  local c = chains[slot]
  if not c then
    c = { ids = {}, list = {}, pops = pops }
    chains[slot] = c
  end
  for _, id in ipairs(ids) do c.ids[#c.ids + 1] = id end
  c.list[#c.list + 1] = { ids = ids, before = before, after = after, opts = opts }
  return pops
end
local function any_listening(ids)
  for i = 1, #ids do if listening[ids[i]] then return true end end
  return false
end
local function install()
  for slot, c in pairs(chains) do
    local list, pops = c.list, c.pops
    local before, after
    if #list == 1 then
      before, after = list[1].before, list[1].after
    else
      before = function(self, esp, edx)
        local kept
        for i = 1, #list do
          local h = list[i]
          if h.before and any_listening(h.ids) then
            local a, eax = h.before(self, esp, edx)
            if a == true then return true, eax, pops end
            if a ~= nil then kept = kept or {} kept[i] = a end
          end
        end
        return kept
      end
      after = function(self, esp, eax, kept)
        local out
        for i = 1, #list do
          local h = list[i]
          if h.after and any_listening(h.ids) then
            local v = h.after(self, esp, out or eax, kept and kept[i])
            if v ~= nil then out = v end
          end
        end
        return out
      end
    end
    -- a single handler says `return true, eax` too; the pop count is the function's
    local b1 = before
    if #list == 1 and before then
      b1 = function(self, esp, edx)
        local a, eax = before(self, esp, edx)
        if a == true then
          if not pops then log("api_hooks: slot " .. slot .. " cannot be answered for (its return is not known)") return nil end
          return true, eax or 0, pops
        end
        return a
      end
    end
    T.define(slot, c.ids, b1, after)
    if #list == 1 and list[1].opts then
      local opts = list[1].opts
      if opts.post_if_kept and B.hook_post_if_kept then
        B.hook_post_if_kept(slot, true)
      end
      if opts.filter_off ~= nil and cbfilter_on then
        slot_filter[slot] = { off = opts.filter_off, ids = c.ids, collision = opts.collision, any_if_id = opts.any_if_id }
        for _, id in ipairs(c.ids) do
          local sl = id_to_slots[id]
          if not sl then sl = {} id_to_slots[id] = sl end
          sl[#sl + 1] = slot
        end
        if opts.collision and opts.collision.pre ~= nil then
          local pre_id = opts.collision.pre
          local sl = id_to_slots[pre_id]
          if not sl then sl = {} id_to_slots[pre_id] = sl end
          sl[#sl + 1] = slot
        end
      end
    end
  end
end

------------------------------------------------------------------------------
-- who is listening for what
------------------------------------------------------------------------------
-- The update and render hooks run for every entity of a class every frame, so
-- before any Lua object is made the handler asks whether a function is
-- registered for this entity's variant at all. The answer is cached until a
-- callback is added or removed.
local interest_epoch = 0
local interest_gen = {}
local interest = {}
local PRE_COLLISION = {}
local function update_pre_collision(id)
  local info = id ~= nil and PRE_COLLISION[id] or nil
  if not info or not info.slot then return end
  local active = GetCallbacks(id, false)[1] ~= nil
  if info.pre_active ~= active then
    info.pre_active = active
    if not active then info.armed, info.all, info.params = false, false, nil end
    if T.rearm_slot then T.rearm_slot(info.slot) else T.rearm() end
  end
end
local function update_all_pre_collisions()
  for id in pairs(PRE_COLLISION) do update_pre_collision(id) end
end
local function invalidate_id(id)
  if id == nil then
    interest_epoch = interest_epoch + 1
  else
    interest_gen[id] = (interest_gen[id] or 0) + 1
    interest[id] = nil
  end
end
local function refresh(id)
  invalidate_id(id)
  if id ~= nil then update_pre_collision(id) else update_all_pre_collisions() end
  if cbfilter_on then
    if id ~= nil then sync_id(id) else sync_all_filters() end
  end
end
do
  local function finish_cb(id, ok, ...)
    refresh(id)
    if not ok then error((...), 0) end
    return ...
  end
  local function finish_all(ok, ...)
    refresh(nil)
    if not ok then error((...), 0) end
    return ...
  end
  local add, remove = Isaac.AddPriorityCallback, Isaac.RemoveCallback
  if type(add) == "function" then
    rawset(Isaac, "AddPriorityCallback", function(...)
      local id = select(2, ...)
      invalidate_id(id)
      return finish_cb(id, pcall(add, ...))
    end)
  end
  local add_cb = rawget(Isaac, "AddCallback")
  if type(add_cb) == "function" then
    rawset(Isaac, "AddCallback", function(...)
      local id = select(2, ...)
      invalidate_id(id)
      return finish_cb(id, pcall(add_cb, ...))
    end)
  end
  if type(remove) == "function" then
    rawset(Isaac, "RemoveCallback", function(...)
      local id = select(2, ...)
      invalidate_id(id)
      return finish_cb(id, pcall(remove, ...))
    end)
  end
  local set_state = Isaac.SetBuiltInCallbackState
  if type(set_state) == "function" then
    rawset(Isaac, "SetBuiltInCallbackState", function(id, on_flag)
      local r = set_state(id, on_flag)
      refresh(id)
      return r
    end)
  end
  local unload = rawget(_G, "_UnloadMod")
  if type(unload) == "function" then
    rawset(_G, "_UnloadMod", function(...)
      invalidate_id(nil)
      return finish_all(pcall(unload, ...))
    end)
  end
  T.on_list_mutated = function(_, id) refresh(id) end
end
local function interest_changed(old_c, any, has, set, exact)
  if old_c.any ~= any or old_c.has ~= has or old_c.exact ~= exact then return true end
  for k, v in pairs(set) do if old_c.set[k] ~= v then return true end end
  for k, v in pairs(old_c.set) do if set[k] ~= v then return true end end
  return false
end
local WANTS_AUDIT = 256
local function wants(id, param)
  if not listening[id] then
    -- Vanilla PRE ids are registered with the engine, outside listening[].
    local info = PRE_COLLISION[id]
    if not info or not info.pre_active then return false end
  end
  local c = interest[id]
  local g = interest_gen[id] or 0
  if not c or c.e ~= interest_epoch or c.g ~= g or (c.exact and not is_default_list(c.list)) then
    local list = GetCallbacks(id)
    local any, has, set, exact = scan_list(list)
    if c and c.exact and not exact and cbfilter_on then sync_id(id) end
    c = { e = interest_epoch, g = g, list = list, any = any, has = has, set = set, exact = exact, neg = 0 }
    interest[id] = c
  elseif not c.exact then
    if is_default_list(c.list) then
      local any, has, set, exact = scan_list(c.list)
      c = { e = interest_epoch, g = g, list = c.list, any = any, has = has, set = set, exact = exact, neg = 0 }
      interest[id] = c
    else
      return c.list[1] ~= nil
    end
  end
  if not c.exact then return c.has end
  local hit
  if param == nil or param == -1 or param == false then
    hit = c.has
  elseif param ~= param then
    hit = c.any
  else
    hit = c.any or c.set[param] == true
  end
  if hit then return true end
  local neg = c.neg + 1
  if neg >= WANTS_AUDIT then
    local list = GetCallbacks(id)
    local any, has, set, exact = scan_list(list)
    local changed = interest_changed(c, any, has, set, exact)
    c = { e = interest_epoch, g = g, list = list, any = any, has = has, set = set, exact = exact, neg = 0 }
    interest[id] = c
    if changed then
      if T.invalidate_list then T.invalidate_list(list) end
      if cbfilter_on then sync_id(id) end
    end
    if not exact then return has end
    if param == nil or param == -1 or param == false then return has end
    if param ~= param then return any end
    return any or set[param] == true
  end
  c.neg = neg
  return false
end
T.wants = wants

local function entity(a) return wrap("Entity", a) end
local vec_mt, vec_vt
local function vec_at(a)
  if B.vec_at then
    if not vec_vt then
      local v = Vector(0, 0)
      vec_mt = getmetatable(v)
      vec_vt = r32(B.ud(v))
    end
    return B.vec_at(vec_mt, a, vec_vt)
  end
  return Vector(rf32(a), rf32(a + 4))
end

------------------------------------------------------------------------------
-- MC_POST_MODS_LOADED (1210): every mod's main.lua has run
------------------------------------------------------------------------------
-- ModManager::LoadConfigs 0x008f30d0 runs them (asm: it calls the script runner
-- 0x0086e6c0 once per mod, at 0x008f4654)
-- Round 112: always armed (T.ALWAYS): every mod's content is in the game's
-- tables from here on, so the fields a mod's named achievements decide are found
-- here (api_data.lua) before any mod hears of it.
on("ModManager::LoadConfigs", { M.MC_POST_MODS_LOADED, T.ALWAYS }, nil, function()
  if T.achievements_ready then
    local ok, err = pcall(T.achievements_ready)
    if not ok then log("api_hooks: a mod's named achievements: " .. tostring(err)) end
  end
  if cbfilter_on then sync_all_filters() end
  if listening[M.MC_POST_MODS_LOADED] then run(M.MC_POST_MODS_LOADED, nil) end
end)

------------------------------------------------------------------------------
-- the entity classes: before Update, before Render, after HandleCollision
------------------------------------------------------------------------------
-- Update():  PRE_x_UPDATE(entity), param = variant -> true: the game's own update is skipped
-- Render(Vector* offset), ret 4:  PRE_x_RENDER(entity, offset) -> false: not drawn; a Vector: added to the offset
-- HandleCollision(Entity* collider, bool low), ret 8:  POST_x_COLLISION(entity, collider, low), after the game's own
local CLASSES = {
  -- zhl class,         Lua class,          update, render, post-collision, param offset, pre-collision
  { "Entity_Player",     "EntityPlayer",     M.MC_PRE_PLAYER_UPDATE,     M.MC_PRE_PLAYER_RENDER,     M.MC_POST_PLAYER_COLLISION,     E_VARIANT, M.MC_PRE_PLAYER_COLLISION },
  { "Entity_Tear",       "EntityTear",       M.MC_PRE_TEAR_UPDATE,       M.MC_PRE_TEAR_RENDER,       M.MC_POST_TEAR_COLLISION,       E_VARIANT, M.MC_PRE_TEAR_COLLISION },
  { "Entity_Familiar",   "EntityFamiliar",   M.MC_PRE_FAMILIAR_UPDATE,   M.MC_PRE_FAMILIAR_RENDER,   M.MC_POST_FAMILIAR_COLLISION,   E_VARIANT, M.MC_PRE_FAMILIAR_COLLISION },
  { "Entity_Bomb",       "EntityBomb",       M.MC_PRE_BOMB_UPDATE,       M.MC_PRE_BOMB_RENDER,       M.MC_POST_BOMB_COLLISION,       E_VARIANT, M.MC_PRE_BOMB_COLLISION },
  { "Entity_Pickup",     "EntityPickup",     M.MC_PRE_PICKUP_UPDATE,     M.MC_PRE_PICKUP_RENDER,     M.MC_POST_PICKUP_COLLISION,     E_VARIANT, M.MC_PRE_PICKUP_COLLISION },
  { "Entity_Knife",      "EntityKnife",      M.MC_PRE_KNIFE_UPDATE,      M.MC_PRE_KNIFE_RENDER,      M.MC_POST_KNIFE_COLLISION,      E_VARIANT, M.MC_PRE_KNIFE_COLLISION, update_param = E_SUBTYPE },
  { "Entity_Projectile", "EntityProjectile", M.MC_PRE_PROJECTILE_UPDATE, M.MC_PRE_PROJECTILE_RENDER, M.MC_POST_PROJECTILE_COLLISION, E_VARIANT, M.MC_PRE_PROJECTILE_COLLISION },
  { "Entity_Laser",      "EntityLaser",      M.MC_PRE_LASER_UPDATE,      nil,                        nil,                            E_VARIANT },
  { "Entity_Effect",     "EntityEffect",     M.MC_PRE_EFFECT_UPDATE,     M.MC_PRE_EFFECT_RENDER,     nil,                            E_VARIANT },
  { "Entity_NPC",        "EntityNPC",        nil,                        M.MC_PRE_NPC_RENDER,        M.MC_POST_NPC_COLLISION,        E_TYPE,    M.MC_PRE_NPC_COLLISION },
}
-- REPENTOGON PRE_x_COLLISION return decoding:
--   nil     -> skip = false, override = nil (vanilla effects + vanilla physics)
--   boolean -> skip = true,  override = (res and 1 or 0) (true = ignore, false = collide)
--   table   -> { Collide = bool|nil, SkipCollisionEffects = bool|nil }:
--              Collide=true -> override 0 (collide), Collide=false -> override 1 (ignore);
--              SkipCollisionEffects=true skips vanilla effects & POST_x_COLLISION (defaulting
--              physical collision to 0 = collide when Collide is omitted); {} or
--              SkipCollisionEffects=false runs vanilla effects & POST_x_COLLISION normally.
local function decode_pre_collision(res)
  if res == nil then return false, nil end
  local tr = type(res)
  if tr == "boolean" then return true, res and 1 or 0 end
  if tr == "table" then
    local ov
    if type(res.Collide) == "boolean" then ov = res.Collide and 0 or 1 end
    if res.SkipCollisionEffects == true then return true, ov or 0 end
    return false, ov
  end
  return false, nil
end
R.Extras.Misc.DecodePreCollision = decode_pre_collision

-- Per-call stack for active HandleCollision frames (re-entrancy safe for nested
-- ForceCollide / secondary collisions, including identical `self`). Each before
-- pushes a unique packed frame token `(seq << 16) | d` with zero table
-- allocation; after pops and clears strictly through that token's depth.
local col_depth, col_seq = 0, 0
local col_self, col_pre, col_answered, col_override = {}, {}, {}, {}
local col_tok, col_want_post, col_collider, col_low, col_info = {}, {}, {}, {}, {}
local col_param, col_consumed, col_c_depth_at = {}, {}, {}

for _, c in ipairs(CLASSES) do
  local zhl, cls, up, rd, col, pat, pre = c[1], c[2], c[3], c[4], c[5], c[6], c[7]
  local upat = c.update_param or pat
  if up then
    on(zhl .. "::Update", { up }, function(self)
      if not wants(up, r32(self + upat)) then return end
      if run(up, r32(self + upat), wrap(cls, self)) == true then return true, 0 end
    end, nil, { filter_off = upat })
  end
  if rd then
    on(zhl .. "::Render", { rd }, function(self, esp)
      local param = r32(self + pat)
      if not wants(rd, param) then return end
      local at = r32(esp + 4)
      local offset = vec_at(at)
      local res = run(rd, param, wrap(cls, self), offset)
      if res == false then return true, 0 end
      if type(res) == "userdata" and (res.X ~= offset.X or res.Y ~= offset.Y) then
        -- the game reads the offset through the pointer it was given; the caller's vector is put back afterwards
        local keep = { at, r32(at), r32(at + 4) }
        wf32(at, res.X) wf32(at + 4, res.Y)
        return keep
      end
    end, function(self, esp, eax, keep)
      if keep then w32(keep[1], keep[2]) w32(keep[1] + 4, keep[3]) end
    end, { filter_off = pat, post_if_kept = true })
  end
  if col then
    local hs = SLOTS[zhl .. "::HandleCollision"]
    if type(hs) == "string" then hs = SLOTS[hs] end
    local info = {
      slot = hs and hs[1] or nil,
      pre = pre,
      pre_active = false,
      armed = false,
      all = false,
      inflight = 0,
      rearm_needed = false,
      any_param = (pre == M.MC_PRE_KNIFE_COLLISION),
    }
    if pre then PRE_COLLISION[pre] = info end
    if info.slot and T.defer_disarm then
      T.defer_disarm[info.slot] = function(mark)
        if info.inflight > 0 then
          if mark then info.rearm_needed = true end
          return true
        end
        return info.pre_active == true
      end
    end
    on(zhl .. "::HandleCollision", { col }, function(self, esp)
      local param = r32(self + pat)
      local want_post = wants(col, param)
      if not want_post and not (info.pre_active and (info.any_param or wants(pre, param)
          or info.all or (info.params and info.params[param]))) then return end
      local d = col_depth + 1
      col_seq = col_seq == 0x1fff and 1 or col_seq + 1  -- 13 bits above the 16-bit depth
      local tok = (col_seq << 16) | d
      col_depth = d
      info.inflight = info.inflight + 1
      col_self[d], col_pre[d], col_answered[d], col_override[d] = self, pre, false, nil
      col_tok[d], col_want_post[d], col_info[d] = tok, want_post, info
      col_param[d], col_consumed[d] = param, false
      if col_c_on then col_c_depth_at[d] = B.col_c_depth() end
      if want_post then
        col_collider[d], col_low[d] = r32(esp + 4), bool_at(esp + 8)
      else
        col_collider[d], col_low[d] = nil, false
      end
      return tok
    end, function(self, esp, eax, tok)
      if mathtype(tok) ~= "integer" then return end
      local d = tok & 0xffff
      if d < 1 or d > col_depth or col_tok[d] ~= tok or col_self[d] ~= self then return end
      local answered = col_answered[d]
      local ov = col_override[d]
      local want_post = col_want_post[d]
      local collider_addr = col_collider[d]
      local low = col_low[d]
      local self_info = col_info[d]
      local drain
      for i = col_depth, d, -1 do
        local fi = col_info[i]
        col_self[i], col_pre[i], col_answered[i], col_override[i] = nil, nil, nil, nil
        col_tok[i], col_want_post[i], col_collider[i], col_low[i], col_info[i] = nil, nil, nil, nil, nil
        col_param[i], col_consumed[i], col_c_depth_at[i] = nil, nil, nil
        if fi then
          fi.inflight = fi.inflight - 1
          if fi.inflight == 0 and fi.rearm_needed and fi ~= self_info then
            drain = drain or {}
            drain[#drain + 1] = fi
          end
        end
      end
      col_depth = d - 1
      if drain then
        for i = 1, #drain do
          local fi = drain[i]
          if fi.inflight == 0 and fi.rearm_needed then
            fi.rearm_needed = false
            if T.rearm_slot then T.rearm_slot(fi.slot) else T.rearm() end
          end
        end
      end
      if not answered and want_post then
        local collider = entity(collider_addr)
        if collider then run(col, r32(self + pat), wrap(cls, self), collider, low) end
      end
      if self_info and self_info.inflight == 0 and self_info.rearm_needed then
        self_info.rearm_needed = false
        if T.rearm_slot then T.rearm_slot(self_info.slot) else T.rearm() end
      end
      if ov ~= nil then return ov end
    end, { filter_off = pat, post_if_kept = true, collision = info })
  end
end

------------------------------------------------------------------------------
-- damage
------------------------------------------------------------------------------
-- TakeDamage(float damage, u64 flags, EntityRef* source, int countdown) -> bool, ret 0x14
--   [esp+4] damage, [esp+8] flags low, [esp+12] flags high, [esp+16] source, [esp+20] countdown
-- An EntityRef handed to Lua is a copy the Lua value owns (0x28 bytes), never
-- the game's own, which lives on a stack frame that is gone after the call.
local function ref_copy(at)
  local ref = EntityRef(nil)
  if at ~= 0 then
    local to = ptr(ref)
    for i = 0, 0x24, 4 do w32(to + i, r32(at + i)) end
  end
  return ref
end
local function damage_args(esp)
  return rf32(esp + 4), r32(esp + 8) | (r32(esp + 12) << 32), ref_copy(r32(esp + 16)), ri32(esp + 20)
end
-- MC_PRE_PLAYER_TAKE_DMG (1008): (player, damage, flags, source, countdown), param = player variant
--   -> false: no damage (the function answers false)
on("Entity_Player::TakeDamage", { M.MC_PRE_PLAYER_TAKE_DMG }, function(self, esp)
  if not wants(M.MC_PRE_PLAYER_TAKE_DMG, r32(self + E_VARIANT)) then return end
  local dmg, flags, source, countdown = damage_args(esp)
  if run(M.MC_PRE_PLAYER_TAKE_DMG, r32(self + E_VARIANT), wrap("EntityPlayer", self), dmg, flags, source, countdown) == false then
    return true, 0
  end
end, nil)
-- MC_POST_ENTITY_TAKE_DMG (1006): (entity, damage, flags, source, countdown), param = entity type,
--   after damage that was taken (the function answered true).
-- A class's TakeDamage may hand over to its base class's (Entity_NPC::TakeDamage calls
-- Entity::TakeDamage, asm 0x006d60c1..), and both are hooked: the callback is fired once, by the
-- outermost of the calls in progress for that entity.
local taking = {}               -- entity address -> how many of its TakeDamage calls are in progress
for _, fname in ipairs({ "Entity::TakeDamage", "Entity_Player::TakeDamage", "Entity_NPC::TakeDamage", "Entity_Pickup::TakeDamage",
                         "Entity_Familiar::TakeDamage", "Entity_Slot::TakeDamage" }) do
  on(fname, { M.MC_POST_ENTITY_TAKE_DMG }, function(self, esp)
    if not wants(M.MC_POST_ENTITY_TAKE_DMG, r32(self + E_TYPE)) then return end
    local depth = (taking[self] or 0) + 1
    taking[self] = depth
    if depth > 1 then return { false } end
    return { true, damage_args(esp) }
  end, function(self, esp, eax, a)
    if not a then return end
    local depth = (taking[self] or 1) - 1
    taking[self] = depth > 0 and depth or nil
    if not a[1] or (eax & 0xff) == 0 then return end
    local e = entity(self)
    if e then run(M.MC_POST_ENTITY_TAKE_DMG, r32(self + E_TYPE), e, a[2], a[3], a[4], a[5]) end
  end, { filter_off = E_TYPE, post_if_kept = true })
end

------------------------------------------------------------------------------
-- the player
------------------------------------------------------------------------------
local function player(a) return wrap("EntityPlayer", a) end
local function player_type(a) return wrap("EntityPlayer", a):GetPlayerType() end

-- MC_PRE_ROOM_EXIT (1043): the address its signature matched once (0x00832850,
-- slot 12) is not Entity_Player::TriggerRoomExit: it pops nothing although the
-- declaration takes a bool, it lies outside the player's code, and its `this`
-- begins with a state number (`mov eax, [ecx]; cmp eax, 2`), not a virtual
-- table. A handler that took ECX for a player stopped the module the first time
-- Fiend Folio listened. Slot 12 is retired; the real function is slot 81 (below,
-- "round h2").

-- MC_POST_TRIGGER_TRINKET_ADDED (1096): (player, trinket, firstTime), param = trinket
--   Entity_Player::TriggerTrinketAdded(trinket, firstTime), ret 8
on("Entity_Player::TriggerTrinketAdded", { M.MC_POST_TRIGGER_TRINKET_ADDED }, function(self, esp)
  local tr = r32(esp + 4)
  if not wants(M.MC_POST_TRIGGER_TRINKET_ADDED, tr) then return end
  return { tr, bool_at(esp + 8) }
end, function(self, esp, eax, a)
  if a then run(M.MC_POST_TRIGGER_TRINKET_ADDED, a[1], player(self), a[1], a[2], false) end
end, { post_if_kept = true })
-- MC_POST_TRIGGER_TRINKET_REMOVED (1097): (player, trinket), param = trinket
--   Entity_Player::TriggerTrinketRemoved(trinket), ret 4
on("Entity_Player::TriggerTrinketRemoved", { M.MC_POST_TRIGGER_TRINKET_REMOVED }, function(self, esp)
  local tr = r32(esp + 4)
  if not wants(M.MC_POST_TRIGGER_TRINKET_REMOVED, tr) then return end
  return tr
end, function(self, esp, eax, tr)
  if tr ~= nil then run(M.MC_POST_TRIGGER_TRINKET_REMOVED, tr, player(self), tr, false) end
end, { post_if_kept = true })

-- MC_PLAYER_INIT_PRE_LEVEL_INIT_STATS (1127): (player), param = player type
on("Entity_Player::InitPreLevelInitStats", { M.MC_PLAYER_INIT_PRE_LEVEL_INIT_STATS }, function(self)
  local p = player(self)
  run(M.MC_PLAYER_INIT_PRE_LEVEL_INIT_STATS, p:GetPlayerType(), p)
end, nil)

-- MC_PLAYER_GET_HEART_LIMIT (1074): (player, limit, isKeeper), param = player type -> an integer: the limit
--   Entity_Player::GetHeartLimit(bool keeper) -> int, ret 4
on("Entity_Player::GetHeartLimit", { M.MC_PLAYER_GET_HEART_LIMIT }, function(self, esp)
  return { bool_at(esp + 4) }
end, function(self, esp, eax, a)
  if not a then return end
  local p = player(self)
  local limit = eax
  if limit >= 0x80000000 then limit = limit - 0x100000000 end
  local res = run(M.MC_PLAYER_GET_HEART_LIMIT, p:GetPlayerType(), p, limit, a[1])
  if mathtype(res) == "integer" and res ~= limit then return res & 0xffffffff end
end)

-- MC_PLAYER_GET_HEALTH_TYPE (1067): (player, healthType), param = player type -> a HealthType
on("Entity_Player::GetHealthType", { M.MC_PLAYER_GET_HEALTH_TYPE }, nil, function(self, esp, eax)
  local p = player(self)
  local res = run(M.MC_PLAYER_GET_HEALTH_TYPE, p:GetPlayerType(), p, eax)
  if mathtype(res) == "integer" and res >= 0 and res ~= eax then return res end
end)

-- MC_PRE_PLAYER_ADD_HEARTS (1009) / MC_POST_PLAYER_ADD_HEARTS (1010)
--   (player, amount, AddHealthType, optionalArg), param = AddHealthType
--   before -> an integer: that amount instead
local ADD = {
  --  function,                         AddHealthType, the optional bool's stack offset
  { "Entity_Player::AddHearts",        "RED",     8 },
  { "Entity_Player::AddMaxHearts",     "MAX",     8 },
  { "Entity_Player::AddSoulHearts",    "SOUL",    8 },
  { "Entity_Player::AddBlackHearts",   "BLACK"      },
  { "Entity_Player::AddEternalHearts", "ETERNAL"    },
  { "Entity_Player::AddGoldenHearts",  "GOLDEN"     },
  { "Entity_Player::AddBoneHearts",    "BONE"       },
  { "Entity_Player::AddRottenHearts",  "ROTTEN",  8 },
  { "Entity_Player::AddBrokenHearts",  "BROKEN"     },
}
local AHT = rawget(_G, "AddHealthType")
if type(AHT) == "table" and M.MC_PRE_PLAYER_ADD_HEARTS and M.MC_POST_PLAYER_ADD_HEARTS then
  for _, a in ipairs(ADD) do
    local kind = AHT[a[2]]
    if kind then
      on(a[1], { M.MC_PRE_PLAYER_ADD_HEARTS, M.MC_POST_PLAYER_ADD_HEARTS }, function(self, esp)
        local amount = ri32(esp + 4)
        local flag = a[3] and bool_at(esp + a[3]) or nil
        local p
        if wants(M.MC_PRE_PLAYER_ADD_HEARTS, kind) then
          p = player(self)
          local res = run(M.MC_PRE_PLAYER_ADD_HEARTS, kind, p, amount, kind, flag)
          if mathtype(res) == "integer" then
            amount = res
            w32(esp + 4, amount & 0xffffffff)
          end
        end
        return { p, amount, flag }
      end, function(self, esp, eax, k)
        if k and listening[M.MC_POST_PLAYER_ADD_HEARTS] then
          run(M.MC_POST_PLAYER_ADD_HEARTS, kind, k[1] or player(self), k[2], kind, k[3])
        end
      end, { post_if_kept = true })
    end
  end
end

-- MC_PRE_USE_CARD (1064): (card, player, useFlags) -> true: not used.  Entity_Player::UseCard(card, flags), ret 8
on("Entity_Player::UseCard", { M.MC_PRE_USE_CARD }, function(self, esp)
  local card = r32(esp + 4)
  if not wants(M.MC_PRE_USE_CARD, card) then return end
  if run(M.MC_PRE_USE_CARD, card, ri32(esp + 4), player(self), r32(esp + 8)) == true then return true, 0 end
end, nil)

-- MC_POST_PLAYER_REVIVE (1482): (player), param = player type
on("Entity_Player::Revive", { M.MC_POST_PLAYER_REVIVE }, nil, function(self)
  local p = player(self)
  run(M.MC_POST_PLAYER_REVIVE, p:GetPlayerType(), p)
end)

-- MC_PRE_RENDER_PLAYER_HEAD (1038) / BODY (1039): (player, renderPos), param = player type
--   -> false: not drawn; a Vector: drawn there.  RenderHead/RenderBody(Vector* pos), ret 4
-- MC_POST_RENDER_PLAYER_HEAD (1045) / BODY (1046): (player, renderPos)
local function head_body(fname, pre, post)
  if not pre then return end
  on(fname, { pre, post }, function(self, esp)
    local at = r32(esp + 4)
    local px, py = rf32(at), rf32(at + 4)
    local keep
    if listening[pre] then
      local p = player(self)
      local pt = p:GetPlayerType()
      if wants(pre, pt) then
        local res = run(pre, pt, p, Vector(px, py))
        if res == false then return true, 0 end
        if type(res) == "userdata" then
          keep = { at, r32(at), r32(at + 4) }
          px, py = res.X, res.Y
          wf32(at, px) wf32(at + 4, py)
        end
      end
    end
    return { px, py, keep }
  end, function(self, esp, eax, k)
    if not k then return end
    if k[3] then w32(k[3][1], k[3][2]) w32(k[3][1] + 4, k[3][3]) end
    if post and listening[post] then
      local p = player(self)
      local pt = p:GetPlayerType()
      if wants(post, pt) then run(post, pt, p, Vector(k[1], k[2])) end
    end
  end, { post_if_kept = true })
end
head_body("Entity_Player::RenderHead", M.MC_PRE_RENDER_PLAYER_HEAD, M.MC_POST_RENDER_PLAYER_HEAD)
head_body("Entity_Player::RenderBody", M.MC_PRE_RENDER_PLAYER_BODY, M.MC_POST_RENDER_PLAYER_BODY)

-- MC_POST_FIRE_BOMB (1253), _BRIMSTONE (1255), _TECH_LASER (1259), _TECH_X_LASER (1260),
-- _BRIMSTONE_BALL (1256): (what was fired), after the player's Fire function returned it
local function fired(fname, id, cls)
  if not id then return end
  on(fname, { id }, nil, function(self, esp, eax)
    local e = wrap(cls, eax)
    if e then run(id, nil, e) end
  end)
end
fired("Entity_Player::FireBomb", M.MC_POST_FIRE_BOMB, "EntityBomb")
fired("Entity_Player::FireBrimstone", M.MC_POST_FIRE_BRIMSTONE, "EntityLaser")
fired("Entity_Player::FireTechLaser", M.MC_POST_FIRE_TECH_LASER, "EntityLaser")
fired("Entity_Player::FireTechXLaser", M.MC_POST_FIRE_TECH_X_LASER, "EntityLaser")
fired("Entity_Player::FireBrimstoneBall", M.MC_POST_FIRE_BRIMSTONE_BALL, "EntityEffect")

------------------------------------------------------------------------------
-- familiars, slots, pickups
------------------------------------------------------------------------------
-- MC_GET_FOLLOWER_PRIORITY (1063): (familiar), param = variant -> an integer: the priority
on("Entity_Familiar::GetFollowerPriority", { M.MC_GET_FOLLOWER_PRIORITY }, function(self)
  local v = r32(self + E_VARIANT)
  if not wants(M.MC_GET_FOLLOWER_PRIORITY, v) then return end
  local res = run(M.MC_GET_FOLLOWER_PRIORITY, v, wrap("EntityFamiliar", self))
  if mathtype(res) == "integer" then return true, res & 0xffffffff end
end, nil, { filter_off = E_VARIANT })

-- the slot machine callbacks need the EntitySlot class (api_objects.lua)
local slot_obj = T.slot_obj
if slot_obj then
  -- MC_POST_SLOT_INIT (1121): (slot), param = variant.  Init(type, variant, subtype, seed), ret 0x10
  on("Entity_Slot::Init", { M.MC_POST_SLOT_INIT }, nil, function(self)
    local v = r32(self + E_VARIANT)
    if wants(M.MC_POST_SLOT_INIT, v) then run(M.MC_POST_SLOT_INIT, v, slot_obj(self)) end
  end)
  -- MC_PRE_SLOT_UPDATE (1169): (slot) -> true: the game's update is skipped; MC_POST_SLOT_UPDATE (1122): (slot)
  on("Entity_Slot::Update", { M.MC_PRE_SLOT_UPDATE, M.MC_POST_SLOT_UPDATE }, function(self)
    local v = r32(self + E_VARIANT)
    if wants(M.MC_PRE_SLOT_UPDATE, v) and run(M.MC_PRE_SLOT_UPDATE, v, slot_obj(self)) == true then return true, 0 end
  end, function(self)
    local v = r32(self + E_VARIANT)
    if wants(M.MC_POST_SLOT_UPDATE, v) then run(M.MC_POST_SLOT_UPDATE, v, slot_obj(self)) end
  end, { filter_off = E_VARIANT })
  -- MC_PRE_SLOT_RENDER (1089) / MC_POST_SLOT_RENDER (1090): (slot, offset)
  on("Entity_Slot::Render", { M.MC_PRE_SLOT_RENDER, M.MC_POST_SLOT_RENDER }, function(self, esp)
    local v = r32(self + E_VARIANT)
    local at = r32(esp + 4)
    local ox, oy = rf32(at), rf32(at + 4)
    if wants(M.MC_PRE_SLOT_RENDER, v) then
      local res = run(M.MC_PRE_SLOT_RENDER, v, slot_obj(self), Vector(ox, oy))
      if res == false then return true, 0 end
    end
    if wants(M.MC_POST_SLOT_RENDER) then return { ox, oy } end
  end, function(self, esp, eax, k)
    local v = r32(self + E_VARIANT)
    if k and wants(M.MC_POST_SLOT_RENDER, v) then run(M.MC_POST_SLOT_RENDER, v, slot_obj(self), Vector(k[1], k[2])) end
  end, { filter_off = E_VARIANT, post_if_kept = true, any_if_id = M.MC_POST_SLOT_RENDER })
  -- MC_PRE_SLOT_COLLISION (1240): (slot, collider, low) -> boolean or { Collide, SkipCollisionEffects }
  -- MC_POST_SLOT_COLLISION (1241): (slot, collider, low)
  on("Entity_Slot::HandleCollision", { M.MC_PRE_SLOT_COLLISION, M.MC_POST_SLOT_COLLISION }, function(self, esp)
    local v = r32(self + E_VARIANT)
    local want_pre = wants(M.MC_PRE_SLOT_COLLISION, v)
    local want_post = wants(M.MC_POST_SLOT_COLLISION)
    if not want_pre and not want_post then return end
    local collider_addr = r32(esp + 4)
    if collider_addr == 0 then return end
    local low = bool_at(esp + 8)
    local collider, ov
    if want_pre then
      collider = entity(collider_addr)
      if not collider then return end
      local skip
      skip, ov = decode_pre_collision(run(M.MC_PRE_SLOT_COLLISION, v, slot_obj(self), collider, low))
      if skip then return true, ov end
    end
    if ov ~= nil or wants(M.MC_POST_SLOT_COLLISION) then
      return { collider_addr, low, ov, collider }
    end
  end, function(self, esp, eax, k)
    if not k then return end
    local v = r32(self + E_VARIANT)
    if wants(M.MC_POST_SLOT_COLLISION, v) then
      local collider = k[4] or entity(k[1])
      if collider then run(M.MC_POST_SLOT_COLLISION, v, slot_obj(self), collider, k[2]) end
    end
    if k[3] ~= nil then return k[3] end
  end, { filter_off = E_VARIANT, post_if_kept = true, any_if_id = M.MC_POST_SLOT_COLLISION })
end

------------------------------------------------------------------------------
-- level, room, game
------------------------------------------------------------------------------
-- MC_PRE_CHANGE_ROOM (1061): (targetRoomIdx, dimension) -> a table {roomIdx, dimension}: there instead
--   Level::ChangeRoom(roomIdx, dimension), ret 8
on("Level::ChangeRoom", { M.MC_PRE_CHANGE_ROOM }, function(self, esp)
  local res = run(M.MC_PRE_CHANGE_ROOM, nil, ri32(esp + 4), ri32(esp + 8))
  if type(res) == "table" then
    if mathtype(res[1]) == "integer" then w32(esp + 4, res[1] & 0xffffffff) end
    if mathtype(res[2]) == "integer" then w32(esp + 8, res[2] & 0xffffffff) end
  end
end, nil)

-- MC_POST_ROOM_TRIGGER_CLEAR (1143): (playSound).  Room::TriggerClear(bool), ret 4
on("Room::TriggerClear", { M.MC_POST_ROOM_TRIGGER_CLEAR }, function(self, esp)
  return { bool_at(esp + 4) }
end, function(self, esp, eax, k)
  if k then run(M.MC_POST_ROOM_TRIGGER_CLEAR, nil, k[1]) end
end)

-- MC_PRE_UPDATE (1026): () -> true: the game does not update this frame.  Game::Update()
on("Game::Update", { M.MC_PRE_UPDATE }, function()
  if run(M.MC_PRE_UPDATE, nil) == true then return true, 0 end
end, nil)

-- MC_POST_BOSS_INTRO_SHOW (1270): (bossId1, bossId2).  RoomTransition::StartBossIntro(boss1, boss2), ret 8
on("RoomTransition::StartBossIntro", { M.MC_POST_BOSS_INTRO_SHOW }, function(self, esp)
  return { ri32(esp + 4), ri32(esp + 8) }
end, function(self, esp, eax, k)
  if k then run(M.MC_POST_BOSS_INTRO_SHOW, nil, k[1], k[2]) end
end)

-- MC_POST_SAVESLOT_LOAD (1470): (saveSlot, isSlotSelected, rawSlot)
--   Manager::SetSaveSlot(slot), ret 4 -- the game selects a save slot (1..3; 0 stands for the first)
-- Round 112: always armed. What the slot's file says of a mod's achievements is
-- read first (REPENTOGON reads its achievements<slot>.json in its own SetSaveSlot
-- hook, before the callback's), and what the callback's functions change is
-- written to the file once, after them (Fiend Folio syncs its 200-odd there).
on("Manager::SetSaveSlot", { M.MC_POST_SAVESLOT_LOAD, T.ALWAYS }, function(self, esp)
  return { r32(esp + 4) }
end, function(self, esp, eax, k)
  if not k then return end
  local raw = k[1]
  T.save_slot = raw == 0 and 1 or raw
  local function go()
    if T.achievements_load then T.achievements_load() end
    if listening[M.MC_POST_SAVESLOT_LOAD] then run(M.MC_POST_SAVESLOT_LOAD, nil, T.save_slot, true, raw) end
  end
  if T.achievements_batch then T.achievements_batch(go) else go() end
end)

-- MC_POST_NPC_MORPH (1214): (npc, the type, variant and subtype it had before)
--   Entity_NPC::Morph(type, variant, subtype, championColor), ret 0x10
on("Entity_NPC::Morph", { M.MC_POST_NPC_MORPH }, function(self)
  return { r32(self + E_TYPE), r32(self + E_VARIANT), r32(self + E_SUBTYPE) }
end, function(self, esp, eax, k)
  if k then run(M.MC_POST_NPC_MORPH, nil, wrap("EntityNPC", self), k[1], k[2], k[3]) end
end)

-- MC_POST_GRID_ENTITY_SPAWN (1101): (grid entity), param = its type.  GridEntity::Init(seed), ret 4
on("GridEntity::Init", { M.MC_POST_GRID_ENTITY_SPAWN }, nil, function(self)
  local g = wrap("GridEntity", self)
  if g then run(M.MC_POST_GRID_ENTITY_SPAWN, g:GetType(), g) end
end)

------------------------------------------------------------------------------
-- status effects
------------------------------------------------------------------------------
-- MC_PRE_STATUS_EFFECT_APPLY (1465): (status, entity, source, duration), param = status -> false: not applied
-- MC_POST_STATUS_EFFECT_APPLY (1466): the same, after it was applied
-- Every Entity::Add<Status> takes (const EntityRef& source, int duration, ...): [esp+4] the source, [esp+8]
-- the duration; AddKnockback has the push direction second and the duration third.
local SE = rawget(_G, "StatusEffect")
if type(SE) == "table" and M.MC_PRE_STATUS_EFFECT_APPLY and M.MC_POST_STATUS_EFFECT_APPLY then
  local PRE, POST = M.MC_PRE_STATUS_EFFECT_APPLY, M.MC_POST_STATUS_EFFECT_APPLY
  local function status(fname, id, duration_at)
    if id == nil then return end
    on(fname, { PRE, POST }, function(self, esp)
      if not (wants(PRE, id) or wants(POST, id)) then return end
      local e = entity(self)
      local source, duration = ref_copy(r32(esp + 4)), ri32(esp + duration_at)
      if wants(PRE, id) and run(PRE, id, id, e, source, duration) == false then return true, 0 end
      return { e, source, duration }
    end, function(self, esp, eax, k)
      if k and wants(POST, id) then run(POST, id, id, k[1], k[2], k[3]) end
    end)
  end
  status("Entity::AddPoison", SE.POISON, 8)
  status("Entity::AddFreeze", SE.FREEZE, 8)
  status("Entity::AddBurn", SE.BURN, 8)
  status("Entity::AddCharmed", SE.CHARMED, 8)
  status("Entity::AddConfusion", SE.CONFUSION, 8)
  status("Entity::AddFear", SE.FEAR, 8)
  status("Entity::AddMidasFreeze", SE.MIDAS_FREEZE, 8)
  status("Entity::AddShrink", SE.SHRINK, 8)
  status("Entity::AddSlowing", SE.SLOWING, 8)
  status("Entity::AddKnockback", SE.KNOCKBACK, 12)
end

-- MC_EVALUATE_TEAR_HIT_PARAMS (1490): (player, tearParams, weaponType, damageScale, tearDisplacement, source),
--   param = player type. The TearParams is the one the game is about to use; a function changes it in place.
--   TearParams Entity_Player::GetTearHitParams(weaponType, damageScale, tearDisplacement, source): the result
--   comes back through a hidden first argument, and EAX points at it.
on("Entity_Player::GetTearHitParams", { M.MC_EVALUATE_TEAR_HIT_PARAMS }, function(self, esp)
  return { ri32(esp + 8), rf32(esp + 12), ri32(esp + 16), r32(esp + 20) }
end, function(self, esp, eax, k)
  if not k or eax == 0 then return end
  local p = player(self)
  run(M.MC_EVALUATE_TEAR_HIT_PARAMS, p:GetPlayerType(), p, wrap("TearParams", eax), k[1], k[2], k[3], entity(k[4]))
end)

-- MC_POST_ACHIEVEMENT_UNLOCK (1476): (achievement), param = achievement -- one of the game's own, when
--   PersistentGameData::TryUnlock(id) answers that it was locked until now. A mod's achievements are the
--   layer's own (api_data.lua), which fires the callback itself.
-- Round 112: always armed. The game's TryUnlock has no upper bound (0x00929a37 `cmp byte
-- [edi+esi+0x38], 0`, 0x00929a44 `mov byte [edi+esi+0x38], 1`): asked for a mod's achievement
-- (0x282 and up) it would set a byte past the game's achievements, in the event counters at
-- +0x2bc. Such a call is answered here instead, by the layer's own TryUnlock (nothing while the
-- data is read-only, the byte at +1, which the game's own tests first, 0x00929a2a).
on("PersistentGameData::TryUnlock", { M.MC_POST_ACHIEVEMENT_UNLOCK, T.ALWAYS }, function(self, esp)
  local id = ri32(esp + 4)
  if T.unlock_modded and id >= T.GAME_ACHIEVEMENTS then
    if r8(self + 1) ~= 0 then return true, 0 end
    return true, T.unlock_modded(id) and 1 or 0
  end
  return { id }
end, function(self, esp, eax, k)
  if k and (eax & 0xff) ~= 0 then
    if T.achievement_apply then T.achievement_apply(k[1]) end
    if listening[M.MC_POST_ACHIEVEMENT_UNLOCK] then run(M.MC_POST_ACHIEVEMENT_UNLOCK, k[1], k[1]) end
  end
end)

------------------------------------------------------------------------------
-- round 112: a mod's character locked by its achievement, in the character menu
------------------------------------------------------------------------------
-- The game draws a mod's character's page with every layer of the character's
-- menu sprite (players[type]+0x134, shared by a mod's characters: lab_ach.lua)
-- and lets it be started whatever it says (Menu_Character::UpdateRotations sets
-- [this+5] = 1 for a mod's entry, 0x0094d700; the input step starts a run only
-- with [this+5] set, 0x0094c613). REPENTOGON's RenderCustomCharacterMenu hook
-- shows the twelve item and stat layers and hides "Unlocked By" when the
-- character is unlocked, the other way round when not, and then clears the
-- menu's IsCharacterUnlocked ([this+5]). Here the same is done right after
-- UpdateRotations, every menu frame, for the selected entry: id [this+0x10] from
-- 0x12 up is entry id-0x12 of the mod character map (0x00c79884, {normal,
-- tainted} pairs), the tainted one while the tainted page is shown ([this+0xdb4]
-- != 0) -- the page render's own reading, 0x0094bc41..0x0094bc58.
local w8 = B.w8
local MENU_LAYERS = { "Item Name", "Item Name 2", "Item Name 3", "Item Icon", "Item Icon 2", "Item Icon 3",
                      "Power Stat", "Speed Stat", "Life Stat", "Power Icon", "Speed Icon", "Life Icon" }
-- a sprite's layer states (rgon.lua's layout: an array at +0x7c of 0xa0-byte states,
-- count at +0x80, each pointing back at its sprite (+4) and at its layer's record,
-- whose name is at +8; visible at +0x74), by name, found once per sprite
local layer_cache = {}
local function layer_states(spr)
  local n, base = r32(spr + 0x80), r32(spr + 0x7c)
  local c = layer_cache[spr]
  if c and c.n == n and c.base == base then return c end
  c = { n = n, base = base, by = {} }
  if n > 0 and n <= 64 and base ~= 0 and r32(base + 4) == spr then
    for i = 0, n - 1 do
      local l = base + i * 0xa0
      c.by[B.stdstr(r32(l) + 8)] = l
    end
  end
  layer_cache[spr] = c
  return c
end
T.menu_layer_states = layer_states
local MOD_MAP, MOD_MAP_END = 0x00c79884, 0x00c79888
local function menu_page(menu)
  local sel = ri32(menu + 0x10)
  if sel < 0x12 then return nil end
  local at = r32(MOD_MAP) + (sel - 0x12) * 8
  if at + 8 > r32(MOD_MAP_END) then return nil end
  return ri32(at + (r32(menu + 0xdb4) ~= 0 and 4 or 0))
end
T.menu_page = menu_page
function T.menu_character_update(menu)
  if T.achievements_built and not T.achievements_built() then T.achievements_ready() end
  local pt = menu_page(menu)
  local cfg = pt and T.player_config and T.player_config(pt)
  if not cfg then return end
  local open = T.character_unlocked(pt)
  local spr = r32(cfg + 0x134)
  if spr ~= 0 then
    local by = layer_states(spr).by
    for i = 1, #MENU_LAYERS do
      local l = by[MENU_LAYERS[i]]
      if l then w8(l + 0x74, open and 1 or 0) end
    end
    local u = by["Unlocked By"]
    if u then w8(u + 0x74, open and 0 or 1) end
  end
  if not open then w8(menu + 5, 0) end
end
on("Menu_Character::UpdateRotations", { T.ALWAYS }, nil, function(self)
  if T.character_unlocked then T.menu_character_update(self) end
end)

------------------------------------------------------------------------------
-- round h2: more of what Fiend Folio listens on
------------------------------------------------------------------------------
-- Every `this` or argument these hooks take for a game object is checked first:
-- an entity by its class's virtual table (this build's, through RTTI:
-- tools/vtables.py, the "vt" rows of tools/hook_table.py), anything else by a
-- field that points back. A wrong one is said once per function, in the game's
-- log, and the call goes on as if nobody listened.
local r16, call, alloc, free = B.r16, B.call, B.alloc, B.free
local VTABLE = {
  Entity = 0x00b6730c, EntityPlayer = 0x00b6bdd0, EntityNPC = 0x00b67468, EntityPickup = 0x00b67f24,
  EntityTear = 0x00b64eac, EntityFamiliar = 0x00b6491c, EntityEffect = 0x00b63bdc, EntityBomb = 0x00b670f4,
  EntityLaser = 0x00b7cd40, EntityKnife = 0x00b7cb4c, EntityProjectile = 0x00b64990, Slot = 0x00b64c50,
}
local ANY_ENTITY = {}
for _, v in pairs(VTABLE) do ANY_ENTITY[v] = true end
T.VTABLE = VTABLE
local told = {}
local function wrong(what, a)
  if told[what] then return end
  told[what] = true
  log(string.format("api_hooks: %s was handed 0x%08x, which is not what it should be; the call goes on unwatched", what, a))
end
local function vt_of(a)
  if mathtype(a) ~= "integer" or a < 0x1000 then return nil end
  local ok, v = pcall(r32, a)
  return ok and v or nil
end
-- a Lua object of class `cls` for the entity at `a` (nil for 0), or false when it is not one
local function as(cls, a, what)
  if a == 0 then return nil end
  if vt_of(a) == VTABLE[cls] then return wrap(cls, a) end
  wrong(what, a)
  return false
end
local function any_entity(a, what)
  if a == 0 then return nil end
  if ANY_ENTITY[vt_of(a)] then return entity(a) end
  wrong(what, a)
  return false
end
local function signed(v) return v >= 0x80000000 and v - 0x100000000 or v end

-- An ItemConfig item handed over by address: the game's own object for it, found
-- by its ID (+4, the Lua registration's data member) among the collectibles, the
-- trinkets and the null items, and taken only when it is that very address.
local CONFIG = Isaac.GetItemConfig()
local GETTERS = { "GetCollectible", "GetTrinket", "GetNullItem" }
local function call_config_getter(g, id) return CONFIG[g](CONFIG, id) end
local function item_at(a, what)
  if a == 0 then return nil end
  local ok, id = pcall(ri32, a + 4)
  if ok then
    for i = 1, #GETTERS do
      local ok2, it = pcall(call_config_getter, GETTERS[i], id)
      if ok2 and it ~= nil and ptr(it) == a then return it end
    end
  end
  wrong(what, a)
  return false
end

-- REPENTOGON matches an ItemConfig item given as a callback's parameter by the
-- object it stands for (main_ex.lua turns both into GetPtrHash), so a mod's
-- `AddCallback(MC_POST_PLAYER_ADD_EFFECT, f, itemConfig:GetCollectible(x))`
-- runs for that item. The same here, by address. The first answer ends the run.
local call_one = T.rules and T.rules.call or function(id, cb, ...)
  local ok, ret = pcall(cb.Function, cb.Mod, ...)
  if ok then return ret end
end
local function run_item(id, item, ...)
  if not listening[id] then return nil end
  local want = item and ptr(item)
  for _, cb in ipairs(GetCallbacks(id)) do
    local p = cb.Param
    local hit = p == nil or p == -1 or p == false
    if not hit and type(p) == "userdata" and want then
      local ok, pp = pcall(ptr, p)
      hit = ok and pp == want
    end
    if hit then
      local ret = call_one(id, cb, ...)
      if ret ~= nil then return ret end
    end
  end
  return nil
end
local function ids(...)                         -- the callbacks' numbers, those enums_ex.lua has
  local out = {}
  for _, id in ipairs({ ... }) do if id then out[#out + 1] = id end end
  return out
end
local function bitset_at(a) return BitSet128(r32(a) | (r32(a + 4) << 32), r32(a + 8) | (r32(a + 12) << 32)) end
local function put_bitset(a, bs)
  local l, h = bs.l, bs.h
  w32(a, l & 0xffffffff) w32(a + 4, (l >> 32) & 0xffffffff) w32(a + 8, h & 0xffffffff) w32(a + 12, (h >> 32) & 0xffffffff)
end
local function check_vector(v) return v.X + v.Y end
local function check_bitset(v) return v.l | v.h end
local function check_coop_ghost(p) return p:IsCoopGhost() end
local function desc_matches_addr(d, a) return ptr(Game():GetLevel():GetRoomByIdx(d.SafeGridIndex, -1)) == a end
local function is_vector(v) return type(v) == "userdata" and pcall(check_vector, v) end
local function is_bitset(v) return type(v) == "userdata" and pcall(check_bitset, v) end

-- MC_POST_TRIGGER_COLLECTIBLE_REMOVED (1095): (player, item, removeFromPlayerForm, wispOrInnate), param = item
--   Entity_Player::TriggerCollectibleRemoved(item) 0x0078ff90, ret 4 (slot 80), after it.
--   Who called tells the two flags, as REPENTOGON's two patches do: from RemoveCollectible (return address
--   0x0078fc45) removeFromPlayerForm is RemoveCollectible's fourth argument, kept while it runs (slot 60,
--   ret 0x10); from RecomputeWispCollectibles (0x007d7b5f) it is a wisp's item; from anywhere else neither.
do
  local FROM_REMOVE, FROM_WISPS = 0x0078fc45, 0x007d7b5f
  local removing = {}
  local id = M.MC_POST_TRIGGER_COLLECTIBLE_REMOVED
  if id then
    on("Entity_Player::RemoveCollectible", { id }, function(self, esp)
      removing[#removing + 1] = bool_at(esp + 16)
      return { #removing }
    end, function(self, esp, eax, k)
      if k then for i = #removing, k[1], -1 do removing[i] = nil end end
    end)
    on("Entity_Player::TriggerCollectibleRemoved", { id }, function(self, esp)
      local item = ri32(esp + 4)
      if not wants(id, item) then return end
      local p = as("EntityPlayer", self, "Entity_Player::TriggerCollectibleRemoved")
      if not p then return end
      local back, form, wisp = r32(esp), false, false
      if back == FROM_REMOVE then form = removing[#removing] or false elseif back == FROM_WISPS then wisp = true end
      return { p, item, form, wisp }
    end, function(self, esp, eax, k)
      if k then run(id, k[2], k[1], k[2], k[3], k[4]) end
    end, { post_if_kept = true })
  end
end

-- MC_PRE_ROOM_EXIT (1043): (player, newLevel), before Entity_Player::TriggerRoomExit(bool) 0x007a6680, ret 4
--   (slot 81). Game::ChangeRoom calls it for each player with 0; 0x009bd150 with 1.
if M.MC_PRE_ROOM_EXIT then
  on("Entity_Player::TriggerRoomExit", { M.MC_PRE_ROOM_EXIT }, function(self, esp)
    local p = as("EntityPlayer", self, "Entity_Player::TriggerRoomExit")
    if p then run(M.MC_PRE_ROOM_EXIT, nil, p, bool_at(esp + 4)) end
  end, nil)
end

-- MC_PLAYER_INIT_POST_LEVEL_INIT_STATS (1042): (player), param = player type, after
--   Entity_Player::InitPostLevelInitStats() 0x007bc740 (slot 82): the character's starting cards, pills,
--   trinkets and pocket item have been given.
if M.MC_PLAYER_INIT_POST_LEVEL_INIT_STATS then
  on("Entity_Player::InitPostLevelInitStats", { M.MC_PLAYER_INIT_POST_LEVEL_INIT_STATS }, nil, function(self)
    local p = as("EntityPlayer", self, "Entity_Player::InitPostLevelInitStats")
    if p then run(M.MC_PLAYER_INIT_POST_LEVEL_INIT_STATS, p:GetPlayerType(), p) end
  end)
end

-- MC_PRE_PLAYERHUD_RENDER_ACTIVE_ITEM (1119) / MC_POST_ (1079):
--   (player, slot, offset, alpha, scale, chargeBarOffset), param = the item in that slot
--   PlayerHUD::RenderActiveItem(slot, const Vector& pos, layout, float size, float alpha, bool) 0x008453c0,
--   ret 0x18 (slot 83). `this` is one of the HUD's eight 0x6dc-byte player slots (api_more.lua): it must
--   lie on that grid and hold the HUD (+4), its own index (+8) and a player (+0).
--   PRE -> true: not drawn. A table (HideItem, HideOutline, HideChargeBar, CropOffset) changes the drawing
--   inside the function in REPENTOGON; here it is accepted and does nothing (said once).
--   The offsets are REPENTOGON's: the schoolbag slot (1) is drawn at half size; the charge bar is 34 to the
--   right (-2 for the schoolbag, 38 for the first player's Esau) and 17 down, times the size. REPENTOGON
--   also moves both by a few pixels when a book is drawn under the item; that is not done here.
do
  local PRE, POST = M.MC_PRE_PLAYERHUD_RENDER_ACTIVE_ITEM, M.MC_POST_PLAYERHUD_RENDER_ACTIVE_ITEM
  local SLOT_SIZE, said_table = 0x6dc, false
  if PRE and POST then
    -- Reuse completed snapshots. A nested draw cannot reuse the outer
    -- draw's arguments until its after handler has finished with them.
    local spare
    on("PlayerHUD::RenderActiveItem", { PRE, POST }, function(self, esp)
      local hud = ptr(Game():GetHUD())
      local off = self - hud
      local index = off // SLOT_SIZE
      if hud == 0 or off < 0 or off % SLOT_SIZE ~= 0 or index > 7 or r32(self + 4) ~= hud or r16(self + 8) ~= index then
        wrong("PlayerHUD::RenderActiveItem", self)
        return
      end
      local p = as("EntityPlayer", r32(self), "PlayerHUD::RenderActiveItem (its player)")
      if not p then return end
      local okg, ghost = pcall(check_coop_ghost, p)
      if okg and ghost then return end
      local slot = ri32(esp + 4)
      local item = (slot >= 0 and slot <= 3) and p:GetActiveItem(slot) or 0
      -- The body can register POST even when neither callback matches on
      -- entry. Keep scalar coordinates and only make vectors for a listener.
      local layout, size, alpha = ri32(esp + 12), rf32(esp + 16), rf32(esp + 20)
      local pos = r32(esp + 8)
      local x, y = rf32(pos), rf32(pos + 4)
      local scale = slot == 1 and size * 0.5 or size
      local bx, by = x, y + 17 * scale
      if not (index == 4 and layout == 1) then
        bx = bx + (slot == 1 and -2 or 34) * scale
      elseif slot == 1 then
        bx = bx + 38 * scale
      end
      if listening[PRE] and wants(PRE, item) then
        local res = run(PRE, item, p, slot, Vector(x, y), alpha, scale, Vector(bx, by))
        if res == true then return true, 0 end
        if type(res) == "table" and not said_table then
          said_table = true
          log("accepted, not supported in the browser: a table returned from MC_PRE_PLAYERHUD_RENDER_ACTIVE_ITEM (the item is drawn as usual)")
        end
      end
      local k = spare or {}
      spare = k.next
      k.next = nil
      k.item, k.player, k.slot, k.alpha, k.scale = item, p, slot, alpha, scale
      k.x, k.y, k.bx, k.by = x, y, bx, by
      return k
    end, function(self, esp, eax, k)
      if not k then return end
      if listening[POST] and wants(POST, k.item) then
        run(POST, k.item, k.player, k.slot, Vector(k.x, k.y), k.alpha, k.scale, Vector(k.bx, k.by))
      end
      k.player, k.next = nil, spare
      spare = k
    end, { post_if_kept = true })
  end
end

-- MC_PRE_RENDER (1135): (), before Manager::Render() 0x009555c0 (slot 84), once per frame drawn
if M.MC_PRE_RENDER then
  on("Manager::Render", { M.MC_PRE_RENDER }, function() run(M.MC_PRE_RENDER, nil) end, nil)
end

-- MC_POST_PLAYER_ADD_EFFECT (1273): (player, item, addCostume, count), param = item
-- MC_POST_ROOM_ADD_EFFECT (1274): (item), param = item
--   after TemporaryEffects::AddEffect(TemporaryEffect* effect, bool addCostume, int count) 0x00930220,
--   ret 0xc (slot 85), when it did something: not disabled (+0x11), a count, an item (effect+0).
--   Whose effects: a player's are at player+0x1508 (GetEffects, reg 0x004361c0: `lea eax, [ecx+0x1508]`)
--   and point back at it (+0x14); the room's are at room+0x7310 (Room::Init clears them there).
do
  local PL, RM = M.MC_POST_PLAYER_ADD_EFFECT, M.MC_POST_ROOM_ADD_EFFECT
  local list = ids(PL, RM)
  if #list > 0 then
    on("TemporaryEffects::AddEffect", list, function(self, esp)
      if r8(self + 0x11) ~= 0 then return end
      local count = ri32(esp + 12)
      local effect = r32(esp + 4)
      if count == 0 or effect == 0 or r32(effect) == 0 then return end
      local owner = r32(self + 0x14)
      if owner ~= 0 then
        if not (PL and listening[PL]) then return end
        if owner + 0x1508 ~= self then wrong("TemporaryEffects::AddEffect (its player)", self) return end
        local p = as("EntityPlayer", owner, "TemporaryEffects::AddEffect (its player)")
        local it = p and item_at(r32(effect), "TemporaryEffects::AddEffect (the item)")
        if not it then return end
        return { p, it, bool_at(esp + 8), count }
      end
      if RM and listening[RM] and self == ptr(Game():GetRoom()) + 0x7310 then
        local it = item_at(r32(effect), "TemporaryEffects::AddEffect (the item)")
        if it then return { false, it } end
      end
    end, function(self, esp, eax, k)
      if not k then return end
      if k[1] then run_item(PL, k[2], k[1], k[2], k[3], k[4]) else run_item(RM, k[2], k[2]) end
    end)
  end
end

-- MC_POST_PLAYER_TRIGGER_EFFECT_REMOVED (1268): (player, item, count), param = item
--   after Entity_Player::TriggerEffectRemoved(item, count) 0x00793970, ret 8 (slot 86): the player's
--   effects lost `count` of that item's (TemporaryEffects' removal 0x009303f0 calls it on its _player).
if M.MC_POST_PLAYER_TRIGGER_EFFECT_REMOVED then
  local id = M.MC_POST_PLAYER_TRIGGER_EFFECT_REMOVED
  on("Entity_Player::TriggerEffectRemoved", { id }, function(self, esp)
    local p = as("EntityPlayer", self, "Entity_Player::TriggerEffectRemoved")
    local it = p and item_at(r32(esp + 4), "Entity_Player::TriggerEffectRemoved (the item)")
    if it then return { p, it, ri32(esp + 8) } end
  end, function(self, esp, eax, k)
    if k then run_item(id, k[2], k[1], k[2], k[3]) end
  end)
end

-- MC_PLAYER_GET_ACTIVE_MAX_CHARGE (1072): (item, player, varData, currentMax), param = item -> an integer
--   Entity_Player::GetActiveMaxCharge(item, varData, a word nobody reads) 0x007911f0, ret 0xc (slot 87)
-- MC_PLAYER_GET_ACTIVE_MIN_USABLE_CHARGE (1073): (slot, player, currentMin), param = the slot's item
--   Entity_Player::GetActiveMinUsableCharge(slot) 0x00791380, ret 4 (slot 88)
-- Both answer a value the game has just worked out; an integer from the callbacks replaces it (not below 0).
if M.MC_PLAYER_GET_ACTIVE_MAX_CHARGE then
  local id = M.MC_PLAYER_GET_ACTIVE_MAX_CHARGE
  on("Entity_Player::GetActiveMaxCharge", { id }, function(self, esp)
    local item = ri32(esp + 4)
    if item == 0 or not wants(id, item) then return end
    local p = as("EntityPlayer", self, "Entity_Player::GetActiveMaxCharge")
    if p then return { p, item, ri32(esp + 8) } end
  end, function(self, esp, eax, k)
    if not k then return end
    local cur = signed(eax)
    local res = run(id, k[2], k[2], k[1], k[3], cur)
    if mathtype(res) == "integer" and res ~= cur then return math.max(res, 0) end
  end, { post_if_kept = true })
end
if M.MC_PLAYER_GET_ACTIVE_MIN_USABLE_CHARGE then
  local id = M.MC_PLAYER_GET_ACTIVE_MIN_USABLE_CHARGE
  on("Entity_Player::GetActiveMinUsableCharge", { id }, function(self, esp)
    local slot = ri32(esp + 4)
    if slot < 0 or slot > 3 then return end
    local p = as("EntityPlayer", self, "Entity_Player::GetActiveMinUsableCharge")
    if p then return { p, slot } end
  end, function(self, esp, eax, k)
    if not k then return end
    local item = k[1]:GetActiveItem(k[2])
    if item == 0 then return end
    local cur = signed(eax)
    local res = run(id, item, k[2], k[1], cur)
    if mathtype(res) == "integer" and res ~= cur then return math.max(res, 0) end
  end)
end

-- MC_PRE_NEW_ROOM (1200): (room, descriptor), before Room::Init(int, RoomDescriptor*) 0x007f2800, ret 8
--   (slot 89). `this` must be the game's room; the descriptor must be the level's own for that room
--   (GetRoomByIdx of its grid index answers the same address) or it is not handed over.
if M.MC_PRE_NEW_ROOM then
  on("Room::Init", { M.MC_PRE_NEW_ROOM }, function(self, esp)
    local room = Game():GetRoom()
    if ptr(room) ~= self then wrong("Room::Init", self) return end
    local a = r32(esp + 8)
    local desc
    if a ~= 0 then
      local d = wrap("RoomDescriptor", a)
      local ok, same = pcall(desc_matches_addr, d, a)
      if ok and same then desc = d else wrong("Room::Init (the descriptor)", a) end
    end
    run(M.MC_PRE_NEW_ROOM, nil, room, desc)
  end, nil)
end

-- MC_PRE_LEVEL_INIT (1060): (), before Level::Init(bool) 0x00744940, ret 4 (slot 90); `this` is the level
if M.MC_PRE_LEVEL_INIT then
  on("Level::Init", { M.MC_PRE_LEVEL_INIT }, function(self)
    if ptr(Game():GetLevel()) ~= self then wrong("Level::Init", self) return end
    run(M.MC_PRE_LEVEL_INIT, nil)
  end, nil)
end

-- MC_PRE_APPLY_TEARFLAG_EFFECTS (1277) / MC_POST_ (1278): (npc, position, tearFlags, source, damage),
--   param = the source's type. Entity_Tear::ApplyTearFlagEffects 0x0067af60 (slot 91) is static with the
--   entity in ECX, &position in EDX, then the flags (16 bytes), the source and the damage on the stack;
--   its caller cleans up. As in REPENTOGON: nothing for an entity that is not an NPC, nor when the game's
--   own first test says the NPC ignores this source (IgnoreEffectFromFriendly 0x006acd10, ret 4, which
--   the function calls at 0x0067afbb). PRE -> false: no effect; a table: Position, TearFlags, Damage.
--   A new position is written where EDX points and put back afterwards.
do
  local PRE, POST = M.MC_PRE_APPLY_TEARFLAG_EFFECTS, M.MC_POST_APPLY_TEARFLAG_EFFECTS
  local IGNORES = 0x006acd10
  local list = ids(PRE, POST)
  if #list > 0 then
    on("Entity_Tear::ApplyTearFlagEffects", list, function(self, esp, edx)
      if vt_of(self) ~= VTABLE.EntityNPC or edx == 0 then return end
      local src = r32(esp + 20)
      local source = any_entity(src, "Entity_Tear::ApplyTearFlagEffects (the source)")
      if source == false then return end
      local param = src ~= 0 and r32(src + E_TYPE) or nil
      -- The entry test at 0x0067afbb precedes AddCharmed at 0x0067b5c9.
      -- A retained snapshot means this source passed, even for POST alone.
      local ref = source and EntityRef(source)
      if ref and (call(IGNORES, self, ptr(ref)) & 0xff) ~= 0 then return end
      if PRE and wants(PRE, param) then
        local npc = wrap("EntityNPC", self)
        local pos, flags, damage = vec_at(edx), bitset_at(esp + 4), rf32(esp + 24)
        local keep
        local res = run(PRE, param, npc, Vector(pos.X, pos.Y), flags, source, damage)
        if res == false then return true, 0 end
        if type(res) == "table" then
          if type(res.Damage) == "number" then damage = math.max(res.Damage, 0.0) wf32(esp + 24, damage) end
          if is_bitset(res.TearFlags) then flags = res.TearFlags put_bitset(esp + 4, flags) end
          if is_vector(res.Position) then
            keep = { edx, r32(edx), r32(edx + 4) }
            pos = Vector(res.Position.X, res.Position.Y)
            wf32(edx, pos.X) wf32(edx + 4, pos.Y)
          end
        end
        return { true, npc, pos, flags, source, damage, param, keep }
      end
      return { false, rf32(edx), rf32(edx + 4), r32(esp + 4), r32(esp + 8), r32(esp + 12), r32(esp + 16), source, rf32(esp + 24), param }
    end, function(self, esp, eax, k)
      if not k then return end
      if k[1] then
        if k[8] then w32(k[8][1], k[8][2]) w32(k[8][1] + 4, k[8][3]) end
        if POST and listening[POST] then run(POST, k[7], k[2], k[3], k[4], k[5], k[6]) end
      elseif POST and listening[POST] and wants(POST, k[10]) then
        local flags = BitSet128(k[4] | (k[5] << 32), k[6] | (k[7] << 32))
        run(POST, k[10], wrap("EntityNPC", self), Vector(k[2], k[3]), flags, k[8], k[9])
      end
    end, { post_if_kept = true })
  end
end

-- MC_PRE_PLAYER_TRIGGER_ROOM_CLEAR (1069) -> false: the player's room-clear effects are skipped;
-- MC_POST_PLAYER_TRIGGER_ROOM_CLEAR (1138): (player), param = player variant.
--   Entity_Player::TriggerRoomClear() 0x007a8fd0 (slot 92), called per player when the room is cleared.
do
  local PRE, POST = M.MC_PRE_PLAYER_TRIGGER_ROOM_CLEAR, M.MC_POST_PLAYER_TRIGGER_ROOM_CLEAR
  local list = ids(PRE, POST)
  if #list > 0 then
    on("Entity_Player::TriggerRoomClear", list, function(self)
      if vt_of(self) ~= VTABLE.EntityPlayer then wrong("Entity_Player::TriggerRoomClear", self) return end
      local v = r32(self + E_VARIANT)
      if PRE and wants(PRE, v) then
        if run(PRE, v, wrap("EntityPlayer", self)) == false then return true, 0 end
      end
      return v
    end, function(self, esp, eax, v)
      if v ~= nil and POST and listening[POST] and wants(POST, v) then
        run(POST, v, wrap("EntityPlayer", self))
      end
    end, { post_if_kept = true })
  end
end

-- MC_POST_PLAYER_NEW_ROOM_TEMP_EFFECTS (1077): (player), param = player type, after
--   Entity_Player::TriggerNewRoom_TemporaryEffects() 0x007a8350 (slot 93)
if M.MC_POST_PLAYER_NEW_ROOM_TEMP_EFFECTS then
  local id = M.MC_POST_PLAYER_NEW_ROOM_TEMP_EFFECTS
  on("Entity_Player::TriggerNewRoom_TemporaryEffects", { id }, nil, function(self)
    local p = as("EntityPlayer", self, "Entity_Player::TriggerNewRoom_TemporaryEffects")
    if p then run(id, p:GetPlayerType(), p) end
  end)
end

-- MC_POST_PLAYER_NEW_LEVEL (1078): (player, fromPlayerUpdate, postLevelInitFinished), param = player type,
--   after Entity_Player::TriggerNewStage(bool) 0x007a4ba0, ret 4 (slot 94). postLevelInitFinished is the
--   player's byte at +0x1824: InitPostLevelInitStats sets it to 1 as it ends (0x007bea6e), Entity_Player::
--   Update runs InitPostLevelInitStats while it is 0 (0x00782d5b), and TriggerNewStage reads it (0x007a4fdc)
--   (REPENTOGON has it at 0x1810: this stretch of the player has moved by 20, api_player.lua).
if M.MC_POST_PLAYER_NEW_LEVEL then
  local id = M.MC_POST_PLAYER_NEW_LEVEL
  on("Entity_Player::TriggerNewStage", { id }, function(self, esp)
    local p = as("EntityPlayer", self, "Entity_Player::TriggerNewStage")
    if p then return { p, bool_at(esp + 4) } end
  end, function(self, esp, eax, k)
    if k then run(id, k[1]:GetPlayerType(), k[1], k[2], r8(self + 0x1824) ~= 0) end
  end)
end

-- MC_PRE_PLAYER_ADD_COSTUME (1281) -> an ItemConfig item: that costume instead; true: none.
-- MC_POST_PLAYER_ADD_COSTUME (1283): (item, player, itemStateOnly), param = item
--   Entity_Player::AddCostume(item, itemStateOnly) 0x0075d1d0, ret 8 (slot 19, reg)
-- MC_PRE_PLAYER_REMOVE_COSTUME (1282) -> true: kept. MC_POST_PLAYER_REMOVE_COSTUME (1284): (item, player)
--   Entity_Player::RemoveCostume(item) 0x0075d850, ret 4 (slot 20, reg)
-- No callback for a co-op baby, as in REPENTOGON (which also leaves a baby without the costume; the
-- game's own behaviour is kept here).
do
  local PRE, POST = M.MC_PRE_PLAYER_ADD_COSTUME, M.MC_POST_PLAYER_ADD_COSTUME
  local list = ids(PRE, POST)
  if #list > 0 then
    on("Entity_Player::AddCostume", list, function(self, esp)
      local p = as("EntityPlayer", self, "Entity_Player::AddCostume")
      if not p or p.Variant == 1 then return end
      local it = item_at(r32(esp + 4), "Entity_Player::AddCostume (the item)")
      if not it then return end
      local state = bool_at(esp + 8)
      if PRE and listening[PRE] then
        local res = run_item(PRE, it, it, p, state)
        if res == true then return true, 0 end
        if type(res) == "userdata" then
          local ok, a = pcall(ptr, res)
          if ok and a ~= 0 and item_at(a, "MC_PRE_PLAYER_ADD_COSTUME's answer") then
            w32(esp + 4, a)
            it = res
          end
        end
      end
      return { it, p, state }
    end, function(self, esp, eax, k)
      if k and POST and listening[POST] then run_item(POST, k[1], k[1], k[2], k[3]) end
    end)
  end
end
do
  local PRE, POST = M.MC_PRE_PLAYER_REMOVE_COSTUME, M.MC_POST_PLAYER_REMOVE_COSTUME
  local list = ids(PRE, POST)
  if #list > 0 then
    on("Entity_Player::RemoveCostume", list, function(self, esp)
      local p = as("EntityPlayer", self, "Entity_Player::RemoveCostume")
      if not p or p.Variant == 1 then return end
      local it = item_at(r32(esp + 4), "Entity_Player::RemoveCostume (the item)")
      if not it then return end
      if PRE and listening[PRE] and run_item(PRE, it, it, p) == true then return true, 0 end
      return { it, p }
    end, function(self, esp, eax, k)
      if k and POST and listening[POST] then run_item(POST, k[1], k[1], k[2]) end
    end)
  end
end

-- MC_POST_DISCHARGE_ACTIVE_ITEM (1140): (item, collectibleRemoved, player, slot), param = item, after
--   Entity_Player::DischargeActiveItem(slot, bool) 0x007ac7e0, ret 8 (slot 53, reg); the item is the
--   slot's after the call, as REPENTOGON reads it
if M.MC_POST_DISCHARGE_ACTIVE_ITEM then
  local id = M.MC_POST_DISCHARGE_ACTIVE_ITEM
  on("Entity_Player::DischargeActiveItem", { id }, function(self, esp)
    local slot = ri32(esp + 4)
    if slot < 0 or slot > 3 then return end
    local p = as("EntityPlayer", self, "Entity_Player::DischargeActiveItem")
    if p then return { p, slot, bool_at(esp + 8) } end
  end, function(self, esp, eax, k)
    if not k then return end
    local item = k[1]:GetActiveItem(k[2])
    run(id, item, item, k[3], k[1], k[2])
  end)
end

-- MC_PRE_OPEN_CHEST (1491) -> false: not opened (the function answers false). MC_POST_OPEN_CHEST (1492):
--   (pickup, player), param = pickup variant. Entity_Pickup::TryOpenChest(player) 0x006e6e40, ret 4
--   (slot 55, reg). The player may be absent (nil).
do
  local PRE, POST = M.MC_PRE_OPEN_CHEST, M.MC_POST_OPEN_CHEST
  local list = ids(PRE, POST)
  if #list > 0 then
    on("Entity_Pickup::TryOpenChest", list, function(self, esp)
      if vt_of(self) ~= VTABLE.EntityPickup then wrong("Entity_Pickup::TryOpenChest", self) return end
      local pl_addr = r32(esp + 4)
      if pl_addr ~= 0 and vt_of(pl_addr) ~= VTABLE.EntityPlayer then
        wrong("Entity_Pickup::TryOpenChest (the player)", pl_addr)
        return
      end
      local v = r32(self + E_VARIANT)
      local pickup, pl
      if PRE and wants(PRE, v) then
        pickup = wrap("EntityPickup", self)
        pl = pl_addr ~= 0 and wrap("EntityPlayer", pl_addr) or nil
        if run(PRE, v, pickup, pl) == false then return true, 0 end
      end
      return { pl_addr, v, pickup, pl }
    end, function(self, esp, eax, k)
      if k and POST and listening[POST] and wants(POST, k[2]) then
        local pickup = k[3] or wrap("EntityPickup", self)
        local pl = k[4] or (k[1] ~= 0 and wrap("EntityPlayer", k[1]) or nil)
        run(POST, k[2], pickup, pl)
      end
    end, { post_if_kept = true })
  end
end

-- MC_PRE_BOMB_DAMAGE (1291) / MC_POST_ (1275):
--   (position, damage, radius, lineCheck, source, tearFlags, damageFlags, damageSource), param = source type
--   Game::BombDamage(Vector* pos, float damage, float radius, bool lineCheck, Entity* source,
--   BitSet128 flags, u64 damageFlags, bool damageSource) 0x006ff2a0, ret 0x30 (slot 56, reg): the twelve
--   words add up to the 0x30 its `ret` pops, and the body takes [ebx+0x1c] as the flags (0x006ffc23).
--   PRE -> false: no explosion damage; a table: Position, Damage, Radius, TearFlags, DamageFlags.
-- MC_PRE_BOMB_TEARFLAG_EFFECTS (1292) / MC_POST_ (1276): (position, radius, tearFlags, source, radiusMult)
--   Game::BombTearflagEffects(Vector* pos, float radius, BitSet128 flags, Entity* source, float mult)
--   0x007009a0, ret 0x20 (slot 57, reg). PRE -> false; a table: Position, Radius, TearFlags, RadiusMult.
-- A new position goes into a vector of the layer's own for the call (the caller's stays as it was).
do
  local function new_pos(esp, v, hold)
    local a = alloc(8)
    if a == 0 then return end
    wf32(a, v.X) wf32(a + 4, v.Y)
    w32(esp + 4, a)
    hold[#hold + 1] = a
  end
  local PRE, POST = M.MC_PRE_BOMB_DAMAGE, M.MC_POST_BOMB_DAMAGE
  local list = ids(PRE, POST)
  if #list > 0 then
    on("Game::BombDamage", list, function(self, esp)
      local src = r32(esp + 20)
      if src ~= 0 and not ANY_ENTITY[vt_of(src)] then
        wrong("Game::BombDamage (the source)", src)
        return
      end
      local param = src ~= 0 and r32(src + E_TYPE) or nil
      if PRE and wants(PRE, param) then
        local source = src ~= 0 and entity(src) or nil
        local a = { vec_at(r32(esp + 4)), rf32(esp + 8), rf32(esp + 12), bool_at(esp + 16), source, bitset_at(esp + 24),
                    r32(esp + 40) | (r32(esp + 44) << 32), bool_at(esp + 48) }
        local hold = {}
        local res = run(PRE, param, Vector(a[1].X, a[1].Y), a[2], a[3], a[4], a[5], a[6], a[7], a[8])
        if res == false then return true, 0 end
        if type(res) == "table" then
          if is_vector(res.Position) then a[1] = Vector(res.Position.X, res.Position.Y) new_pos(esp, a[1], hold) end
          if type(res.Damage) == "number" then a[2] = math.max(res.Damage, 0.0) wf32(esp + 8, a[2]) end
          if type(res.Radius) == "number" then a[3] = math.max(res.Radius, 0.0) wf32(esp + 12, a[3]) end
          if is_bitset(res.TearFlags) then a[6] = res.TearFlags put_bitset(esp + 24, a[6]) end
          if mathtype(res.DamageFlags) == "integer" then
            a[7] = res.DamageFlags
            w32(esp + 40, a[7] & 0xffffffff) w32(esp + 44, (a[7] >> 32) & 0xffffffff)
          end
        end
        return { true, a, param, hold }
      end
      local paddr = r32(esp + 4)
      return { false, rf32(paddr), rf32(paddr + 4), rf32(esp + 8), rf32(esp + 12), bool_at(esp + 16), src,
               r32(esp + 24), r32(esp + 28), r32(esp + 32), r32(esp + 36),
               r32(esp + 40) | (r32(esp + 44) << 32), bool_at(esp + 48), param }
    end, function(self, esp, eax, k)
      if not k then return end
      if k[1] then
        for _, h in ipairs(k[4]) do free(h) end
        local a = k[2]
        if POST and listening[POST] then run(POST, k[3], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]) end
      elseif POST and listening[POST] and wants(POST, k[14]) then
        local source = k[7] ~= 0 and entity(k[7]) or nil
        local flags = BitSet128(k[8] | (k[9] << 32), k[10] | (k[11] << 32))
        run(POST, k[14], Vector(k[2], k[3]), k[4], k[5], k[6], source, flags, k[12], k[13])
      end
    end, { post_if_kept = true })
  end
end
do
  local function new_pos(esp, v, hold)
    local a = alloc(8)
    if a == 0 then return end
    wf32(a, v.X) wf32(a + 4, v.Y)
    w32(esp + 4, a)
    hold[#hold + 1] = a
  end
  local PRE, POST = M.MC_PRE_BOMB_TEARFLAG_EFFECTS, M.MC_POST_BOMB_TEARFLAG_EFFECTS
  local list = ids(PRE, POST)
  if #list > 0 then
    on("Game::BombTearflagEffects", list, function(self, esp)
      local src = r32(esp + 28)
      if src ~= 0 and not ANY_ENTITY[vt_of(src)] then
        wrong("Game::BombTearflagEffects (the source)", src)
        return
      end
      local param = src ~= 0 and r32(src + E_TYPE) or nil
      if PRE and wants(PRE, param) then
        local source = src ~= 0 and entity(src) or nil
        local a = { vec_at(r32(esp + 4)), rf32(esp + 8), bitset_at(esp + 12), source, rf32(esp + 32) }
        local hold = {}
        local res = run(PRE, param, Vector(a[1].X, a[1].Y), a[2], a[3], a[4], a[5])
        if res == false then return true, 0 end
        if type(res) == "table" then
          if is_vector(res.Position) then a[1] = Vector(res.Position.X, res.Position.Y) new_pos(esp, a[1], hold) end
          if type(res.Radius) == "number" then a[2] = math.max(res.Radius, 0.0) wf32(esp + 8, a[2]) end
          if is_bitset(res.TearFlags) then a[3] = res.TearFlags put_bitset(esp + 12, a[3]) end
          if type(res.RadiusMult) == "number" then a[5] = math.max(res.RadiusMult, 0.0) wf32(esp + 32, a[5]) end
        end
        return { true, a, param, hold }
      end
      local paddr = r32(esp + 4)
      return { false, rf32(paddr), rf32(paddr + 4), rf32(esp + 8),
               r32(esp + 12), r32(esp + 16), r32(esp + 20), r32(esp + 24), src, rf32(esp + 32), param }
    end, function(self, esp, eax, k)
      if not k then return end
      if k[1] then
        for _, h in ipairs(k[4]) do free(h) end
        local a = k[2]
        if POST and listening[POST] then run(POST, k[3], a[1], a[2], a[3], a[4], a[5]) end
      elseif POST and listening[POST] and wants(POST, k[11]) then
        local source = k[9] ~= 0 and entity(k[9]) or nil
        local flags = BitSet128(k[5] | (k[6] << 32), k[7] | (k[8] << 32))
        run(POST, k[11], Vector(k[2], k[3]), k[4], flags, source, k[10])
      end
    end, { post_if_kept = true })
  end
end

-- MC_PRE_LEVEL_SELECT (1104): (stage, stageType) -> a table {stage, stageType}: that one instead.
--   Level::SetStage(stage, type) 0x007466d0, ret 8 (slot 6, reg). The answer is checked as REPENTOGON does:
--   a stage of 1..14 (1..7 in greed mode), a type of 0, 1, 2, 4 or 5; anything else is said and ignored.
if M.MC_PRE_LEVEL_SELECT then
  local id = M.MC_PRE_LEVEL_SELECT
  on("Level::SetStage", { id }, function(self, esp)
    local res = run(id, nil, ri32(esp + 4), ri32(esp + 8))
    if type(res) ~= "table" then return end
    local stage, kind = res[1], res[2]
    local top = Game():IsGreedMode() and 7 or 14
    if #res ~= 2 or mathtype(stage) ~= "integer" or mathtype(kind) ~= "integer" or stage < 1 or stage > top
      or kind < 0 or kind == 3 or kind > 5 then
      Isaac.DebugString("MC_PRE_LEVEL_SELECT: invalid answer, ignored")
      return
    end
    w32(esp + 4, stage) w32(esp + 8, kind)
  end, nil)
end

-- MC_POST_FAMILIAR_FIRE_PROJECTILE (1252): (tear), param = familiar variant, after
--   Entity_Familiar::FireProjectile(const Vector& dir, bool) 0x00639750, ret 8 (slot 77, reg), which
--   answers the tear it fired (or nothing)
if M.MC_POST_FAMILIAR_FIRE_PROJECTILE then
  local id = M.MC_POST_FAMILIAR_FIRE_PROJECTILE
  on("Entity_Familiar::FireProjectile", { id }, nil, function(self, esp, eax)
    if eax == 0 or vt_of(self) ~= VTABLE.EntityFamiliar then return end
    local v = r32(self + E_VARIANT)
    if not wants(id, v) then return end
    local tear = as("EntityTear", eax, "Entity_Familiar::FireProjectile (what it answered)")
    if tear then run(id, v, tear) end
  end)
end

-- MC_POST_PLAYER_DROP_TRINKET (1144): (trinket, dropPos, player, isGolden, replaceTick, pickup),
--   param = the trinket without its golden bit, after Entity_Player::DropTrinket(Vector* pos, bool
--   replaceTick) 0x00771800, ret 8 (slot 54, reg), when it answered a pickup
if M.MC_POST_PLAYER_DROP_TRINKET then
  local id, GOLDEN = M.MC_POST_PLAYER_DROP_TRINKET, 0x8000
  on("Entity_Player::DropTrinket", { id }, function(self, esp)
    local p = as("EntityPlayer", self, "Entity_Player::DropTrinket")
    local at = r32(esp + 4)
    if p and at ~= 0 then return { p, vec_at(at), bool_at(esp + 8) } end
  end, function(self, esp, eax, k)
    if not k or eax == 0 then return end
    local pick = as("EntityPickup", eax, "Entity_Player::DropTrinket (what it answered)")
    if not pick then return end
    local t = pick.SubType
    run(id, t & (GOLDEN - 1), t & (GOLDEN - 1), k[2], k[1], (t & GOLDEN) ~= 0, k[3], pick)
  end)
end

-- MC_PRE_USE_PILL (1065): (pillEffect, pillColor, player, useFlags), param = pill effect -> true: not used.
--   Entity_Player::UsePill(effect, color, flags) 0x007c4180, ret 0xc (slot 33, reg)
if M.MC_PRE_USE_PILL then
  local id = M.MC_PRE_USE_PILL
  on("Entity_Player::UsePill", { id }, function(self, esp)
    local effect = ri32(esp + 4)
    if not wants(id, effect) then return end
    local p = as("EntityPlayer", self, "Entity_Player::UsePill")
    if not p then return end
    if run(id, effect, effect, ri32(esp + 8), p, r32(esp + 12)) == true then return true, 0 end
  end, nil)
end

------------------------------------------------------------------------------
-- round 109
------------------------------------------------------------------------------
local GAME_PTR = 0x00c71678                          -- the game object (asm: read by every caller below)

-- MC_PRE_ITEM_OVERLAY_SHOW (1076): (overlayID, delay, player), param = overlayID -> true: not shown;
--   an integer: that overlay instead.  MC_POST_ITEM_OVERLAY_SHOW (1134): the same, after.
--   ItemOverlay::Show(id, delay, player) 0x009ad210, ret 0xc (slot 28; every ret reached pops 0xc,
--   .scratch/rgon/h2/rets.py). `this` is the game's overlay, game+0x1c034 (Game::GetItemOverlay 0x00456860 is
--   `lea eax, [ecx + 0x1c034]; ret`, and the callers pass what it answers: 0x005be6f3..0x005be700 push
--   (0x27, 0, 0)). It refuses an id above 0x2f (0x009ad221) and stores it at +4 (0x009ad27a). The player
--   may be 0.
do
  local PRE, POST = M.MC_PRE_ITEM_OVERLAY_SHOW, M.MC_POST_ITEM_OVERLAY_SHOW
  local list = ids(PRE, POST)
  if #list > 0 then
    on("ItemOverlay::Show", list, function(self, esp)
      if self ~= r32(GAME_PTR) + 0x1c034 then wrong("ItemOverlay::Show", self) return end
      local pl = r32(esp + 12)
      local p = pl ~= 0 and as("EntityPlayer", pl, "ItemOverlay::Show (its player)") or nil
      if p == false then return end
      local id, delay = ri32(esp + 4), ri32(esp + 8)
      if PRE and listening[PRE] then
        local res = run(PRE, id, id, delay, p)
        if res == true then return true, 0 end
        if mathtype(res) == "integer" then id = res w32(esp + 4, id) end
      end
      return { id, delay, p }
    end, function(self, esp, eax, k)
      -- the id the game took is the one it stored at +4 (0x009ad27a); an id it refused leaves +4 as it was
      if k and POST and listening[POST] then
        local shown = k[1] >= 0 and k[1] <= 0x2f and ri32(self + 4) or k[1]
        run(POST, shown, shown, k[2], k[3])
      end
    end)
  end
end

-- MC_PRE_GRID_ENTITY_SPAWN (1100): (type, variant, varData, gridIndex, seed, desc), param = type
--   -> false: not spawned (the function answers false); a table {type, variant, varData, seed}: those.
--   Room::SpawnGridEntity(gridIndex, type, variant, seed, varData) 0x007ebca0, ret 0x14 (slot 22, reg: the
--   game's Lua Room:SpawnGridEntity is this function, its arguments in that order); desc is nil there, and a
--   GridEntityDesc answered there is accepted and not supported (said once).
--   Room::SpawnGridEntityDesc(gridIndex, GridEntityDesc*) 0x007ebd50, ret 8 (slot 97, round 109; REPENTOGON's
--   signature matches it once): the room's own spawns from a descriptor (its callers 0x004feaba, 0x00820baa).
--   desc is the game's GridEntityDesc (Type +0, Variant +4, SpawnSeed +0x10, VarData +0x14: the Lua
--   registration's data members). A table answered there spawns those through SpawnGridEntity instead, and a
--   GridEntityDesc answered is spawned from in its place, as REPENTOGON does; the callback does not run a
--   second time for the spawn it caused.
--   `this` must be the game's room (game+0x18300, Room::Init's `this`, api_hooks slot 89).
do
  local PRE = M.MC_PRE_GRID_ENTITY_SPAWN
  local SPAWN = 0x007ebca0
  local said_desc, inner = false, false
  if PRE then
    on("Room::SpawnGridEntityDesc", { PRE }, function(self, esp)
      if inner then return end
      local d = r32(esp + 8)
      if d == 0 then return end
      local gtype = ri32(d)
      if not wants(PRE, gtype) then return end
      if self ~= ptr(Game():GetRoom()) then wrong("Room::SpawnGridEntityDesc", self) return end
      local idx = ri32(esp + 4)
      local res = run(PRE, gtype, gtype, ri32(d + 4), ri32(d + 0x14), idx, r32(d + 0x10), wrap("GridEntityDesc", d))
      if res == false then return true, 0 end
      if type(res) == "table" then
        local function pick(i, cur) return mathtype(res[i]) == "integer" and res[i] or cur end
        inner = true
        local ok, eax = pcall(B.call, SPAWN, self, idx & 0xffffffff, pick(1, ri32(d)) & 0xffffffff, pick(2, ri32(d + 4)) & 0xffffffff,
          pick(4, r32(d + 0x10)) & 0xffffffff, pick(3, ri32(d + 0x14)) & 0xffffffff)
        inner = false
        if ok then return true, eax & 0xff end
        log("api_hooks: MC_PRE_GRID_ENTITY_SPAWN's spawn in place of a descriptor stopped: " .. tostring(eax))
      elseif type(res) == "userdata" then
        local nd = ptr(res)
        if nd ~= 0 then w32(esp + 8, nd) end
      end
    end, nil)
    on("Room::SpawnGridEntity", { PRE }, function(self, esp)
      if inner then return end
      local gtype = ri32(esp + 8)
      if not wants(PRE, gtype) then return end
      if self ~= ptr(Game():GetRoom()) then wrong("Room::SpawnGridEntity", self) return end
      local idx, var, seed, vard = ri32(esp + 4), ri32(esp + 12), r32(esp + 16), ri32(esp + 20)
      local res = run(PRE, gtype, gtype, var, vard, idx, seed, nil)
      if res == false then return true, 0 end
      if type(res) == "table" then
        if mathtype(res[1]) == "integer" then w32(esp + 8, res[1]) end
        if mathtype(res[2]) == "integer" then w32(esp + 12, res[2]) end
        if mathtype(res[3]) == "integer" then w32(esp + 20, res[3]) end
        if mathtype(res[4]) == "integer" then w32(esp + 16, res[4]) end
      elseif type(res) == "userdata" and not said_desc then
        said_desc = true
        log("accepted, not supported in the browser: a GridEntityDesc returned from MC_PRE_GRID_ENTITY_SPAWN for Room:SpawnGridEntity (the grid entity is spawned as asked)")
      end
    end, nil)
  end
end

-- MC_POST_TEAR_DEATH (1033): (tear), param = tear variant.  MC_POST_PROJECTILE_DEATH (1032): (projectile),
--   param = projectile variant. Before Entity::Remove 0x006acb00 (slot 95; vtable slot 10 of every entity
--   class, ret 0) when it is called from the place in each Update where REPENTOGON's patch replaces the call:
--   Entity_Tear::Update's `mov eax, [eax + 0x28]; call eax` at 0x0066a366 (return address 0x0066a36b;
--   REPENTOGON's signature goes on with the code after the jmp that follows, which here begins with
--   `lea esi, [edi + 0x428]` before the same `push; mov edx, esi; lea ecx, [ebp - ..]`), and
--   Entity_Projectile::Update's `mov ecx, edi; call [eax + 0x28]` at 0x006580b3 (return address 0x006580b8;
--   REPENTOGON's signature `8bcfff50??837f??02` matches there once).
do
  local TD, PD = M.MC_POST_TEAR_DEATH, M.MC_POST_PROJECTILE_DEATH
  local list = ids(TD, PD)
  local TEAR_DIES, PROJ_DIES = 0x0066a36b, 0x006580b8
  T.death_sites = { tear = TEAR_DIES, projectile = PROJ_DIES }
  if #list > 0 then
    on("Entity::Remove", list, function(self, esp)
      local back = r32(esp)
      if back == TEAR_DIES then
        if TD and wants(TD, r32(self + E_VARIANT)) then
          local t = as("EntityTear", self, "Entity::Remove (a tear's death)")
          if t then run(TD, r32(self + E_VARIANT), t) end
        end
      elseif back == PROJ_DIES then
        if PD and wants(PD, r32(self + E_VARIANT)) then
          local pr = as("EntityProjectile", self, "Entity::Remove (a projectile's death)")
          if pr then run(PD, r32(self + E_VARIANT), pr) end
        end
      end
    end, nil)
  end
end

-- MC_POST_ROOM_RENDER_ENTITIES (1044): (), after the room's entities are drawn. REPENTOGON patches Room::Render
--   (reg 0x0080f200) at the loop that follows them (`xor esi, esi; lea eax, [edi + 0x1218]; cmp [eax + 0xa0],
--   esi`, here at 0x00810c97). The instruction before it is the last of three calls of 0x004199d0 (slot 98,
--   ret 8) with ecx = room+0x1218, so the callback runs after that call, when it returns to 0x00810c97.
if M.MC_POST_ROOM_RENDER_ENTITIES then
  local id, SITE = M.MC_POST_ROOM_RENDER_ENTITIES, 0x00810c97
  on("Room::RenderEntityPass_004199d0", { id }, function(self, esp)
    if r32(esp) == SITE then return false end
  end, function(self, esp, eax, k)
    if k ~= nil then run(id, nil) end
  end, { post_if_kept = true })
end

-- MC_PRE_PLAYERHUD_TRINKET_RENDER (1264): (slot, position, scale, player, cropOffset), param = slot
--   -> true: not drawn; a table: its Position (Vector) and Scale (number) are drawn with. CropOffset changes the
--   drawing inside the function in REPENTOGON: accepted here, not supported (said once); the cropOffset handed
--   over is always (0, 0) (REPENTOGON computes Monkey Paw's from a player field this layer has not measured).
--   PlayerHUD::RenderTrinket(slot, const Vector* pos, float, float scale, bool) 0x00846ff0, ret 0x14 (slot 96):
--   `this` is one of the HUD's eight 0x6dc-byte player slots (as for RenderActiveItem); the function draws
--   nothing when the slot's trinket (+0x200 + slot*0x18) or its image (+8 from there) is 0 (0x0084700e,
--   0x0084701b), and then the callback does not run either, as in REPENTOGON.
do
  local PRE = M.MC_PRE_PLAYERHUD_TRINKET_RENDER
  local SLOT_SIZE, said_crop = 0x6dc, false
  if PRE then
    on("PlayerHUD::RenderTrinket", { PRE }, function(self, esp)
      local slot = ri32(esp + 4)
      if slot < 0 or slot > 1 or not wants(PRE, slot) then return end
      local hud = ptr(Game():GetHUD())
      local off = self - hud
      local index = off // SLOT_SIZE
      if hud == 0 or off < 0 or off % SLOT_SIZE ~= 0 or index > 7 or r32(self + 4) ~= hud or r16(self + 8) ~= index then
        wrong("PlayerHUD::RenderTrinket", self)
        return
      end
      local e = self + 0x200 + slot * 0x18
      if r32(e) == 0 or r32(e + 8) == 0 then return end
      local p = as("EntityPlayer", r32(self), "PlayerHUD::RenderTrinket (its player)")
      if not p then return end
      local at = r32(esp + 8)
      local pos = vec_at(at)
      local res = run(PRE, slot, slot, pos, rf32(esp + 16), p, Vector(0, 0))
      if res == true then return true, 0 end
      if type(res) == "table" then
        if type(res.Scale) == "number" then wf32(esp + 16, res.Scale) end
        if res.CropOffset ~= nil and not said_crop then
          said_crop = true
          log("accepted, not supported in the browser: CropOffset returned from MC_PRE_PLAYERHUD_TRINKET_RENDER")
        end
        if is_vector(res.Position) then
          -- the function reads the position through the caller's pointer: written, and put back after
          local keep = { at, r32(at), r32(at + 4) }
          wf32(at, res.Position.X) wf32(at + 4, res.Position.Y)
          return keep
        end
      end
    end, function(self, esp, eax, keep)
      if keep then w32(keep[1], keep[2]) w32(keep[1] + 4, keep[3]) end
    end, { post_if_kept = true })
  end
end

-- MC_GET_SHOP_ITEM_PRICE (1066): (variant, subtype, shopItemID, price), param = variant -> an integer: the price.
--   Room::GetShopItemPrice 0x008151e0 (slot 99), ecx = the game's room, (variant, subtype, shopItemId, a word its
--   7 callers pass as 0), ret 0x10: one word more than REPENTOGON's declaration. Its callers store what it
--   answers as the pickup's Price (+0x534) and then hand it to 0x00816250 (ecx the room), which may adjust it
--   further; REPENTOGON's callback answers for the first function, and so does this one.
if M.MC_GET_SHOP_ITEM_PRICE then
  local id = M.MC_GET_SHOP_ITEM_PRICE
  on("Room::GetShopItemPrice", { id }, function(self, esp)
    local var = ri32(esp + 4)
    if not wants(id, var) then return end
    if self ~= ptr(Game():GetRoom()) then wrong("Room::GetShopItemPrice", self) return end
    return { var, ri32(esp + 8), ri32(esp + 12) }
  end, function(self, esp, eax, k)
    if not k then return end
    local cur = signed(eax)
    local res = run(id, k[1], k[1], k[2], k[3], cur)
    if mathtype(res) == "integer" and res ~= cur then return res & 0xffffffff end
  end, { post_if_kept = true })
end

-- MC_EVALUATE_MULTI_SHOT_PARAMS (1289): (player, params, weaponType), param = player type -> a MultiShotParams:
--   that one for the functions after it and for the game. The deprecated MC_POST_PLAYER_GET_MULTI_SHOT_PARAMS
--   (1251, (player) -> a MultiShotParams) runs first, as REPENTOGON's main_ex.lua does.
--   Entity_Player::GetMultiShotParams(MultiShotParams* out, weaponType) 0x00781b90, ret 8 (slot 71, reg): the
--   struct is returned through the hidden first argument and EAX (api_extra.lua has its layout). The
--   callbacks are handed a copy (api_extra.lua's MultiShotParams); what they answer is copied over `out`.
--   While the callbacks run for a player and weapon type the function answers for them unwatched, as
--   REPENTOGON's recursion guard does, so a callback may call GetMultiShotParams itself.
do
  local EV, LEG = M.MC_EVALUATE_MULTI_SHOT_PARAMS, M.MC_POST_PLAYER_GET_MULTI_SHOT_PARAMS
  local list = ids(EV, LEG)
  local MSP = T.msp
  local busy = {}
  if EV and T.RULE and MSP then
    -- each function may answer a MultiShotParams; it is what the functions after it are handed
    T.RULE[EV] = function(id, it, player, params, ...)
      for cb in it do
        local ret = T.rules.call(id, cb, player, params, ...)
        if MSP.is(ret) then params = ret end
      end
      return params
    end
  end
  if #list > 0 and MSP then
    local function eval_multi_shot(p, out, weapon)
      local params = MSP.new(out)
      local ptype = p:GetPlayerType()
      if LEG and listening[LEG] then
        local old = run(LEG, ptype, p)
        if MSP.is(old) then params = old end
      end
      local res = params
      if EV and listening[EV] then res = run(EV, ptype, p, params, weapon) end
      if MSP.is(res) then
        local from = MSP.addr(res)
        for o = 0, MSP.size - 4, 4 do w32(out + o, r32(from + o)) end
      end
    end
    on("Entity_Player::GetMultiShotParams", list, function(self, esp)
      local p = as("EntityPlayer", self, "Entity_Player::GetMultiShotParams")
      if not p then return end
      local weapon = ri32(esp + 8)
      local key = self * 64 + (weapon & 63)
      if busy[key] then return end
      return { p, r32(esp + 4), weapon, key }
    end, function(self, esp, eax, k)
      if not k or eax ~= k[2] then return end
      local p, out, weapon, key = k[1], k[2], k[3], k[4]
      busy[key] = true
      local ok, err = pcall(eval_multi_shot, p, out, weapon)
      busy[key] = nil
      if not ok then log("api_hooks: MC_EVALUATE_MULTI_SHOT_PARAMS stopped: " .. tostring(err)) end
    end, { post_if_kept = true })
  end
end

------------------------------------------------------------------------------
-- round 110: callbacks from inside a game function (instruction hooks)
------------------------------------------------------------------------------
-- An instruction hook (lift_patches.py RGON_INSN_HOOKS) runs its handler right
-- before one instruction, as handler(va, esp, ebp), with the registers there
-- (B.reg) and the SSE registers (B.xmm) to read and write; [ebp-disp] is plain
-- memory. It answers nil, or one of the hook's own jump targets (the table
-- lists them; the engine refuses anything else). hook_slots.lua names each one
-- "Class::Function@Point" = { slot, false, its instruction's address }.
if B.INSN and B.reg and B.xmm then
  local reg, xmm, rf32 = B.reg, B.xmm, B.rf32
  local function at(name, ids, handler)
    local s = SLOTS[name]
    if type(s) ~= "table" or mathtype(s[3]) ~= "integer" then log("api_hooks: no instruction hook " .. name) return end
    local va = s[3]
    T.define(s[1], ids, function(at_va, esp, ebp)
      if at_va ~= va then wrong(name .. " (its address)", at_va) return end
      return handler(esp, ebp)
    end, nil)
  end

  -- MC_EVALUATE_STAT (1226): (player, stat, value), param = the stat (EvaluateStatStage), additive on the
  -- value; the last number answered is the stat from there on. REPENTOGON fires it at four points of
  -- Entity_Player::EvaluateItems (0x00763570, slot 74); here each is an instruction hook. The player is
  -- EvaluateItems' `this`, which it keeps at [ebp-0x458] (stored once, 0x0076359f).
  --   TEARS_UP    0x00764864, the `mulss xmm1, 1.3f` after the tears-up sum: the sum is [ebp-0x474] and
  --               xmm1, both set (REPENTOGON writes xmm1 too)
  --   FLAT_TEARS  0x00764f2e, the shots-per-second value [ebp-0x460] before the multipliers; an answer
  --               of 0 or less is ignored, as REPENTOGON does
  --   DAMAGE_UP   0x007662a9, the damage-up sum at [esi], esi = player+0x1470
  --   FLAT_DAMAGE 0x00766ad0, the damage itself, [player+0x1470] with esi = the player
  -- REPENTOGON adds a stat change of its own items.xml attributes first; the layer reads no such
  -- attributes (README, "not supported").
  local EVAL, STAGE = M.MC_EVALUATE_STAT, EvaluateStatStage
  if EVAL and type(STAGE) == "table" then
    local function stat(point, id, slot_of, positive, also_xmm1)
      at("Entity_Player::EvaluateItems@" .. point, { EVAL }, function(esp, ebp)
        if not T.wants(EVAL, id) then return end
        local pa = r32(ebp - 0x458)
        local where = slot_of(ebp, pa)
        if not where then wrong("EvaluateItems@" .. point .. " (esi)", reg("esi")) return end
        local p = as("EntityPlayer", pa, "Entity_Player::EvaluateItems@" .. point)
        if not p then return end
        local v = rf32(where)
        local res = run(EVAL, id, p, id, v)
        if type(res) ~= "number" or res ~= res or res == v or (positive and not (res > 0)) then return end
        wf32(where, res)
        if also_xmm1 then xmm(1, res) end
      end)
    end
    stat("TearsUp", STAGE.TEARS_UP, function(ebp) return ebp - 0x474 end, false, true)
    stat("FlatTears", STAGE.FLAT_TEARS, function(ebp) return ebp - 0x460 end, true, false)
    stat("DamageUp", STAGE.DAMAGE_UP, function(ebp, pa)
      local esi = reg("esi")
      if esi == pa + 0x1470 then return esi end
    end, false, false)
    stat("FlatDamage", STAGE.FLAT_DAMAGE, function(ebp, pa)
      if reg("esi") == pa then return pa + 0x1470 end
    end, false, false)
  end

  -- MC_PRE_PLAYER_USE_BOMB (1220): (player), param = the player's variant -> false: no bomb is placed.
  --   Entity_Player::control_bombs 0x00780f40 at 0x00781266, right after `cmp [edi+0x1610], 0; jg
  --   0x781b84` (REPENTOGON's signature matches once at the jg); edi = the player. Cancelling goes where
  --   that jg goes, 0x00781b84, the function's epilogue.
  -- MC_POST_PLAYER_USE_BOMB (1221): (player, bomb), param = the player's variant, after each bomb placed:
  --   0x00781b6b, the placing loop's end, after the bomb's own Update; the bomb is [esp+0x20] (the answer of
  --   Game::Spawn, 0x0078157b), edi the player.
  local PRE_BOMB, POST_BOMB = M.MC_PRE_PLAYER_USE_BOMB, M.MC_POST_PLAYER_USE_BOMB
  if PRE_BOMB then
    at("Entity_Player::control_bombs@PreUseBomb", { PRE_BOMB }, function()
      local edi = reg("edi")
      if vt_of(edi) ~= VTABLE.EntityPlayer then wrong("Entity_Player::control_bombs@PreUseBomb", edi) return end
      local v = r32(edi + E_VARIANT)
      if not wants(PRE_BOMB, v) then return end
      if run(PRE_BOMB, v, wrap("EntityPlayer", edi)) == false then return 0x00781b84 end
    end)
  end
  if POST_BOMB then
    at("Entity_Player::control_bombs@PostUseBomb", { POST_BOMB }, function(esp)
      local edi = reg("edi")
      if vt_of(edi) ~= VTABLE.EntityPlayer then wrong("Entity_Player::control_bombs@PostUseBomb", edi) return end
      local v = r32(edi + E_VARIANT)
      if not wants(POST_BOMB, v) then return end
      local bomb = as("EntityBomb", r32(esp + 0x20), "Entity_Player::control_bombs@PostUseBomb (the bomb)")
      if not bomb then return end
      run(POST_BOMB, v, wrap("EntityPlayer", edi), bomb)
    end)
  end

  -- MC_POST_FIRE_SPLIT_TEAR (1025): (tear, source, splitType), param = the split type (SplitTearType),
  -- after the new tear's first Update, as REPENTOGON runs it. Three of REPENTOGON's 18 places are here
  -- (tools/hook_table.py has the evidence of each): Cricket's Body's quad split (Entity_Tear::Update,
  -- 0x006697ba), Parasite's split and Compound Fracture's bones (the tear's collision function 0x00676be0,
  -- 0x006770c2 and 0x00677498). At each the new tear is esi and the tear it came from edi.
  local SPLIT, ST = M.MC_POST_FIRE_SPLIT_TEAR, SplitTearType
  if SPLIT and type(ST) == "table" then
    local function split(point, kind)
      local name = "Entity_Tear::" .. point
      at(name, { SPLIT }, function()
        if not T.wants(SPLIT, kind) then return end
        local new = as("EntityTear", reg("esi"), name .. " (the new tear)")
        local src = new and as("EntityTear", reg("edi"), name .. " (the source)")
        if not src then return end
        run(SPLIT, kind, new, src, kind)
      end)
    end
    split("Update@CricketsBodySplit", ST.QUAD)
    split("Collision_00676be0@ParasiteSplit", ST.PARASITE)
    split("Collision_00676be0@BoneSplit", ST.BONE)
  end

  -- Round 112: the wheel's portrait of a mod's character. REPENTOGON draws it with
  -- layer 0 at frame 1 while the character is locked and at frame 0 otherwise
  -- (RenderModdedCharacterPortrait, for the wheel only). 0x008f8860 (playerType
  -- [ebx+8], edi = its config) has played the character's animation on the shared
  -- portrait sprite [edi+0x138] by 0x008f89c4 and draws it after; the wheel's call
  -- returns to 0x0094c44a. ANM2::SetLayerFrame is 0x0040a7e0 (thiscall (layer,
  -- frame), ret 8; the game's Lua registration binds Sprite.SetLayerFrame to it,
  -- `push 0x40a7e0` at 0x008673f1). It does nothing without a current animation
  -- ([sprite+0x34], 0x0040a7e3).
  if T.character_unlocked then
    local call = B.call
    at("ModManager::RenderCharacterPortrait_008f8860@Frame", { T.ALWAYS }, function()
      local ebx, edi = reg("ebx"), reg("edi")
      local spr = r32(edi + 0x138)
      if spr == 0 or r32(spr + 0x34) == 0 then return end
      local frame = 0
      if r32(ebx + 4) == 0x0094c44a and not T.character_unlocked(ri32(ebx + 8)) then frame = 1 end
      call(0x0040a7e0, spr, 0, frame)
    end)
  end
else
  log("api_hooks: this engine has no instruction hooks; MC_EVALUATE_STAT, MC_PRE/POST_PLAYER_USE_BOMB and MC_POST_FIRE_SPLIT_TEAR do not fire")
end

install()
update_all_pre_collisions()
T.rearm()
if cbfilter_on then sync_all_filters() end

------------------------------------------------------------------------------
-- what the game's own PRE_x_COLLISION callbacks answered
------------------------------------------------------------------------------
-- Vanilla C++ collision runners (0x008631b0 et al.) only understand nil/boolean
-- returns (via lua_toboolean, where any table — including CustomHealthAPI's `{}`
-- — becomes truthy = ignore collision!). Translate REPENTOGON boolean and
-- `{ Collide, SkipCollisionEffects }` table returns here, suppress POST when
-- effects are skipped, and apply physical-only `Collide` overrides in post.
if T.engine_callback then
  -- A silent Param edit can make the engine find a listener for a call
  -- the wrapper already filtered out. Repair future entries on this miss
  -- alone, without assigning the result to an enclosing collision.
  local function recover_override(id, param)
    local info = PRE_COLLISION[id]
    if not info.slot then return end
    local list = GetCallbacks(id, false)
    if not list[1] then return end  -- the callback removed the final listener
    if info.any_param or type(param) ~= "number" or param ~= param then
      info.all = true
    else
      info.params = info.params or {}
      info.params[param] = true
    end
    if T.invalidate_list then T.invalidate_list(list) end
    refresh(id)
    if not col_c_on and not info.armed then
      info.armed = true
      T.rearm()
    end
  end

  local function note(game_run, id, param, ent, ...)
    local ent_ptr = type(ent) == "userdata" and ptr(ent) or 0
    local d = col_depth
    local c_depth = col_c_on and B.col_c_depth() or 0
    local tok, c_tok
    -- Claim exactly one frame before game_run can nest another collision.
    -- A failed match on the innermost stack must never fall through to the other.
    if c_depth > 0 and (d == 0 or c_depth > col_c_depth_at[d]) then
      c_tok = B.col_c_take(id, ent_ptr, param)
    elseif d > 0 and (not col_c_on or c_depth == col_c_depth_at[d])
       and not col_consumed[d] and col_pre[d] == id and col_self[d] == ent_ptr
       and (col_param[d] == param or col_info[d].any_param or col_info[d].all) then
      tok = col_tok[d]
      col_consumed[d] = true
    end
    local res = game_run(id, param, ent, ...)
    local skip, ov = decode_pre_collision(res)
    local matched = tok ~= nil and d <= col_depth and col_tok[d] == tok
    if skip then
      if matched then col_answered[d] = true end
      return ov == 1
    end
    if ov ~= nil then
      if c_tok ~= nil then B.col_c_set(c_tok, ov)
      elseif matched then col_override[d] = ov
      else recover_override(id, param) end
    end
    return nil
  end
  for id in pairs(PRE_COLLISION) do T.engine_callback[id] = note end
else
  log("api_hooks: the engine's callback runner is out of reach; POST_x_COLLISION also runs after a skipped collision")
end
