// The REPENTOGON-compatible layer (round 102), as far as it can be checked
// without a game: the hook slots the Lua layer names are the ones the lift
// wraps, each wrapper is the shape host_rgon.c expects, and the mod archive
// carries the layer, REPENTOGON's enum table and its licence.
// The layer itself is checked inside a running game (scripts/recomp/rgon/README.md).
// Parent command: node --test tests/recomp-rgon.test.js
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync, existsSync, mkdtempSync, rmSync, readdirSync } from 'node:fs';
import { spawnSync } from 'node:child_process';
import { homedir, tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const rgon = join(root, 'scripts', 'recomp', 'rgon');
const layer = readFileSync(join(rgon, 'rgon.lua'), 'utf8');
const host = readFileSync(join(root, 'scripts', 'recomp', 'host', 'src', 'host_rgon.c'), 'utf8');
const python = [process.env.PYTHON, 'python3', 'python'].find((p) => p
  && spawnSync(p, ['-B', '-c', 'import re'], { encoding: 'utf8', timeout: 10000 }).status === 0);

let hooks;
function liftHooks(t) {
  if (!python) { t.skip('no Python'); return null; }
  if (!hooks) {
    const r = spawnSync(python, ['-B', '-c', [
      'import json, sys',
      'sys.dont_write_bytecode = True',
      `sys.path.insert(0, ${JSON.stringify(join(root, 'scripts', 'recomp', 'lift'))})`,
      'import lift_patches as L',
      'print(json.dumps([{"slot": s, "va": v, "what": w, "body": L.WRAP_PATCHES[v]} for s, v, w in L.RGON_HOOKS]))',
    ].join('\n')], { encoding: 'utf8', timeout: 60000 });
    assert.equal(r.status, 0, r.stderr);
    hooks = JSON.parse(r.stdout.trim().split('\n').pop());
  }
  return hooks;
}

// the SLOT table of rgon.lua: Name = n
const slotBlock = /local SLOT = \{([\s\S]*?)\n\}/.exec(layer);
const slots = new Map([...slotBlock[1].matchAll(/([A-Za-z]+)\s*=\s*(\d+)/g)].map((m) => [m[1], Number(m[2])]));
const defined = [...layer.matchAll(/define\(SLOT\.([A-Za-z]+),\s*\{([^}]*)\}/g)].map((m) => ({ name: m[1], ids: m[2].split(',').map((s) => Number(s.trim())) }));

test('every slot the layer names is a function the lift wraps, and no two share one', (t) => {
  const h = liftHooks(t); if (!h) return;
  assert.ok(slots.size >= 10);
  const bySlot = new Map(h.map((x) => [x.slot, x]));
  assert.equal(bySlot.size, h.length, 'a slot is listed once');
  assert.equal(new Set(h.map((x) => x.va)).size, h.length, 'an address is wrapped once');
  for (const [name, n] of slots) assert.ok(bySlot.has(n), `SLOT.${name} = ${n} has no wrapper in RGON_HOOKS`);
  assert.equal(new Set(slots.values()).size, slots.size, 'two names for one slot');
  const max = Number(/#define RGON_HOOKS (\d+)/.exec(host)[1]);
  for (const x of h) assert.ok(x.slot >= 0 && x.slot < max, `slot ${x.slot} is past the host's ${max}`);
});

test('a wrapper tests its own slot first, runs the lifted body, then any parked jump, then the handler after', (t) => {
  const h = liftHooks(t); if (!h) return;
  for (const x of h) {
    const name = `sub_${x.va.toString(16).padStart(8, '0')}`;
    const b = x.body;
    assert.ok(b.startsWith(`void ${name}(CpuState *restrict s) {\n`) && b.endsWith('\n}\n'), name);
    assert.ok(b.includes(`RECOMP_VA(0x${x.va.toString(16)}u);`), `${name}: its RECOMP_VA marker`);
    const off = b.indexOf(`if (!g_rgon_hook_on[${x.slot}] || g_reentry_eip) { ${name}__lifted(s); return; }`);
    const pre = b.indexOf(`if (isaac_rgon_hook_pre(${x.slot}, s, frame)) return;`);
    const body = b.indexOf(`${name}__lifted(s);\n  if (recomp_jmp_pending) recomp_run_pending(s);`);
    const post = b.indexOf(`isaac_rgon_hook_post(${x.slot}, s, frame);`);
    assert.ok(off > 0 && pre > off && body > pre && post > body, `${name}: the order of its four steps`);
    assert.ok(b.includes('uint32_t frame[4];'), `${name}: the frame is four words, as host_rgon.c's rgon_frame`);
  }
  assert.match(host, /typedef struct \{ uint32_t esp, ecx, edx; int ref; \} rgon_frame;/);
});

test('hook_slots.lua, which the handlers read, is the list the lift wraps', (t) => {
  const h = liftHooks(t); if (!h) return;
  const text = readFileSync(join(rgon, 'hook_slots.lua'), 'utf8');
  const named = [...text.matchAll(/\["([A-Za-z_]+::[A-Za-z_0-9]+)"\] = \{ (\d+), (false|0x[0-9a-f]+) \}/g)];
  const alias = [...text.matchAll(/\["([A-Za-z_]+::[A-Za-z_0-9]+)"\] = "([A-Za-z_]+::[A-Za-z_0-9]+)"/g)];
  assert.equal(named.length, h.length, 'one entry per wrapped function');
  const byWhat = new Map(h.map((x) => [x.what, x.slot]));
  for (const m of named) assert.equal(byWhat.get(m[1]), Number(m[2]), `${m[1]} is slot ${m[2]} in the lift`);
  const names = new Set(named.map((m) => m[1]));
  for (const m of alias) assert.ok(names.has(m[2]), `${m[1]} shares ${m[2]}, which is in the table`);
  // every function a handler asks for by name is in the table
  const hooksLua = readFileSync(join(rgon, 'api_hooks.lua'), 'utf8');
  for (const m of hooksLua.matchAll(/(?:on|fired|head_body|status)\("([A-Za-z_]+::[A-Za-z_0-9]+)"/g)) {
    assert.ok(names.has(m[1]) || alias.some((a) => a[1] === m[1]), `api_hooks.lua hooks ${m[1]}, which has no slot`);
  }
});

test('every hook the layer defines names callbacks from 1000 up, each once per slot', () => {
  assert.ok(defined.length >= 9);
  for (const d of defined) {
    assert.ok(slots.has(d.name), `define(SLOT.${d.name}) is not in SLOT`);
    for (const id of d.ids) assert.ok(Number.isInteger(id) && id >= 1000 && id < 2000, `${d.name}: ${id}`);
    assert.equal(new Set(d.ids).size, d.ids.length, d.name);
  }
  assert.equal(new Set(defined.map((d) => d.name)).size, defined.length, 'a slot is defined once');
});

test('the layer never takes the bridge as a global, and gates REPENTOGON last', () => {
  assert.match(layer, /^local B = \.\.\.$/m);
  assert.ok(!/\b_G\.B\b|rawset\(_G, "B"/.test(layer));
  const gate = layer.lastIndexOf('B.gate(R, ALLOW)');
  assert.ok(gate > 0 && gate > layer.lastIndexOf('method('), 'the gate comes after every method is in');
  // a mod is let in by name only; the list starts with the layer itself
  assert.match(layer, /local ALLOW = \{\s*\["repentogon"\] = true,/);
  // a Steam Workshop folder carries the item id ("<directory>_<id>"); the list names the directory
  const meta = layer.indexOf('setmetatable(ALLOW');
  assert.ok(meta > 0 && meta < gate, 'the list answers a Workshop folder name before the gate takes it');
  assert.ok(layer.slice(meta, gate).includes('k:match("^(.-)_%d+$")') && layer.slice(meta, gate).includes('rawget(t, base)'),
    'a miss is retried without a trailing _<digits>');
});

test('the bridge refuses what is not guest memory and what is not in the image', () => {
  assert.match(host, /a < 0x1000u \|\| !isaac_is_guest_range\(a, n\)/);
  assert.match(host, /if \(!isaac_in_image\(va\)\) return luaL_error\(L, "rgon: call to/);
  assert.match(host, /strstr\(name, "\.\."\)/, 'load() takes a sibling file only');
});

test('pack.mjs: the mod carries the layer, the enum table and its licence', (t) => {
  if (!existsSync(join(root, 'third_party', 'REPENTOGON', 'repentogon', 'resources', 'scripts', 'enums_ex.lua'))) { t.skip('the REPENTOGON submodule is not checked out'); return; }
  const dir = mkdtempSync(join(tmpdir(), 'isaac-rgon-'));
  try {
    const out = join(dir, 'r.zip');
    const r = spawnSync(process.execPath, [join(rgon, 'pack.mjs'), out], { encoding: 'utf8', timeout: 60000 });
    assert.equal(r.status, 0, r.stderr);
    const zip = readFileSync(out);
    const names = [];
    for (let i = 0; i + 46 <= zip.length; i++) {
      if (zip.readUInt32LE(i) !== 0x02014b50) continue;
      names.push(zip.toString('utf8', i + 46, i + 46 + zip.readUInt16LE(i + 28)));
      i += 45;
    }
    // rgon.lua's parts go in with it, and none of the development scripts (lab_*, test_*)
    const parts = readdirSync(rgon).filter((n) => /^api_[a-z_]+\.lua$/.test(n)).map((n) => `repentogon/${n}`);
    assert.ok(parts.length >= 5, 'the layer has its parts');
    assert.deepEqual(names.sort(), ['repentogon/LICENSE-REPENTOGON.txt', 'repentogon/NOTICE.txt', 'repentogon/enums_ex.lua',
      'repentogon/gate_names.lua', 'repentogon/hook_slots.lua', 'repentogon/main.lua', 'repentogon/metadata.xml', 'repentogon/rgon.lua', ...parts].sort());
    for (const part of [...layer.matchAll(/"(api_[a-z_]+\.lua)"/g)].map((m) => m[1])) {
      if (existsSync(join(rgon, part))) assert.ok(names.includes(`repentogon/${part}`), `${part} is loaded by rgon.lua and packed`);
    }
    assert.ok(zip.includes(Buffer.from('ModCallbacks.MC_PRE_ADD_COLLECTIBLE = 1004')), 'the enum table is in, unchanged');
    assert.ok(zip.includes(Buffer.from('GNU GENERAL PUBLIC LICENSE')) && zip.includes(Buffer.from('<directory>repentogon</directory>')));
  } finally { rmSync(dir, { recursive: true, force: true }); }
});

// round 122: the gate decides for itself, from the page's scan and from these names
test('gate_names.lua is what gate_names.py writes from the REPENTOGON sources, and the layer reads it', (t) => {
  const text = readFileSync(join(rgon, 'gate_names.lua'), 'utf8');
  const block = (key) => ((key === 'fns' ? /fns = \[\[([^\]]*)\]\]/ : /globals = \[\[([^\]]*)\]\]/).exec(text) || [, ''])[1].split(/\s+/).filter(Boolean);
  const fns = block('fns'), globals = block('globals');
  assert.ok(fns.length > 1000 && globals.length > 20, `${fns.length} function names, ${globals.length} globals`);
  assert.ok(fns.includes('GetDimension') && globals.includes('ImGui'));
  assert.ok(!fns.includes('GetLevel') && !fns.includes('AddCollectible'), 'none of the names the game has itself');
  assert.match(layer, /B\.load\("gate_names\.lua"\)/);
  assert.match(layer, /B\.load\("modscan\.lua"\)/);
  // the order of the rule: a mod that needs REPENTOGON first, one that steps aside next
  const rule = layer.slice(layer.indexOf('local function gate_rule('), layer.indexOf('R.Extras.Gate ='));
  const at = (re) => rule.search(re);
  assert.ok(at(/if quits > 0 then/) > 0 && at(/if quits > 0 then/) < at(/if yields > 0 then/) && at(/if yields > 0 then/) < at(/if used == 0 then/) && at(/if used == 0 then/) < at(/if nmissing == 0 then/));
  assert.match(layer, /ALLOW\[key\] == nil then/, 'a mod the hand list names is not weighed');
  const exe = join(root, 'tools', 'isaac-ng.unpacked.exe');
  const game = process.env.ISAAC_GAME_DIR || 'C:/Program Files (x86)/Steam/steamapps/common/The Binding of Isaac Rebirth';
  if (!existsSync(exe) || !existsSync(join(game, 'resources', 'scripts')) || !existsSync(join(root, 'third_party', 'REPENTOGON', 'repentogon'))) { t.skip('no executable, game scripts or REPENTOGON sources here: the file is not regenerated'); return; }
  const r = spawnSync('python', ['-I', join(rgon, 'tools', 'gate_names.py'), '--check'], { encoding: 'utf8', timeout: 120000 });
  assert.equal(r.status, 0, (r.stderr || '') + (r.stdout || ''));
});

// Release 30 (issue #25): REPENTOGON PRE_x_COLLISION table returns ({ Collide, SkipCollisionEffects })
test('api_hooks.lua decodes PRE_*_COLLISION table returns and guards sync_slot against T.ALWAYS', () => {
  const hooksLua = readFileSync(join(rgon, 'api_hooks.lua'), 'utf8');
  assert.ok(hooksLua.includes('local function decode_pre_collision(res)'), 'shared pre-collision return decoder');
  assert.ok(hooksLua.includes('if res.SkipCollisionEffects == true then return true, ov or 0 end'),
    'SkipCollisionEffects=true skips effects and defaults physical collision to 0 (collide)');
  assert.ok(hooksLua.includes('if type(res.Collide) == "boolean" then ov = res.Collide and 0 or 1 end'),
    'Collide=true -> 0 (collide), Collide=false -> 1 (ignore)');
  assert.ok(hooksLua.includes('col_self[d], col_pre[d], col_answered[d], col_override[d] = self, pre, false, nil'),
    're-entrant per-call HandleCollision stack tracks self, pre-id, answered, and override');
  assert.ok(hooksLua.includes('if id ~= T.ALWAYS and listening[id] then'),
    'sync_slot never passes T.ALWAYS (0 = MC_NPC_UPDATE) to GetCallbacks');
  assert.ok(hooksLua.includes('skip, ov = decode_pre_collision(run(M.MC_PRE_SLOT_COLLISION'),
    'MC_PRE_SLOT_COLLISION uses the same table-return decoder');
  for (const name of [
    'MC_PRE_PLAYER_COLLISION', 'MC_PRE_TEAR_COLLISION', 'MC_PRE_FAMILIAR_COLLISION',
    'MC_PRE_BOMB_COLLISION', 'MC_PRE_PICKUP_COLLISION', 'MC_PRE_KNIFE_COLLISION',
    'MC_PRE_PROJECTILE_COLLISION', 'MC_PRE_NPC_COLLISION',
  ]) {
    assert.ok(hooksLua.includes(`M.${name}`), `CLASSES binds ${name}`);
  }
});

// Release 33 (Room 3068 / Fiend Folio REPENTOGON APIs): binary-verified v1.9.7.17 offsets & VAs
test('R33 RGON APIs implement ColorParams, CopyStatusEffects, and verified FF methods', () => {
  const objectsLua = readFileSync(join(rgon, 'api_objects.lua'), 'utf8');
  const gameLua = readFileSync(join(rgon, 'api_game.lua'), 'utf8');
  const spriteLua = readFileSync(join(rgon, 'api_sprite.lua'), 'utf8');
  const playerLua = readFileSync(join(rgon, 'api_player.lua'), 'utf8');

  // ColorParams class + Entity:GetColorParams / SetColorParams + Entity:CopyStatusEffects
  assert.ok(objectsLua.includes('local CP_VEC, CP_SIZE, CP_EMPLACE = 0x1ac, 0x3c, 0x006b8160'),
    'ColorParams vector offset (0x1ac), record size (0x3c), and _Emplace_reallocate VA (0x006b8160)');
  assert.ok(objectsLua.includes('rawset(_G, "ColorParams"'), 'ColorParams global constructor');
  for (const m of [
    'GetColor', 'SetColor', 'GetPriority', 'SetPriority', 'GetDuration', 'SetDuration',
    'GetLifespan', 'SetLifespan', 'GetFadeout', 'SetFadeout', 'GetShared', 'SetShared',
  ]) {
    assert.ok(objectsLua.includes(`function CP:${m}(`), `ColorParams:${m}`);
  }
  assert.ok(objectsLua.includes('method("Entity", "GetColorParams"'), 'Entity:GetColorParams');
  assert.ok(objectsLua.includes('method("Entity", "SetColorParams"'), 'Entity:SetColorParams');
  assert.ok(objectsLua.includes('method("Entity", "CopyStatusEffects"'), 'Entity:CopyStatusEffects');
  assert.ok(objectsLua.includes('local STATUS_LO, STATUS_HI = 0x21001fe0, 0x015d8000'),
    'verified v1.9.7.17 status effect flag mask');
  assert.ok(objectsLua.includes('call(0x006ae7a0, dst)'), 'Entity::IsBoss check for boss status cooldown');

  // WaterClipFlags (Entity + GridEntity) & EntityNPC fields
  assert.ok(objectsLua.includes('call(0x006b6ed0, a, b)'), 'Entity::GetWaterClipInfo VA');
  assert.ok(objectsLua.includes('r32(r32(a) + 0x18)'), 'GridEntity::GetWaterClipInfo vtable slot 6');
  for (const cls of ['Entity', 'GridEntity']) {
    for (const m of ['GetWaterClipFlags', 'SetWaterClipFlags', 'ResetWaterClipFlags']) {
      assert.ok(objectsLua.includes(`method("${cls}", "${m}"`), `${cls}:${m}`);
    }
  }
  assert.ok(objectsLua.includes('field("EntityNPC", "GetShieldStrength", "SetShieldStrength", 0xc40, "f32")'));
  assert.ok(objectsLua.includes('field("EntityNPC", "GetDarkRedChampionRegenTimer", nil, 0xc74, "u16")'));

  // Room water, Game:IsErased, EntityFamiliar:GetMultiplier, EntityPickup.GetRandomPickupVelocity
  assert.ok(gameLua.includes('field("Room", "GetWaterAmount", "SetWaterAmount", 0x7240, "f32")'));
  assert.ok(gameLua.includes('method("Game", "IsErased"') && gameLua.includes('0x6774c'),
    'Game:IsErased reads verified Game::_erasedEntities at 0x6774c');
  assert.ok(gameLua.includes('method("EntityFamiliar", "GetMultiplier"')
    && gameLua.includes('0x007706e0') && gameLua.includes('0x009305f0') && gameLua.includes('0x007cb6e0'),
    'EntityFamiliar:GetMultiplier mirrors verified 0x0060dc40');
  assert.ok(gameLua.includes('T.static(EntityPickup, "EntityPickup", "GetRandomPickupVelocity"')
    && gameLua.includes('call(0x006ee440,'),
    'EntityPickup.GetRandomPickupVelocity static registration & Isaac::GetRandomPickupVelocity VA');

  // Sprite overlay helpers & EntityPlayer:GetHeldEntity
  assert.ok(spriteLua.includes('overlay_event("IsOverlayEventTriggered", 0x0040add0)'));
  assert.ok(spriteLua.includes('overlay_event("WasOverlayEventTriggered", 0x0040ae70)'));
  assert.ok(spriteLua.includes('method("Sprite", "StopOverlay"') && spriteLua.includes('method("Sprite", "ContinueOverlay"'));
  assert.ok(playerLua.includes('method(P, "GetHeldEntity"') && playerLua.includes('+ 0x1410'),
    'EntityPlayer:GetHeldEntity uses verified v1.9.7.17 offset 0x1410 (0x140c + 4)');
});

test('R41 (#51): api_data.lua never locks named achievements of mods hidden from REPENTOGON by the gate', () => {
  const dataLua = readFileSync(join(rgon, 'api_data.lua'), 'utf8');
  assert.ok(dataLua.includes('local function mod_gated_out(src)')
    && dataLua.includes('allow[src:lower()] == false'),
    'mod_gated_out checks explicit gate rejection (R.Allowed[dir] == false) so content-only mods (nil) stay gated');
  assert.ok(dataLua.includes('if mod_gated_out(x.sourceid) then return true end'),
    'character_unlocked treats characters from gated-out mods as unlocked');
  const gatedChecks = [...dataLua.matchAll(/if mod_gated_out\(e\.sourceid\) then/g)];
  assert.ok(gatedChecks.length >= 3, 'build_gates skips players, items/trinkets/cards/pills, and challenges of gated-out mods');
});

// Release 44 Packet D: REPENTOGON Lua hot paths & nested HandleCollision correctness
test('R44 Packet D source contracts: callback runners, frame tokens, closure-free pcall, PlayerManager, innate early exits', () => {
  const cbLua = readFileSync(join(rgon, 'api_callbacks.lua'), 'utf8');
  const hooksLua = readFileSync(join(rgon, 'api_hooks.lua'), 'utf8');
  const innateLua = readFileSync(join(rgon, 'api_innate.lua'), 'utf8');

  // api_callbacks.lua: param == nil shortcut, zero-alloc audit, per-list invalidation
  assert.ok(cbLua.includes('local function audit_same(list, n, param, pos, ent)'), 'zero-allocation in-place audit');
  assert.doesNotMatch(cbLua, /\blist_gen\b/);
  assert.ok(cbLua.includes('local index_by_id = {}') && cbLua.includes('ix.stale = true'));
  assert.equal((cbLua.match(/epoch ~= at_epoch or ix\.stale/g) || []).length, 4,
    'all four inline runners check the retained entry');
  assert.ok(cbLua.includes('epoch == at_epoch and not ix.stale'), 'iterator checks the retained entry');
  assert.ok((cbLua.match(/if param == nil and is_default then/g) || []).length >= 5,
    'iterator, run_first, run_no_return, run_false_break, and run_pre_render short-circuit param == nil');
  assert.ok(cbLua.includes('local add_cb = rawget(Isaac, "AddCallback")'), 'wraps AddCallback alongside AddPriorityCallback/RemoveCallback');
  assert.ok(!cbLua.includes('find(list, n, param)\n    local same ='), 'allocating find-and-compare audit removed');
  assert.ok(cbLua.includes('T.DEFAULT_META = DEFAULT_META') && cbLua.includes('T.DEFAULT_MATCH = DEFAULT_MATCH'));
  assert.ok(cbLua.includes('T.invalidate_list = function(list)'));

  // api_hooks.lua: explicit HandleCollision frame token, defer_disarm, note() pre-capture, slot 98, closure-free pcall, wants()
  assert.ok(hooksLua.includes('local tok = (col_seq << 16) | d'), 'unique packed integer frame token (no table sentinel)');
  assert.ok(hooksLua.includes('if d < 1 or d > col_depth or col_tok[d] ~= tok or col_self[d] ~= self then return end'),
    'after validates explicit token and self before unwinding');
  assert.ok(hooksLua.includes('for i = col_depth, d, -1 do'), 'clears popped and abandoned nested slots');
  assert.ok(hooksLua.includes('T.defer_disarm[info.slot]'), 'collision slot stays armed while in-flight');
  assert.ok(hooksLua.includes('not col_consumed[d] and col_pre[d] == id and col_self[d] == ent_ptr'),
    'note() captures collision frame before game_run and guards against filtered nested same-entity collisions');
  assert.ok(hooksLua.includes('kept and kept[i])') && !hooksLua.includes('kept and kept[i] or nil'),
    'multi-handler after preserves false as a legitimate kept value');
  assert.ok(hooksLua.includes('if r32(esp) == SITE then return false end')
    && hooksLua.includes('if k ~= nil then run(id, nil) end'),
    'slot 98 keeps 0x00810c97 check, avoids table sentinel, uses post_if_kept');
  assert.ok(!hooksLua.includes('pcall(function()'), 'no per-call pcall(function() ...) closures remain in api_hooks.lua');
  assert.ok(hooksLua.includes('local interest_gen = {}') && hooksLua.includes('if param == nil or param == -1 or param == false then return c.has end')
    || (hooksLua.includes('local interest_gen = {}') && hooksLua.includes('local WANTS_AUDIT = 256')
      && hooksLua.includes('local function is_default_list(list)')),
    'per-callback interest invalidation, custom-matcher fallback, and bounded negative revalidation');

  // rgon.lua: reusable snapshot PlayerManager iteration & reusable hot-hook slot pools
  const pmBlock = layer.slice(layer.indexOf('local PM = {}'), layer.indexOf('if rawget(_G, "PlayerManager")'));
  assert.ok(!pmBlock.includes('ipairs(players())'), 'internal PlayerManager queries avoid players() allocations');
  assert.ok(pmBlock.includes('local snap_buf, snap_busy = {}, false'), 'internal PlayerManager queries snapshot via reusable scratch array');
  assert.ok(pmBlock.includes('if p and '), 'internal PlayerManager queries guard against nil player');
  assert.ok(layer.includes('local function make_pool(slot)'), 'hot hooks reuse per-depth slot pools with defer_disarm');
  assert.ok(layer.includes('ac_push()') && layer.includes('pm_push()') && layer.includes('sfx_push()'),
    'AddCollectible, PickupMorph, and SfxPlay preserve args via reusable pools across guest body');
  assert.ok(layer.includes('ri32(self + 0x28), ri32(self + 0x2c), ri32(self + 0x30)'),
    'PickupMorph captures post-PRE signed 32-bit fields');

  // api_innate.lua: hoisted KINDS, lazy expired table, zero-wisp early exit before GetPtrHash
  assert.ok(innateLua.includes('local KINDS = { "c", "t" }'), 'immutable kind list hoisted to module local');
  assert.ok(!innateLua.includes('ipairs({ "c", "t" })'), 'no per-call kind list allocations');
  assert.ok(innateLua.includes('if not expired then expired = {} end'), 'expired table allocated lazily');
  const famIdx = innateLua.indexOf('listen(M.MC_FAMILIAR_UPDATE');
  const dmgIdx = innateLua.indexOf('listen(M.MC_ENTITY_TAKE_DMG');
  assert.ok(famIdx > 0 && innateLua.slice(famIdx, famIdx + 120).includes('if n_wisps <= 0 then return end')
    && innateLua.slice(famIdx, famIdx + 120).indexOf('n_wisps <= 0') < innateLua.slice(famIdx, famIdx + 120).indexOf('GetPtrHash'));
  assert.ok(dmgIdx > 0 && innateLua.slice(dmgIdx, dmgIdx + 220).includes('if n_wisps <= 0 then return end')
    && innateLua.slice(dmgIdx, dmgIdx + 220).indexOf('n_wisps <= 0') < innateLua.slice(dmgIdx, dmgIdx + 220).indexOf('GetPtrHash'));
});

test('RGON keeps scalars inline and separates PRE collision frames from Lua POST filters', () => {
  const hooksLua = readFileSync(join(rgon, 'api_hooks.lua'), 'utf8');
  const pre = host.slice(host.indexOf('int isaac_rgon_hook_pre('), host.indexOf('void isaac_rgon_hook_post('));
  const post = host.slice(host.indexOf('void isaac_rgon_hook_post('), host.indexOf('/* An instruction hook'));
  for (const [name, value] of Object.entries({
    SKIP_POST: '-3', FALSE: '-4', TRUE: '-5', INT_BASE: '-6', COL_C_BASE: '-0x30000000',
  })) {
    assert.match(host, new RegExp('#define RGON_REF_' + name + '\\s+\\(' + value + '\\)'));
  }
  assert.match(host, /#define RGON_REF_INT_MAX\s+0x1fffffff/);
  assert.match(host, /iv >= 0 && iv <= RGON_REF_INT_MAX\) return RGON_REF_INT_BASE - \(int\)iv/);
  assert.match(host, /if \(ref > 0\) lua_rawgeti\(L, LUA_REGISTRYINDEX, ref\)/);
  assert.match(post, /if \(f->ref > 0 && g_L == L\) luaL_unref/);
  for (const name of ['hook_col_pre', 'col_c_depth', 'col_c_take', 'col_c_set']) {
    assert.ok(host.includes('{"' + name + '", l_' + name + '}'), name + ' is on the private bridge');
    assert.ok(hooksLua.includes('B.' + name + '('), name + ' is used by the Lua layer');
  }
  assert.match(host, /#define RGON_COL_C_MAX\s+64u/);
  assert.match(host, /g_col_c_depth = 0;\s+memset\(g_col_pre, 0, sizeof g_col_pre\)/);
  const earlyPre = pre.slice(0, pre.indexOf('isaac_lua_host_enter('));
  const earlyPost = post.slice(0, post.indexOf('isaac_lua_host_enter('));
  assert.match(earlyPre, /filtered \|\| g_pre\[slot\] == LUA_NOREF/);
  assert.match(earlyPre, /g_col_c_depth < RGON_COL_C_MAX/);
  assert.match(earlyPre, /f->ref = RGON_REF_COL_C_BASE - \(int\)idx;\s+return 0;/);
  assert.match(earlyPost, /g_col_c_depth = idx;[\s\S]*frame->override >= 0[\s\S]*f->ref = LUA_NOREF;\s+return;/);
  assert.doesNotMatch(earlyPre + earlyPost, /\bluaL?_\w+\(/, 'C frame handling precedes all Lua API calls');
  assert.doesNotMatch(hooksLua, /\bpre_wants\b/);
  assert.ok(layer.includes('restrict_slots(B.hook_col_pre)'), 'hook restrictions apply to both arming paths');
});

test('compiled RGON hook registration follows the Lua VM across coroutine yields', (t) => {
  const sdk = process.env.EMSDK || join(homedir(), 'emsdk');
  const emcc = [process.env.EMCC, ...['emcc.exe', 'emcc'].map((name) =>
    join(sdk, 'upstream', 'emscripten', name))].find((p) => p && existsSync(p));
  const lua = join(root, 'output', 'recomp', 'host', 'lua');
  const lib = join(lua, 'liblua.a');
  if (!emcc || !existsSync(lib) || !existsSync(join(lua, 'src', 'lua.h'))) {
    return t.skip('needs emcc and the existing host Lua library');
  }
  // Link just the real registration functions. Unused guest calls drop out
  // at link time, so the test needs neither the game nor its lifted objects.
  const source = String.raw`
#include "host_rgon.c"

static void expose(lua_State *L) {
    luaL_openlibs(L);
    lua_register(L, "hook", l_hook);
    lua_register(L, "hook_col_pre", l_hook_col_pre);
}

static void run(lua_State *L, const char *script) {
    if (luaL_dostring(L, script)) {
        fprintf(stderr, "%s\n", lua_tostring(L, -1));
        exit(1);
    }
}

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "failed %s\n", #c); return 1; } } while (0)
int main(void) {
    lua_State *L = luaL_newstate(), *other = luaL_newstate();
    CHECK(L && other);
    hooks_reset(NULL);
    g_L = L;
    expose(L);
    expose(other);
    run(L, "co = coroutine.create(function() "
           "hook(12, function() return 17 end, function() end) "
           "hook_col_pre(12, 30, 40, false, {[11]=true}) coroutine.yield() "
           "hook(12, nil, nil) coroutine.yield() "
           "hook_col_pre(12) coroutine.yield() "
           "hook(12, function() return 23 end, nil) "
           "hook_col_pre(12, 30, 40, true, {}) end) "
           "assert(coroutine.resume(co))");
    CHECK(g_rgon_hook_on[12] && g_pre[12] > 0 && g_post[12] > 0);
    CHECK(g_col_pre[12].filter.active && g_col_pre[12].filter.n_params == 1);
    lua_rawgeti(L, LUA_REGISTRYINDEX, g_pre[12]);
    lua_call(L, 0, 1);
    CHECK(lua_tointeger(L, -1) == 17);
    lua_pop(L, 1);
    const char *reject =
        "for _, f in ipairs({hook, hook_col_pre}) do "
        "local ok, err = pcall(f, 12, nil, nil) "
        "assert(not ok and err:find('inactive hook state', 1, true)) end";
    run(other, reject);
    CHECK(g_pre[12] > 0 && g_post[12] > 0 && g_col_pre[12].filter.active);
    run(L, "assert(coroutine.resume(co))");
    CHECK(g_pre[12] == LUA_NOREF && g_post[12] == LUA_NOREF && g_rgon_hook_on[12]);
    run(L, "assert(coroutine.resume(co))");
    CHECK(!g_col_pre[12].filter.active && !g_rgon_hook_on[12]);
    run(L, "assert(coroutine.resume(co)) assert(coroutine.status(co) == 'dead')");
    CHECK(g_rgon_hook_on[12] && g_col_pre[12].filter.match_all);
    lua_rawgeti(L, LUA_REGISTRYINDEX, g_pre[12]);
    lua_call(L, 0, 1);
    CHECK(lua_tointeger(L, -1) == 23);
    lua_pop(L, 1);
    run(L, "hook(12, nil, nil) hook_col_pre(12)");
    CHECK(!g_rgon_hook_on[12]);
    isaac_rgon_on_close(L);
    run(other, reject);
    lua_close(other);
    lua_close(L);
    puts(LUA_RELEASE " coroutine and detached VM checks passed");
    return 0;
}
`;
  const dir = mkdtempSync(join(tmpdir(), 'rgon-vm-'));
  t.after(() => rmSync(dir, { recursive: true, force: true }));
  const out = join(dir, 'vm.cjs');
  const built = spawnSync(emcc, [
    '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2', '-ffunction-sections', '-Wl,--gc-sections',
    '-Iscripts/recomp/host/include', '-Iscripts/recomp/host/src', '-I', join(lua, 'src'),
    '-x', 'c', '-', '-L', lua, '-llua', '-sENVIRONMENT=node', '-sSINGLE_FILE=1', '-sEXIT_RUNTIME=1', '-o', out,
  ], { cwd: root, input: source, encoding: 'utf8', timeout: 120000 });
  assert.equal(built.status, 0, built.error?.message || built.stderr || built.stdout);
  const result = spawnSync(process.execPath, [out], { encoding: 'utf8', timeout: 30000 });
  assert.equal(result.status, 0, result.error?.message || result.stderr || result.stdout);
  assert.match(result.stdout, /Lua 5\.3\.\d+ coroutine and detached VM checks passed/);
  t.diagnostic(result.stdout.trim());
});

test('R44 runtime verification under Lua 5.3.x with C collision hooks and the legacy bridge', (t) => {
  const luaCandidates = [
    process.env.LUA,
    join(root, '..', 'lua53', 'lua53.exe'),
    join(root, '.scratch', 'lua53', 'lua53.exe'),
    'lua5.3', 'lua53', 'lua',
  ].filter(Boolean);
  const luaBin = luaCandidates.find((bin) => {
    if ((bin.includes('/') || bin.includes('\\')) && !existsSync(bin)) return false;
    const v = spawnSync(bin, ['-v'], { encoding: 'utf8', timeout: 5000 });
    return v.status === 0 && /Lua 5\.3/.test(`${v.stdout || ''}${v.stderr || ''}`);
  });
  if (!luaBin) { t.skip('no Lua 5.3.x runtime available to execute test_r44.lua'); return; }
  for (const mode of ['C', 'legacy']) {
    const r = spawnSync(luaBin, [join(rgon, 'test_r44.lua'), rgon, mode], { encoding: 'utf8', timeout: 30000 });
    assert.equal(r.status, 0, r.stdout + '\n' + r.stderr);
    const m = /RGON END (\d+) (\d+)\r?\n?$/.exec(r.stdout || '');
    assert.ok(m, 'missing RGON END summary in:\n' + r.stdout);
    assert.equal(Number(m[2]), 0, r.stdout);
    assert.ok(Number(m[1]) >= (mode === 'C' ? 110 : 101), r.stdout);
    assert.match(r.stdout, /RGON ok +warm dispatch and iterator bypass the weak index/);
    assert.match(r.stdout, /RGON ok +mid-walk append retires the shared index/);
    assert.match(r.stdout, /RGON ok +Lua collision tokens wrap from 8191 to 1/);
    assert.match(r.stdout, /RGON ok +silent NPC PRE Param edit recovers physical overrides on the next collision/);
    assert.match(r.stdout, /RGON ok +callback audit refreshes the PRE filter/);
    assert.match(r.stdout, /RGON ok +RenderActiveItem delivers pristine arguments to POST registered in the body/);
    assert.match(r.stdout, /RGON ok +unmatched HUD draws reuse snapshots/);
    assert.equal((r.stdout.match(/RGON ok +tear eligibility precedes nested charm changes/g) || []).length, 4);
    if (mode === 'C') {
      assert.match(r.stdout, /RGON ok +first physical-only override .* -- C/);
      assert.match(r.stdout, /RGON ok +mixed C -> Lua -> C collisions/);
      assert.match(r.stdout, /RGON ok +the 65th collision uses Lua/);
    } else {
      assert.match(r.stdout, /RGON ok +first physical-only override .* -- \d+/);
    }
    t.diagnostic(mode + ' bridge passed ' + m[1] + ' Lua checks');
  }
  const slotTable = readFileSync(join(rgon, 'hook_slots.lua'), 'utf8');
  const npc = /"Entity_NPC::HandleCollision"\] = \{ (\d+),/.exec(slotTable)[1];
  for (const range of ['0', npc + '-' + npc]) {
    const r = spawnSync(luaBin, [join(rgon, 'test_r44.lua'), rgon, 'C', range], { encoding: 'utf8', timeout: 30000 });
    assert.equal(r.status, 0, r.stdout + '\n' + r.stderr);
    assert.match(r.stdout, /RGON ok +restricted hook slots gate both C and Lua/);
  }
});
