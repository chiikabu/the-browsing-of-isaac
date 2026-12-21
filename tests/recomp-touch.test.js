import test from 'node:test';
import assert from 'node:assert/strict';
import { createTouchInput, stickKeys, twinAction } from '../scripts/recomp/web/touch_input.mjs';
import {
  touchMode, overlayShown, barDrawKey, backShown, nearestRow, rowTapConfirms,
  LOCK_STICKS_KEY, STICK_MODES, normalizeStickMode, nextStickMode, sticksTagLines,
  readStickModePref, readLockedPref, computeStickHome, pickStick, stepStick, sticksTagShown,
  BACK_SCREENS, characterMenuAction, easterEggsRowAt, computeBackRect,
} from '../scripts/recomp/web/touch_controls.mjs';
import { MENU } from '../scripts/recomp/web/touch_game.mjs';
import { tagLayout, TAG_ROOM } from '../scripts/recomp/web/menu_overlay.mjs';

// The native poll drains every queued edge before sampling key state. A down/up
// pair in one poll therefore cannot stand in for a usable game button press.
function nativeConsumer(consume = () => {}) {
  let frame = 0;
  const pending = [], keys = new Set(), received = [];
  const input = createTouchInput({
    emit: (key, down) => pending.push([key, down]),
    readFrame: () => frame,
  });
  function poll(update = true) {
    if (update) input.update();
    frame++;
    for (const [key, down] of pending.splice(0)) {
      if (down) keys.add(key); else keys.delete(key);
      received.push([frame, key, down]);
    }
    consume(keys);
    return [...keys].sort();
  }
  return { input, poll, received };
}

// Independent slice of SHA256 5129df723e64's native twin consumer:
// 0x791a9a..0x791bd8 gates active Action9/10 by Classic/Better and Action11.
// 0x7a3d86..0x7a3e88 gates pocket Action9/10; 0x6f0040/0x753bf0 select twins.
// PlayerUpdate 0x785bd2/0x785bd9 performs item/pocket use BEFORE 0x785be7 swap.
// Pocket 0x7a3f2b/0x7a3f49 reads the front, 0x7a3f9e..0x7a3ff2 shifts it out.
// A new Ctrl edge then rotates nonempty pocket pairs at 0x7a4331..0x7a4383,
// including the other twin's cards. That ordering is original game behavior.
// Yum Heart45: 0x5b5393..0x5b53d2 heals user+2/other+1; card26: 0x7b2546..99
// doubles only its user's hearts. Two complete charges and a reserve expose
// double use, wrong recipient, and modifier-only pre-action pocket rotation.
function nativeTwinConsumer(better) {
  const players = [19, 20].map((character, index) => ({
    character, hearts: 2 + index, maxHearts: 8, charge: 8, cards: [26, 2, 0, 0],
  })), uses = [];
  let previous = new Set();
  const h = nativeConsumer(keys => {
    const triggered = key => keys.has(key) && !previous.has(key);
    const control = keys.has('ctrl');
    for (const [index, player] of players.entries()) {
      const itemKey = better || index === 0 ? 'space' : 'q';
      const itemControl = better && index === 1;
      if (triggered(itemKey) && control === itemControl && player.charge >= 4) {
        player.charge -= 4;
        uses.push({ character: player.character, kind: 'item', item: 45 });
        for (const recipient of players) recipient.hearts = Math.min(recipient.maxHearts, recipient.hearts + (recipient === player ? 2 : 1));
      }
      const pocketKey = !better && index === 0 ? 'space' : 'q';
      const pocketControl = !better || index === 1;
      if (triggered(pocketKey) && control === pocketControl && player.cards[0]) {
        const card = player.cards.shift();
        player.cards.push(0);
        uses.push({ character: player.character, kind: 'pocket', card });
        if (card === 26) player.hearts = Math.min(player.maxHearts, player.hearts * 2);
      }
      if (triggered('ctrl')) for (let slot = 1; slot < 4; slot++) {
        if (player.cards[slot]) [player.cards[slot - 1], player.cards[slot]] = [player.cards[slot], player.cards[slot - 1]];
      }
    }
    previous = new Set(keys);
  });
  return { ...h, players, uses };
}

function assertTwinUse(h, action, before) {
  const character = action.startsWith('jacob-') ? 19 : 20, item = action.endsWith('-item');
  const used = h.players.find(player => player.character === character), old = before.find(player => player.character === character);
  const other = h.players.find(player => player.character !== character), untouched = before.find(player => player.character !== character);
  assert.deepEqual(h.uses, [item ? { character, kind: 'item', item: 45 } : { character, kind: 'pocket', card: 26 }]);
  assert.equal(used.charge, old.charge - (item ? 4 : 0));
  assert.equal(used.hearts, item ? old.hearts + 2 : old.hearts * 2);
  assert.equal(other.charge, untouched.charge);
  assert.equal(other.hearts, untouched.hearts + (item ? 1 : 0));
  assert.deepEqual([...other.cards].sort((a, b) => a - b), [...untouched.cards].sort((a, b) => a - b));
  if (item) assert.deepEqual([...used.cards].sort((a, b) => a - b), [...old.cards].sort((a, b) => a - b));
  else assert.deepEqual(used.cards, [2, 0, 0, 0]);
}

function samples(consumer, count, updatesPerFrame = 1) {
  return Array.from({ length: count }, () => {
    for (let i = 1; i < updatesPerFrame; i++) consumer.input.update();
    return consumer.poll();
  });
}

test('touch sticks select all eight movement and firing directions', () => {
  const d = Math.SQRT1_2;
  for (const [x, y, movement, firing] of [
    [0, -1, ['w'], ['up']],
    [d, -d, ['d', 'w'], ['right', 'up']],
    [1, 0, ['d'], ['right']],
    [d, d, ['d', 's'], ['down', 'right']],
    [0, 1, ['s'], ['down']],
    [-d, d, ['a', 's'], ['down', 'left']],
    [-1, 0, ['a'], ['left']],
    [-d, -d, ['a', 'w'], ['left', 'up']],
  ]) {
    assert.deepEqual(stickKeys(x, y).sort(), movement);
    assert.deepEqual(stickKeys(x, y, true).sort(), firing);
  }
});

test('touch stick deadzone is radial and cardinal sectors reject minor axis drift', () => {
  assert.deepEqual(stickKeys(0, 0), []);
  assert.deepEqual(stickKeys(0.18, 0), []);
  assert.deepEqual(stickKeys(-0.12, 0.12), []);
  assert.deepEqual(stickKeys(0.181, 0), ['d']);
  assert.deepEqual(stickKeys(0.13, -0.13).sort(), ['d', 'w']);
  assert.deepEqual(stickKeys(0.8, -0.32), ['d']);
  assert.deepEqual(stickKeys(0.8, -0.34).sort(), ['d', 'w']);
  assert.deepEqual(stickKeys(0.32, -0.8, true), ['up']);
});

test('held touch keys stay down until every independent owner releases', () => {
  const h = nativeConsumer(), { input } = h;
  input.setKeys('move', ['w', 'd', 'w']);
  input.setKeys('extra', ['d']);
  input.setKeys('extra', ['d']);
  assert.deepEqual(h.poll(), ['d', 'w']);
  input.release('move');
  assert.deepEqual(h.poll(), ['d']);
  input.release('unknown');
  input.setKeys('extra', ['d', 's']);
  assert.deepEqual(h.poll(), ['d', 's']);
  input.setKeys('extra', ['s']);
  assert.deepEqual(h.poll(), ['s']);
  input.release('extra');
  assert.deepEqual(h.poll(), []);
  assert.deepEqual(h.received.filter(([, key]) => key === 'd'), [[1, 'd', true], [4, 'd', false]]);
  assert.deepEqual(h.received.filter(([, key]) => key === 'w'), [[1, 'w', true], [2, 'w', false]]);
});

test('quick touch taps survive finger release for two native polls', () => {
  const h = nativeConsumer();
  h.input.tap('bomb', 'e');
  h.input.release('bomb');
  assert.deepEqual(samples(h, 4), [['e'], ['e'], [], []]);
});

test('browser updates without native frames never advance a tap', () => {
  const h = nativeConsumer();
  h.input.tap('pause', 'escape');
  for (let i = 0; i < 64; i++) h.input.update();
  assert.deepEqual(h.poll(), ['escape']);
  for (let i = 0; i < 64; i++) h.input.update();
  assert.deepEqual(h.poll(), ['escape']);
  for (let i = 0; i < 64; i++) h.input.update();
  assert.deepEqual(h.poll(), []);
  assert.deepEqual(h.received, [[1, 'escape', true], [3, 'escape', false]]);
});

test('queued repeated characters retain a native release frame', () => {
  const h = nativeConsumer();
  h.input.tap('seed', 'a');
  h.input.tap('seed', 'a');
  assert.deepEqual(samples(h, 7, 16), [['a'], ['a'], [], ['a'], ['a'], [], []]);
});

test('Classic and Better twin actions consume front inventory once on the intended actor', () => {
  for (const better of [false, true]) for (const aligning of [false, true]) for (const action of ['jacob-item', 'esau-item', 'jacob-pocket', 'esau-pocket']) {
    const h = nativeTwinConsumer(better), binding = twinAction(action, better);
    if (aligning) {
      h.input.setKeys('jacob-only', ['ctrl']);
      h.poll();
      for (const player of h.players) player.cards = [26, 2, 0, 0];
    }
    const before = structuredClone(h.players);
    h.input.tap(action, binding.key, binding.control);
    samples(h, 8, 16);
    assertTwinUse(h, action, before);
    assert.deepEqual(h.poll(), aligning ? ['ctrl'] : []);
    h.input.release('jacob-only');
    assert.deepEqual(h.poll(), []);
  }
});

test('queued conflicting twin taps preserve FIFO actor and front-card semantics', () => {
  for (const better of [false, true]) {
    const h = nativeTwinConsumer(better);
    for (const action of ['jacob-pocket', 'jacob-item', 'esau-pocket']) {
      const binding = twinAction(action, better);
      h.input.tap(action, binding.key, binding.control);
    }
    samples(h, 14, 16);
    assert.deepEqual(h.uses, [
      { character: 19, kind: 'pocket', card: 26 },
      { character: 19, kind: 'item', item: 45 },
      // Classic Ctrl+Space legitimately rotates Esau's pocket after Jacob uses
      // his front card. Esau must later use that current front, not skip it.
      { character: 20, kind: 'pocket', card: better ? 26 : 2 },
    ]);
    assert.equal(h.players[0].hearts, 6);
    assert.equal(h.players[1].hearts, better ? 8 : 4);
    assert.deepEqual(h.players.map(player => player.charge), [4, 8]);
    assert.deepEqual(h.players[0].cards, [2, 0, 0, 0]);
    assert.deepEqual(h.players[1].cards, [better ? 2 : 26, 0, 0, 0]);
    assert.deepEqual(h.poll(), []);
  }
});

test('unmodified twin items suppress Jacob-only holds and restore remaining owners without action overlap', () => {
  for (const better of [false, true]) {
    const h = nativeTwinConsumer(better), { input } = h;
    input.setKeys('move', ['w']);
    input.setKeys('align-a', ['ctrl']);
    input.setKeys('align-b', ['ctrl']);
    assert.deepEqual(h.poll(), ['ctrl', 'w']);
    // Inventory is granted after the original Jacob-only Ctrl swap, as in a
    // running game. Restoring that owner may swap cards, never use them.
    for (const player of h.players) player.cards = [26, 2, 0, 0];
    const before = structuredClone(h.players);
    input.tap('item', 'space', false);
    input.release('align-a');
    const states = samples(h, 6);
    assert(states.filter(keys => keys.includes('space')).length >= 2);
    assert(states.filter(keys => keys.includes('space')).every(keys => !keys.includes('ctrl')));
    assertTwinUse(h, 'jacob-item', before);
    assert.deepEqual(states.at(-1), ['ctrl', 'w']);
    input.release('align-b');
    assert.deepEqual(h.poll(), ['w']);
    input.release('move');
    assert.deepEqual(h.poll(), []);
  }
});

test('modifier restoration tracks holds added and removed during an action', () => {
  const h = nativeConsumer(), { input } = h;
  input.setKeys('old-align', ['ctrl']);
  assert.deepEqual(h.poll(), ['ctrl']);
  input.tap('esau', 'q', true);
  assert.deepEqual(h.poll(), ['ctrl', 'q']);
  input.release('old-align');
  const esau = samples(h, 5);
  assert(esau.filter(keys => keys.includes('q')).every(keys => keys.includes('ctrl')));
  assert.deepEqual(esau.at(-1), []);
  input.tap('jacob', 'space', false);
  assert.deepEqual(h.poll(), ['space']);
  input.setKeys('new-align', ['ctrl']);
  const jacob = samples(h, 5);
  assert(jacob.filter(keys => keys.includes('space')).every(keys => !keys.includes('ctrl')));
  assert.deepEqual(jacob.at(-1), ['ctrl']);
  const actionUp = h.received.find(([frame, key, down]) => key === 'space' && !down)[0];
  const restored = h.received.find(([frame, key, down]) => frame > actionUp && key === 'ctrl' && down)[0];
  assert(restored > actionUp, 'Ctrl restoration must wait for an observed action release');
  input.release('new-align');
  assert.deepEqual(h.poll(), []);
});

test('reset cancels held keys and every queued action before and after native boundaries', () => {
  for (const waiting of [false, true]) for (const pollsBeforeRelease of [0, 1, 2, 4]) {
    const h = nativeConsumer(), { input } = h;
    input.setKeys('sticks', ['w', 'left']);
    if (waiting) {
      input.setKeys('previous-item', ['space']);
      h.poll();
      input.release('previous-item');
    }
    input.press('item', 'space', true);
    input.tap('queued-tap', 'q', false);
    input.press('queued-press', 'e');
    samples(h, pollsBeforeRelease);
    input.release('item');
    input.reset();
    input.reset();
    assert.deepEqual(samples(h, 10), Array.from({ length: 10 }, () => []));
    input.press('fresh', 'e');
    input.release('fresh');
    assert.deepEqual(samples(h, 4), [['e'], ['e'], [], []]);
  }
});

test('held item presses support dice selection while quick presses still span two polls', () => {
  const h = nativeConsumer(), { input } = h;
  input.press('dice', 'space', false);
  assert.deepEqual(samples(h, 9), Array.from({ length: 9 }, () => ['space']));
  input.release('dice');
  assert.deepEqual(samples(h, 2), [[], []]);
  input.press('quick-item', 'space', false);
  input.release('quick-item');
  const quick = samples(h, 5);
  assert.equal(quick.filter(keys => keys.includes('space')).length, 2);
  assert.deepEqual(quick.at(-1), []);
});

test('held twin pockets keep the reserve and modifier until finger release', () => {
  const h = nativeTwinConsumer(false), before = structuredClone(h.players);
  h.input.press('jacob-pocket', 'space', true);
  assert.deepEqual(samples(h, 10, 16), Array.from({ length: 10 }, () => ['ctrl', 'space']));
  assertTwinUse(h, 'jacob-pocket', before);
  h.input.release('jacob-pocket');
  const released = samples(h, 4, 16);
  assert(released.every(keys => !keys.includes('space')));
  assert.deepEqual(released.at(-1), []);
  assertTwinUse(h, 'jacob-pocket', before);
});

test('a twin pocket released before its first native poll still consumes the front once', () => {
  const h = nativeTwinConsumer(false), before = structuredClone(h.players);
  h.input.press('jacob-pocket', 'space', true);
  h.input.release('jacob-pocket');
  const states = samples(h, 8, 16);
  assert.equal(states.filter(keys => keys.includes('space')).length, 2);
  assertTwinUse(h, 'jacob-pocket', before);
  assert.deepEqual(h.poll(), []);
});

test('released queued presses still deliver once after the preceding item hold', () => {
  const h = nativeTwinConsumer(false), { input } = h;
  input.press('dice', 'space', false);
  samples(h, 2);
  input.press('pocket', 'q', true);
  input.release('pocket');
  samples(h, 5);
  assert.deepEqual(h.uses, [{ character: 19, kind: 'item', item: 45 }]);
  input.release('dice');
  samples(h, 8);
  assert.deepEqual(h.uses, [
    { character: 19, kind: 'item', item: 45 },
    { character: 20, kind: 'pocket', card: 26 },
  ]);
  assert.deepEqual(h.players.map(player => player.charge), [4, 8]);
  assert.equal(h.players[1].hearts, 8);
  assert.deepEqual(h.players[1].cards, [2, 0, 0, 0]);
  assert.deepEqual(h.poll(), []);
});

test('late browser updates never catch up through newly emitted release boundaries', () => {
  const h = nativeConsumer();
  h.input.tap('pocket', 'space', true);
  for (let i = 0; i < 20; i++) assert.deepEqual(h.poll(false), ['ctrl', 'space']);
  h.input.update();
  for (let i = 0; i < 16; i++) h.input.update();
  assert.deepEqual(h.poll(false), ['ctrl']);
  h.input.tap('next', 'q', false);
  for (let i = 0; i < 20; i++) assert.deepEqual(h.poll(false), ['q']);
  h.input.update();
  for (let i = 0; i < 16; i++) h.input.update();
  assert.deepEqual(h.poll(false), []);
  assert.deepEqual(h.poll(), []);
});

test('queued Ctrl taps wait for a held owner and an observed release', () => {
  const h = nativeConsumer();
  h.input.setKeys('drop', ['ctrl']);
  assert.deepEqual(h.poll(), ['ctrl']);
  h.input.tap('swap', 'ctrl');
  assert.deepEqual(h.poll(), ['ctrl']);
  h.input.release('drop');
  assert.deepEqual(samples(h, 5), [[], ['ctrl'], ['ctrl'], [], []]);
});

test('held keys joining a chord postpone restoration until their release is observed', () => {
  const h = nativeConsumer();
  h.input.tap('pocket', 'space', true);
  h.input.setKeys('other-finger', ['space']);
  assert.deepEqual(samples(h, 5, 16), Array.from({ length: 5 }, () => ['ctrl', 'space']));
  h.input.release('other-finger');
  assert.deepEqual(samples(h, 2, 16), [['ctrl'], []]);
});

test('a pending action release defers the whole chord without rotating the front card', () => {
  const h = nativeTwinConsumer(false), { input } = h;
  input.setKeys('previous-item', ['space']);
  h.poll();
  // Reset fixture after that independently held item was used.
  h.uses.length = 0;
  Object.assign(h.players[0], { hearts: 2, charge: 8, cards: [26, 2, 0, 0] });
  Object.assign(h.players[1], { hearts: 3, charge: 8, cards: [26, 2, 0, 0] });
  const before = structuredClone(h.players);
  input.release('previous-item');
  input.tap('jacob-pocket', 'space', true);
  // Another key owner must not force the waiting action down under old Ctrl.
  input.setKeys('joining-owner', ['space']);
  assert.deepEqual(h.poll(), []);
  assert.deepEqual(h.players, before);
  samples(h, 5, 16);
  assertTwinUse(h, 'jacob-pocket', before);
  input.release('joining-owner');
  samples(h, 3, 16);
  assert.deepEqual(h.poll(), []);
});

test('queued Ctrl swap after a twin chord rotates the remaining front pocket', () => {
  const h = nativeTwinConsumer(false);
  h.players[0].cards = [26, 2, 3, 0];
  h.input.tap('jacob-pocket', 'space', true);
  h.input.tap('swap', 'ctrl');
  samples(h, 10, 16);
  // Pocket use shifts to [2,3], then the chord's initial Ctrl rotates [3,2].
  // A separate SWAP needs a fresh native Action11 trigger to rotate [2,3].
  assert.deepEqual(h.uses, [{ character: 19, kind: 'pocket', card: 26 }]);
  assert.deepEqual(h.players[0].cards, [2, 3, 0, 0]);
  assert.deepEqual(h.players[1].cards, [26, 2, 0, 0]);
  assert.deepEqual(h.players.map(player => player.hearts), [4, 3]);
  assert.deepEqual(h.players.map(player => player.charge), [8, 8]);
  assert.deepEqual(h.poll(), []);
});

test('a room transition keeps a played run in game mode, and only a played one', () => {
  const live = { available: true, running: true, transit: false, paused: false, dead: false };
  const crossing = { ...live, running: false, transit: true };
  assert.equal(touchMode('menu', live), 'game');
  assert.equal(touchMode('game', crossing), 'game', 'thumbs held through a door keep working');
  assert.equal(touchMode('menu', crossing), 'menu', 'a transition does not start game mode from a menu');
  assert.equal(touchMode('off', crossing), 'menu');
  assert.equal(touchMode('game', { ...crossing, paused: true }), 'menu', 'the pause paper is a menu');
  assert.equal(touchMode('game', { ...crossing, dead: true }), 'menu', 'the death paper is a menu');
  assert.equal(touchMode('game', { ...crossing, transit: false }), 'menu', 'no run and no transition is a menu');
  assert.equal(touchMode('game', { ...live, available: false }), 'off');
});

test('the bar, the pause mark and the sticks hide for menus and cinematics', () => {
  assert.equal(overlayShown('game', false), true);
  assert.equal(overlayShown('game', true), false, 'a VS card or a nightmare shows no HUD');
  assert.equal(overlayShown('menu', false), false);
  assert.equal(overlayShown('off', false), false);
});

test('the bar redraws when a cinematic starts or ends, and not otherwise', () => {
  const plan = { items: [{ kind: 'bomb', player: { bombs: 3, goldenBomb: false } }] };
  const key = (cinematic, bombs = 3) => barDrawKey({ items: [{ ...plan.items[0], player: { bombs, goldenBomb: false } }] }, new Set(), 2, false, 'game', cinematic);
  assert.notEqual(key(true), key(false), 'a VS card hides the bar, so the drawing must run');
  assert.equal(key(false), key(false), 'nothing changed, nothing redrawn');
  assert.notEqual(key(false, 4), key(false, 3), 'a bomb picked up redraws it');
});

test('the corner BACK sticker: menus with somewhere to go back to and no BACK paper of their own', () => {
  const at = (menu, extra = {}) => ({ running: false, cutscene: false, menu, ...extra });
  // main menu, WHO AM I?, easter eggs, challenges, stats, options, MODS, online
  for (const screen of [3, 5, 6, 7, 9, 10, 16, 19]) assert.equal(backShown('menu', at(screen), screen), true, `screen ${screen}`);
  // the title has nowhere to go; the file screen draws its own BACK paper
  for (const screen of [1, 2, -1]) assert.equal(backShown('menu', at(screen), screen), false, `screen ${screen}`);
  assert.equal(backShown('menu', at('edit-file'), 2), true, 'EDIT FILE over the file screen');
  assert.equal(backShown('menu', at('mods'), 16), false, 'the mod browser draws its own BACK');
  assert.equal(backShown('game', at(3), 3), false, 'never over a room');
  assert.equal(backShown('menu', at(5, { running: true }), 5), false, 'not on the pause or death paper');
  assert.equal(backShown('menu', at(3, { cutscene: true }), 3), false, 'not over a cutscene');
});

test('a tap picks the nearest row within reach; between the papers it picks none', () => {
  const rows = [68, 90, 113, 136, 158, 180];
  assert.equal(nearestRow(rows, 68, 15), 0);
  assert.equal(nearestRow(rows, 78, 15), 0, 'nearer NEW RUN than CONTINUE');
  assert.equal(nearestRow(rows, 80, 15), 1, 'nearer CONTINUE');
  assert.equal(nearestRow(rows, 79, 15), 0, 'exactly between two rows: the upper one');
  assert.equal(nearestRow(rows, 195, 15), 5, 'just under the last row is still the last row');
  assert.equal(nearestRow(rows, 196, 15), -1, 'past reach: nothing');
  assert.equal(nearestRow(rows, 40, 15), -1);
  assert.equal(nearestRow([], 40, 15), -1);
});

test('rows closer than a fingertip are chosen first and confirmed on the chosen row', () => {
  assert.equal(rowTapConfirms(2, 0, 22 * 0.81), false, 'an upright phone: 18 px rows');
  assert.equal(rowTapConfirms(2, 2, 22 * 0.81), true, 'the chosen row confirms');
  assert.equal(rowTapConfirms(2, 0, 22 * 1.44), false, 'a phone on its side: 32 px rows');
  assert.equal(rowTapConfirms(2, 0, 22 * 2.5), true, 'a tablet: 55 px rows confirm at once');
  assert.equal(rowTapConfirms(2, 0, 40), true, 'a fingertip apart is enough');
  assert.equal(rowTapConfirms(2, 0, 39.9), false);
});

test('the MOD BROWSER note fits its words inside the leaning paper', () => {
  // a font of 10 px wide caps, glyphs 4..20 px down their line
  const font = { chars: new Map([...'MOD BROWSERTAPHEREPS'].map((ch) => [ch.codePointAt(0), { yo: 4, h: 16 }])) };
  const measure = (t) => t.length * 10;
  const two = tagLayout(['MOD BROWSER', 'TAP HERE'], measure, font);
  assert.ok(two.wide * two.zoom <= TAG_ROOM[0], `the widest line fits: ${two.wide * two.zoom}`);
  assert.ok(two.tall * two.zoom <= TAG_ROOM[1], `the stack fits: ${two.tall * two.zoom}`);
  assert.ok(two.zoom <= 0.8, 'never larger than four fifths of the menu font');
  // the ink is centred on the face: first line's top + glyph top, last line's bottom
  const inkTop = two.top + 4, inkBottom = two.top + two.pitch + 20;
  assert.equal(inkTop + inkBottom, 0);
  // a long line shrinks the zoom to fit rather than spilling off the paper
  const long = tagLayout(['A MUCH LONGER LINE OF WORDS'], measure, font);
  assert.ok(long.wide * long.zoom <= TAG_ROOM[0] + 1e-9 && long.zoom < 0.8);
});

test('issue #29: locked joystick preference reads URL override then localStorage safely', () => {
  const store = (val) => ({ getItem: (k) => (k === LOCK_STICKS_KEY ? val : null) });
  assert.equal(readLockedPref('', store(null)), false);
  assert.equal(readLockedPref('', store('1')), true);
  assert.equal(readLockedPref('', store('0')), false);
  assert.equal(readLockedPref('?locksticks=1', store('0')), true, 'query ?locksticks=1 overrides stored off');
  assert.equal(readLockedPref('?locksticks=0', store('1')), false, 'query ?locksticks=0 overrides stored on');
  const throwing = { getItem() { throw new Error('blocked'); } };
  assert.equal(readLockedPref('', throwing), false, 'storage errors degrade safely');
});

test('issue #29: stepStick pins the base in locked mode (zero thumb drift) and follows in floating mode', () => {
  const bounds = { x0: 60, x1: 780, y0: 60, y1: 330 };
  // Locked: dragging far past the rim keeps bx/by fixed and clamps knob at full radius
  const locked = stepStick({ bx: 120, by: 260, cx: 400, cy: 260, radius: 52, locked: true, bounds });
  assert.equal(locked.bx, 120);
  assert.equal(locked.by, 260);
  assert.equal(Math.round(locked.dx), 52);
  assert.equal(Math.round(locked.dy), 0);
  assert.equal(locked.nx, 1);
  assert.equal(locked.ny, 0);

  // Locked: reversing back left of the fixed base immediately aims left without drift
  const reversed = stepStick({ bx: 120, by: 260, cx: 40, cy: 260, radius: 52, locked: true, bounds });
  assert.equal(reversed.bx, 120);
  assert.equal(reversed.by, 260);
  assert.equal(reversed.nx, -1);

  // Floating: dragging past the rim pulls the base behind the thumb within bounds
  const floating = stepStick({ bx: 120, by: 260, cx: 400, cy: 260, radius: 52, locked: false, bounds });
  assert.equal(Math.round(floating.bx), 348, 'base followed to one radius behind cx');
  assert.equal(floating.by, 260);
  assert.equal(Math.round(floating.dx), 52);
});

test('issue #29: computeStickHome places sticks inside safe viewport bounds in landscape and portrait', () => {
  // Landscape phone (844x390) with notch safe-area insets
  const lm = computeStickHome('move', { width: 844, height: 390, stageBottom: 390, radius: 52, insetLeft: 44, insetRight: 44, insetBottom: 21 });
  const lf = computeStickHome('fire', { width: 844, height: 390, stageBottom: 390, radius: 52, insetLeft: 44, insetRight: 44, insetBottom: 21 });
  assert.ok(lm.x >= 44 + 52 + 16, `move stick clears left safe area (${lm.x})`);
  assert.ok(lf.x <= 844 - 44 - 52 - 16, `fire stick clears right safe area (${lf.x})`);
  assert.ok(lm.y + 52 <= 390 - 21, `sticks clear bottom safe area (${lm.y})`);
  assert.equal(lm.y, lf.y);

  // Portrait phone (390x844) with stage at top 250px
  const pm = computeStickHome('move', { width: 390, height: 844, stageBottom: 250, barBottom: 320, radius: 52 });
  const pf = computeStickHome('fire', { width: 390, height: 844, stageBottom: 250, barBottom: 320, radius: 52 });
  assert.ok(pm.x < 195 && pf.x > 195);
  assert.ok(pm.y > 320 + 52, 'portrait sticks sit below item bar');
  assert.ok(pm.y + 52 < 844);
});

test('issue #29: pickStick never steals the opposite stick in locked mode', () => {
  assert.equal(pickStick({ cx: 100, width: 800, locked: true, moveBusy: false, fireBusy: false }), 'move');
  assert.equal(pickStick({ cx: 120, width: 800, locked: true, moveBusy: true, fireBusy: false }), null, 'second left touch does not steal fire stick');
  assert.equal(pickStick({ cx: 700, width: 800, locked: true, moveBusy: false, fireBusy: true }), null, 'second right touch does not steal move stick');
  assert.equal(pickStick({ cx: 120, width: 800, locked: false, moveBusy: true, fireBusy: false }), 'fire', 'floating mode keeps fallback behavior');
});

test('issue #29: sticksTagShown displays LOCK STICKS only on touch Pause or settled Main Options', () => {
  const base = { enabled: true, ready: true, modalOpen: false, running: false, paused: false, screen: 10, still: true };
  assert.equal(sticksTagShown(base), true, 'settled Main Menu Options');
  assert.equal(sticksTagShown({ ...base, still: false }), false, 'wait for Options camera to settle');
  assert.equal(sticksTagShown({ ...base, screen: 3 }), false, 'not on Main Menu paper');
  assert.equal(sticksTagShown({ ...base, running: true, paused: true, screen: 3, still: false }), true, 'shown on in-run Pause');
  assert.equal(sticksTagShown({ ...base, running: true, paused: false }), false, 'hidden during active gameplay');
  assert.equal(sticksTagShown({ ...base, enabled: false }), false, 'never shown on desktop');
  assert.equal(sticksTagShown({ ...base, modalOpen: true }), false, 'hidden behind modals');
});

test('R39 #40: touch_controls skips unchanged frames, caches stageBox getBoundingClientRect, and guards DOM toggles', async () => {
  const { createTouchControls } = await import('../scripts/recomp/web/touch_controls.mjs');
  const makeClassList = () => {
    const s = new Set();
    let writes = 0;
    return {
      get writes() { return writes; },
      add: (...a) => { for (const x of a) { s.add(x); writes += 1; } },
      remove: (...a) => { for (const x of a) { s.delete(x); writes += 1; } },
      contains: (x) => s.has(x),
      toggle: (x, f) => { writes += 1; const on = f === undefined ? !s.has(x) : !!f; if (on) s.add(x); else s.delete(x); return on; },
    };
  };
  const makeCtx = () => ({ imageSmoothingEnabled: false, clearRect() {}, drawImage() {}, fillRect() {} });
  const makeEl = (tag) => {
    const el = {
      tagName: tag.toUpperCase(), id: '', className: '', dataset: {}, style: {}, hidden: false,
      width: 0, height: 0, value: '',
      classList: makeClassList(),
      _listeners: new Map(),
      setAttribute() {}, remove() {}, append() {}, focus() {}, blur() {},
      addEventListener(k, fn) { if (!this._listeners.has(k)) this._listeners.set(k, []); this._listeners.get(k).push(fn); },
      removeEventListener(k, fn) { const l = this._listeners.get(k); if (l) this._listeners.set(k, l.filter((x) => x !== fn)); },
      getContext: () => makeCtx(),
      querySelector(sel) {
        if (sel === '.touch-bar') return barEl;
        if (sel === '.touch-keys') return keysEl;
        if (sel === '.touch-back') return backEl;
        if (sel === '.touch-pad') return padEl;
        if (sel === '.touch-stick-knob') return makeEl('span');
        return makeEl('div');
      },
      querySelectorAll() { return [moveEl, fireEl]; },
      set innerHTML(_v) {},
      contains() { return false; },
    };
    return el;
  };
  const barEl = makeEl('canvas'), keysEl = makeEl('input'), backEl = makeEl('canvas'), padEl = makeEl('div');
  const moveEl = makeEl('div'); moveEl.dataset.stick = 'move';
  const fireEl = makeEl('div'); fireEl.dataset.stick = 'fire';
  const mainEl = makeEl('main');
  const stageEl = makeEl('div');
  let rectCalls = 0;
  stageEl.getBoundingClientRect = () => { rectCalls += 1; return { left: 0, top: 0, width: 960, height: 540 }; };
  const docEl = makeEl('html');

  const rafQueue = [];
  const winListeners = new Map(), docListeners = new Map(), intervals = new Map(), holds = new Map();
  const edges = [];
  let layer, paints = 0, guest = null;
  mainEl.append = (el) => { layer = el; };
  barEl.getContext = () => ({ ...makeCtx(), clearRect() { paints++; } });
  const prev = {
    window: globalThis.window, document: globalThis.document, location: globalThis.location,
    requestAnimationFrame: globalThis.requestAnimationFrame, cancelAnimationFrame: globalThis.cancelAnimationFrame,
    innerWidth: globalThis.innerWidth, innerHeight: globalThis.innerHeight,
    getComputedStyle: globalThis.getComputedStyle, ResizeObserver: globalThis.ResizeObserver,
    setInterval, clearInterval, setTimeout, clearTimeout,
  };
  globalThis.setInterval = (fn, ms) => { intervals.set(fn, ms); return fn; };
  globalThis.clearInterval = (id) => intervals.delete(id);
  globalThis.setTimeout = (fn, ms) => { holds.set(fn, ms); return fn; };
  globalThis.clearTimeout = (id) => holds.delete(id);
  let frame = 10;
  globalThis.innerWidth = 960;
  globalThis.innerHeight = 540;
  globalThis.getComputedStyle = () => ({ paddingLeft: '0', paddingRight: '0', paddingBottom: '0' });
  globalThis.ResizeObserver = undefined;
  globalThis.location = { search: '?touch=1' };
  globalThis.requestAnimationFrame = (fn) => { rafQueue.push(fn); return rafQueue.length; };
  globalThis.cancelAnimationFrame = () => {};
  globalThis.document = {
    hidden: false, activeElement: null, documentElement: docEl,
    querySelector: (s) => (s === 'main' ? mainEl : null),
    getElementById: (id) => (id === 'stage' ? stageEl : null),
    createElement: (t) => makeEl(t),
    addEventListener(k, fn) { if (!docListeners.has(k)) docListeners.set(k, []); docListeners.get(k).push(fn); },
    removeEventListener(k, fn) { const l = docListeners.get(k); if (l) docListeners.set(k, l.filter((x) => x !== fn)); },
  };
  globalThis.window = {
    isaacFrame: frame,
    matchMedia: () => ({ matches: true, addEventListener() {}, removeEventListener() {} }),
    addEventListener(k, fn) { if (!winListeners.has(k)) winListeners.set(k, []); winListeners.get(k).push(fn); },
    removeEventListener(k, fn) { const l = winListeners.get(k); if (l) winListeners.set(k, l.filter((x) => x !== fn)); },
  };

  try {
    let reads = 0;
    const tc = createTouchControls({
      readFrame: () => frame,
      readState: () => {
        reads += 1;
        return { ready: true, running: true, transit: false, cinematic: false, cutscene: false, paused: false, menu: 0, twins: false, better: false, frame, blocked: false };
      },
      emit: (key, down) => edges.push([key, down]),
      guest: () => guest,
      readAsset: async () => null,
    });
    // Drain initial rAF ticks while frame stays fixed at 10
    const stepRaf = () => { const fn = rafQueue.shift(); if (fn) fn(16); };
    stepRaf(); // first tick processes frame 10
    const readsAfterFirst = reads;
    const rectAfterFirst = rectCalls;
    const docWritesAfterFirst = docEl.classList.writes;

    // 5 more rAF ticks on the exact same isaacFrame: zero readState, zero getBoundingClientRect, zero doc classList writes!
    for (let i = 0; i < 5; i++) stepRaf();
    assert.equal(reads, readsAfterFirst, 'unchanged isaacFrame skips refresh/readState');
    assert.equal(rectCalls, rectAfterFirst, 'stageBox is cached with zero per-frame getBoundingClientRect');
    assert.equal(docEl.classList.writes, docWritesAfterFirst, 'no redundant documentElement.classList toggles');

    // Advance frame: refresh runs once, stageBox STILL stays cached (no getBoundingClientRect!)
    frame = 11;
    globalThis.window.isaacFrame = frame;
    stepRaf();
    assert.equal(reads, readsAfterFirst + 1, 'new frame triggers refresh once');
    assert.equal(rectCalls, rectAfterFirst, 'stageBox stays cached across frames');
    assert.equal(docEl.classList.writes, docWritesAfterFirst, 'unchanged class flags do not touch DOM');

    // Resize invalidates stageBox cache and triggers fresh layout
    for (const fn of winListeners.get('resize') || []) fn();
    stepRaf();
    assert.ok(rectCalls > rectAfterFirst, 'resize invalidates cached stageBox');

    // Exercise the live bar on fresh readRun snapshots, including charge
    // metadata changes with the same active item ID and input ownership.
    const mgr = 0x100000, game = 0x200000, player = 0x300000, item = 0x400000;
    const words = new Map([
      [0xc7169c, mgr], [0xc71678, game], [game + 0x1baa8, 1000], [game + 0x1baac, 1004], [1000, player],
      [player + 0x16c0, 1], [player + 0x1580, 1], [mgr + 0x2a404, 2000], [mgr + 0x2a408, 2008], [2004, item],
      [item + 0x74, 6], [player + 0x13c0, 19],
    ]);
    guest = { u8: (a) => words.get(a) || 0, u32: (a) => words.get(a) || 0 };
    const advance = () => { frame++; stepRaf(); };
    advance();
    const baseline = paints;
    const stringify = JSON.stringify;
    try {
      JSON.stringify = () => { throw new Error('unexpected frame serialization'); };
      for (let i = 0; i < 10; i++) advance();
    } finally { JSON.stringify = stringify; }
    assert.equal(paints, baseline, 'identical visual state is cached');
    for (const [at, value] of [[item + 0x74, 3], [item + 0xac, 1], [item + 0xac, 2], [player + 0x1588, 2],
      [player + 0x1364, 2], [player + 0x1361, 1], [player + 0x17a4, 2], [player + 0x15c0, 3]]) {
      const before = paints;
      words.set(at, value);
      advance();
      assert.equal(paints, before + 1, 'bar invalidates field ' + at.toString(16));
    }
    const send = (name, id, x = 30, y = 248) => {
      const ev = { button: 0, pointerId: id, pointerType: 'touch', clientX: x * 2, clientY: y * 2,
        preventDefault() {}, stopPropagation() {} };
      for (const fn of layer._listeners.get(name)) fn(ev);
    };
    const fire = (listeners, event) => { for (const fn of listeners.get(event)) fn(); };
    const hide = (hidden) => { document.hidden = hidden; fire(docListeners, 'visibilitychange'); };
    assert.deepEqual([...intervals.values()], [50]);
    send('pointerdown', 1);
    send('pointerdown', 2);
    assert.equal(holds.size, 2);
    const stale = [...holds.keys()];
    fire(winListeners, 'blur');
    assert.equal(holds.size, 0, 'blur cancels every pending hold');
    stale.forEach((fn) => fn());
    assert.deepEqual(edges, []);
    fire(winListeners, 'focus');
    send('pointerdown', 3);
    holds.keys().next().value();
    assert.deepEqual(edges.at(-1), ['ctrl', true]);
    send('pointercancel', 3);
    assert.deepEqual(edges.at(-1), ['ctrl', false]);
    send('pointerdown', 4, 370, 12);
    send('pointerdown', 5);
    assert.deepEqual(edges.at(-1), ['ctrl', true], 'Jacob freeze owns ctrl');
    hide(true);
    assert.equal(intervals.size, 0);
    assert.equal(holds.size, 0);
    assert.deepEqual(edges.at(-1), ['ctrl', false]);
    hide(false); hide(false);
    assert.deepEqual([...intervals.values()], [50], 'visible resumes once');
    send('pointerdown', 6, 370, 12);
    send('pointerdown', 7);
    assert.equal(holds.size, 1);
    tc.destroy();
    assert.equal(holds.size + intervals.size, 0);
    assert.deepEqual(edges.at(-1), ['ctrl', false]);
  } finally {
    for (const [k, v] of Object.entries(prev)) {
      if (v === undefined) delete globalThis[k];
      else globalThis[k] = v;
    }
  }
});

test('issue #49: Character Select touch hitboxes cover [E] Tainted swap, [Q] Easter Eggs, and [Tab] Seeds without overlap', () => {
  // Top-left [E] Normal <-> Tainted swap (native gx 24..82, gy 26..74 + thumb padding)
  assert.deepEqual(characterMenuAction(53, 50), { kind: 'key', key: 'e' });
  assert.deepEqual(characterMenuAction(24, 26), { kind: 'key', key: 'e' });
  assert.deepEqual(characterMenuAction(82, 74), { kind: 'key', key: 'e' });
  assert.deepEqual(characterMenuAction(105, 95), { kind: 'key', key: 'e' });
  // Must not collide with carousel left arrow (gx >= 120) or bottom-left Back (gy >= 205)
  assert.deepEqual(characterMenuAction(125, 80), { kind: 'key', key: 'left' });
  assert.deepEqual(characterMenuAction(50, 230), { kind: 'key', key: 'escape' });

  // Bottom-right [Q] Easter Eggs (native gx 368..444, gy 218..258; widens left to ~332 when xN active)
  assert.deepEqual(characterMenuAction(406, 238), { kind: 'key', key: 'q' });
  assert.deepEqual(characterMenuAction(368, 218), { kind: 'key', key: 'q' });
  assert.deepEqual(characterMenuAction(444, 258), { kind: 'key', key: 'q' });
  assert.deepEqual(characterMenuAction(335, 238), { kind: 'key', key: 'q' });
  // Must not collide with Difficulty (gy 112..208) or right carousel (gx 275..350)
  assert.deepEqual(characterMenuAction(400, 199), { kind: 'difficulty', target: 3 });
  assert.deepEqual(characterMenuAction(340, 150), { kind: 'key', key: 'right' });

  // Top-right [Tab] Seeds stays intact
  assert.deepEqual(characterMenuAction(410, 65), { kind: 'seed' });
  assert.deepEqual(characterMenuAction(345, 35), { kind: 'seed' });

  // Seed Entry open mode still focuses keyboard on paper and cancels outside
  assert.deepEqual(characterMenuAction(220, 80, true), { kind: 'keyboard' });
  assert.deepEqual(characterMenuAction(53, 50, true), { kind: 'key', key: 'escape' });
  assert.deepEqual(characterMenuAction(406, 238, true), { kind: 'key', key: 'escape' });

  // Center confirm
  assert.deepEqual(characterMenuAction(240, 115), { kind: 'confirm' });
});

test('issue #49: landscape BACK sticker moves to bottom-left on Character Select to clear [E] swap and stays top-left on Easter Eggs', () => {
  const box = { x: 94, y: 0, w: 1091, h: 614, s: 1091 / 480 };
  const charRect = computeBackRect({ sw: 87, sh: 78, box, innerWidth: 1280, portrait: false, screen: MENU.CHARACTER });
  const eeRect = computeBackRect({ sw: 87, sh: 78, box, innerWidth: 1280, portrait: false, screen: MENU.EASTER_EGGS });
  const portraitRect = computeBackRect({ sw: 87, sh: 78, box: { x: 0, y: 0, w: 390, h: 219, s: 390 / 480 }, innerWidth: 390, portrait: true, screen: MENU.CHARACTER });

  // Top-left [E] sticker in CSS px is ~[148..280, 59..182]: bottom-left BACK is completely clear of it!
  assert.ok(charRect.y > 480, `Character Select landscape BACK sits at bottom-left (y=${charRect.y})`);
  assert.ok(charRect.y + charRect.h <= box.h, 'BACK stays inside stage bounds');
  assert.ok(eeRect.y < 30, `Easter Eggs landscape BACK stays at top-left (y=${eeRect.y})`);
  assert.ok(portraitRect.y > 219, 'Portrait BACK stays below the stage');
  assert.equal(BACK_SCREENS.has(MENU.EASTER_EGGS), true, 'MENU.EASTER_EGGS is in BACK_SCREENS');
});

test('issue #49: easterEggsRowAt selects visible rows across category gaps and ignores off-screen rows', () => {
  const rows = [
    { index: 0, kind: 2, y: 75 },   // Confirm
    { index: 1, kind: 1, y: 95 },   // Deselect all
    { index: 3, kind: 3, y: 120 },  // Glowing tears (after spacer 2)
    { index: 4, kind: 3, y: 135 },  // Extra Gore
    { index: 6, kind: 3, y: 157 },  // Cathode rays! (after spacer 5)
    { index: 9, kind: 3, y: 270 },  // Scrolled below paper
  ];
  assert.equal(easterEggsRowAt(rows, 75)?.index, 0);
  assert.equal(easterEggsRowAt(rows, 96)?.index, 1);
  assert.equal(easterEggsRowAt(rows, 118)?.index, 3);
  assert.equal(easterEggsRowAt(rows, 136)?.index, 4);
  assert.equal(easterEggsRowAt(rows, 158)?.index, 6);
  assert.equal(easterEggsRowAt(rows, 268), null, 'off-paper rows are not hittable');
  assert.equal(easterEggsRowAt(rows, 45), null, 'header gap above Confirm picks nothing');
});

test('issue #49: createTouchControls routes Character Select [E]/[Q]/[Tab] taps and Easter Eggs row walk + toggle + BACK', async () => {
  const { createTouchControls } = await import('../scripts/recomp/web/touch_controls.mjs');
  const makeClassList = () => {
    const s = new Set();
    return { add: (...a) => a.forEach((x) => s.add(x)), remove: (...a) => a.forEach((x) => s.delete(x)), contains: (x) => s.has(x),
      toggle: (x, f) => { const on = f === undefined ? !s.has(x) : !!f; if (on) s.add(x); else s.delete(x); return on; } };
  };
  const makeCtx = () => ({ imageSmoothingEnabled: false, clearRect() {}, drawImage() {}, fillRect() {} });
  const makeEl = (tag) => ({
    tagName: tag.toUpperCase(), id: '', className: '', dataset: {}, style: {}, hidden: false,
    width: 0, height: 0, value: '', classList: makeClassList(), _listeners: new Map(),
    setAttribute() {}, remove() {}, append() {}, focus() { focused = this; }, blur() { if (focused === this) focused = null; },
    setPointerCapture() {}, releasePointerCapture() {}, hasPointerCapture: () => false,
    addEventListener(k, fn) { if (!this._listeners.has(k)) this._listeners.set(k, []); this._listeners.get(k).push(fn); },
    removeEventListener(k, fn) { const l = this._listeners.get(k); if (l) this._listeners.set(k, l.filter((x) => x !== fn)); },
    dispatch(k, ev) { for (const fn of this._listeners.get(k) || []) fn(ev); },
    getContext: () => makeCtx(),
    querySelector(sel) {
      if (sel === '.touch-bar') return barEl;
      if (sel === '.touch-keys') return keysEl;
      if (sel === '.touch-back') return backEl;
      if (sel === '.touch-pad') return padEl;
      if (sel === '.touch-stick-knob') return makeEl('span');
      return makeEl('div');
    },
    querySelectorAll() { return [moveEl, fireEl]; },
    set innerHTML(_v) {},
    contains() { return false; },
  });
  let focused = null;
  const barEl = makeEl('canvas'), keysEl = makeEl('input'), backEl = makeEl('canvas'), padEl = makeEl('div');
  const moveEl = makeEl('div'); moveEl.dataset.stick = 'move';
  const fireEl = makeEl('div'); fireEl.dataset.stick = 'fire';
  let rootEl = null;
  const mainEl = makeEl('main');
  mainEl.append = (el) => { rootEl = el; };
  const stageEl = makeEl('div');
  // 1280x720 landscape (s = 1280/480 = 2.667, so 16*s = 42.7 >= FINGER -> single tap walks + confirms)
  stageEl.getBoundingClientRect = () => ({ left: 0, top: 0, width: 1280, height: 720 });
  const docEl = makeEl('html');

  // Guest memory fixture for Character Select (5) and Easter Eggs (6)
  const mem = new Map();
  const putU32 = (va, v) => { for (let i = 0; i < 4; i++) mem.set((va + i) >>> 0, (v >>> (8 * i)) & 0xff); };
  const putF32 = (va, v) => { const dv = new DataView(new ArrayBuffer(4)); dv.setFloat32(0, v, true); putU32(va, dv.getUint32(0, true)); };
  const G = {
    u8: (va) => mem.get(va >>> 0) || 0,
    u32: (va) => ((G.u8(va) | (G.u8(va + 1) << 8) | (G.u8(va + 2) << 16) | (G.u8(va + 3) << 24)) >>> 0),
  };
  const menuPtr = 0x800000, eeVec = 0x900000;
  putU32(0x00c72a20, menuPtr);
  putU32(menuPtr + 0x40, MENU.CHARACTER);
  putF32(menuPtr + 0x48, -810);
  // Easter Eggs entries: 0=Confirm(y=0), 1=Deselect(y=20), 2=Spacer, 3=ExtraGore(y=45)
  putF32(menuPtr + 0x251c + 0x18, 1350);
  putU32(menuPtr + 0x251c + 0x160, eeVec);
  putU32(menuPtr + 0x251c + 0x164, eeVec + 4 * 0x28);
  const entries = [[2, 0], [1, 20], [0, 35], [3, 45]];
  entries.forEach(([kind, y], i) => { putU32(eeVec + i * 0x28, kind); putF32(eeVec + i * 0x28 + 8, y); });
  putU32(menuPtr + 0x251c + 0x0c, 0);

  const rafQueue = [];
  const prev = {
    window: globalThis.window, document: globalThis.document, location: globalThis.location,
    requestAnimationFrame: globalThis.requestAnimationFrame, cancelAnimationFrame: globalThis.cancelAnimationFrame,
    innerWidth: globalThis.innerWidth, innerHeight: globalThis.innerHeight,
    getComputedStyle: globalThis.getComputedStyle, ResizeObserver: globalThis.ResizeObserver,
    history: globalThis.history,
  };
  let frame = 100;
  const emitted = [];
  globalThis.innerWidth = 1280; globalThis.innerHeight = 720;
  globalThis.getComputedStyle = () => ({ paddingLeft: '0', paddingRight: '0', paddingBottom: '0' });
  globalThis.ResizeObserver = undefined;
  globalThis.location = { search: '?touch=1' };
  globalThis.history = { pushState() {} };
  globalThis.requestAnimationFrame = (fn) => { rafQueue.push(fn); return rafQueue.length; };
  globalThis.cancelAnimationFrame = () => {};
  globalThis.document = {
    hidden: false, get activeElement() { return focused; }, documentElement: docEl,
    querySelector: (s) => (s === 'main' ? mainEl : null),
    getElementById: (id) => (id === 'stage' ? stageEl : null),
    createElement: (t) => makeEl(t),
    addEventListener() {}, removeEventListener() {},
  };
  globalThis.window = {
    isaacFrame: frame,
    matchMedia: () => ({ matches: true, addEventListener() {}, removeEventListener() {} }),
    addEventListener() {}, removeEventListener() {},
  };

  const step = (n = 1) => {
    for (let i = 0; i < n; i++) {
      frame += 1;
      globalThis.window.isaacFrame = frame;
      const fn = rafQueue.shift();
      if (fn) fn(frame * 16);
    }
  };
  const tapGame = (gx, gy, pid = 1) => {
    const s = 1280 / 480;
    const ev = { button: 0, pointerId: pid, clientX: gx * s, clientY: gy * s, pointerType: 'touch', preventDefault() {}, stopPropagation() {} };
    rootEl.dispatch('pointerdown', ev);
    rootEl.dispatch('pointerup', ev);
  };

  try {
    const tc = createTouchControls({
      readFrame: () => frame,
      readState: () => ({ ready: true, running: false, transit: false, cinematic: false, cutscene: false, paused: false, menu: G.u32(menuPtr + 0x40), twins: false, better: false, frame, blocked: false }),
      emit: (key, down) => {
        emitted.push([key, down]);
        // Simulate native Easter Eggs cursor stepping (skipping spacer row 2)
        if (down && G.u32(menuPtr + 0x40) === MENU.EASTER_EGGS) {
          let c = G.u32(menuPtr + 0x251c + 0x0c);
          if (key === 'down') { c = (c + 1) % 4; if (c === 2) c = 3; putU32(menuPtr + 0x251c + 0x0c, c); }
          if (key === 'up') { c = (c + 3) % 4; if (c === 2) c = 1; putU32(menuPtr + 0x251c + 0x0c, c); }
        }
      },
      guest: () => G,
      readAsset: async () => null,
    });
    // Settle viewY on Character Select
    step(3);
    // 1. Tap top-left [E] Tainted swap
    tapGame(53, 50, 1);
    step(4);
    assert.ok(emitted.some(([k, d]) => k === 'e' && d), 'top-left tap on Character Select emits e');

    // 2. Tap bottom-right [Q] Easter Eggs
    emitted.length = 0;
    tapGame(406, 238, 2);
    step(4);
    assert.ok(emitted.some(([k, d]) => k === 'q' && d), 'bottom-right tap on Character Select emits q');

    // 3. Tap top-right [Tab] Seeds
    emitted.length = 0;
    tapGame(410, 65, 3);
    step(4);
    assert.ok(emitted.some(([k, d]) => k === 'tab' && d), 'top-right tap on Character Select emits tab');
    assert.equal(focused, keysEl, 'Seeds tap summons soft keyboard');

    // 4. Switch to MENU.EASTER_EGGS = 6, settle camera & wait past shownAt+32, tap Extra Gore (index 3, gy = 75 + 45 = 120)
    emitted.length = 0;
    putU32(menuPtr + 0x40, MENU.EASTER_EGGS);
    putF32(menuPtr + 0x48, -1350);
    step(36);
    tapGame(220, 120, 4);
    step(40);
    assert.equal(G.u32(menuPtr + 0x251c + 0x0c), 3, 'walked cursor to Easter Egg row 3 (skipping spacer 2)');
    assert.ok(emitted.some(([k, d]) => k === 'down' && d), 'emitted down steps during walk');
    assert.ok(emitted.some(([k, d]) => k === 'enter' && d), 'confirmed/toggled target Easter Egg row');

    // 5. Two-finger tap on Easter Eggs sends Escape (Back)
    emitted.length = 0;
    const s = 1280 / 480;
    rootEl.dispatch('pointerdown', { button: 0, pointerId: 10, clientX: 200 * s, clientY: 150 * s, preventDefault() {}, stopPropagation() {} });
    rootEl.dispatch('pointerdown', { button: 0, pointerId: 11, clientX: 240 * s, clientY: 150 * s, preventDefault() {}, stopPropagation() {} });
    rootEl.dispatch('pointerup', { button: 0, pointerId: 11, clientX: 240 * s, clientY: 150 * s, preventDefault() {}, stopPropagation() {} });
    rootEl.dispatch('pointerup', { button: 0, pointerId: 10, clientX: 200 * s, clientY: 150 * s, preventDefault() {}, stopPropagation() {} });
    step(4);
    assert.ok(emitted.some(([k, d]) => k === 'escape' && d), 'two-finger back on Easter Eggs emits escape');

    tc.destroy();
  } finally {
    for (const [k, v] of Object.entries(prev)) {
      if (v === undefined) delete globalThis[k];
      else globalThis[k] = v;
    }
  }
});

test('issue #55: stick mode helpers normalize, cycle, format tag lines, and read URL/storage preferences safely', () => {
  assert.deepEqual(STICK_MODES, ['floating', 'locked', 'adaptive']);
  assert.equal(normalizeStickMode('floating'), 'floating');
  assert.equal(normalizeStickMode('0'), 'floating');
  assert.equal(normalizeStickMode('off'), 'floating');
  assert.equal(normalizeStickMode(false), 'floating');
  assert.equal(normalizeStickMode('locked'), 'locked');
  assert.equal(normalizeStickMode('1'), 'locked');
  assert.equal(normalizeStickMode('on'), 'locked');
  assert.equal(normalizeStickMode(true), 'locked');
  assert.equal(normalizeStickMode('adaptive'), 'adaptive');
  assert.equal(normalizeStickMode('2'), 'adaptive');
  assert.equal(normalizeStickMode(' ADAPTIVE '), 'adaptive');
  assert.equal(normalizeStickMode('bogus'), null);
  assert.equal(normalizeStickMode(null), null);

  assert.equal(nextStickMode('floating'), 'locked');
  assert.equal(nextStickMode('locked'), 'adaptive');
  assert.equal(nextStickMode('adaptive'), 'floating');

  const store = (val) => ({ getItem: (k) => (k === LOCK_STICKS_KEY ? val : null) });
  assert.equal(readStickModePref('', store(null)), 'floating');
  assert.equal(readStickModePref('', store('0')), 'floating');
  assert.equal(readStickModePref('', store('1')), 'locked');
  assert.equal(readStickModePref('', store('adaptive')), 'adaptive');
  assert.equal(readStickModePref('?stickmode=adaptive', store('1')), 'adaptive', '?stickmode=adaptive overrides stored locked');
  assert.equal(readStickModePref('?stickmode=floating', store('adaptive')), 'floating', '?stickmode=floating overrides stored adaptive');
  assert.equal(readStickModePref('?stickmode=locked', store('0')), 'locked');
  assert.equal(readStickModePref('?locksticks=adaptive', store('0')), 'adaptive', '?locksticks=adaptive supported');
  assert.equal(readStickModePref('?locksticks=1', store('adaptive')), 'locked', '?locksticks=1 overrides stored adaptive');
  assert.equal(readStickModePref('?stickmode=adaptive&locksticks=1', store('0')), 'adaptive', '?stickmode takes precedence over ?locksticks');
  assert.equal(readLockedPref('', store('adaptive')), false, 'readLockedPref stays false in adaptive mode');
  const throwing = { getItem() { throw new Error('blocked'); } };
  assert.equal(readStickModePref('', throwing), 'floating', 'storage errors degrade safely');

  // Every mode's paper tag lines fit inside TAG_ROOM
  const chars = new Map();
  for (const mode of STICK_MODES) {
    const lines = sticksTagLines(mode);
    assert.equal(lines.length, 2);
    for (const line of lines) for (const ch of line) chars.set(ch.codePointAt(0), { yo: 4, h: 16 });
  }
  const font = { chars };
  const measure = (t) => t.length * 10;
  for (const mode of STICK_MODES) {
    const lines = sticksTagLines(mode);
    const layout = tagLayout(lines, measure, font);
    assert.ok(layout.wide * layout.zoom <= TAG_ROOM[0] + 1e-9, `${mode} tag lines fit width`);
    assert.ok(layout.tall * layout.zoom <= TAG_ROOM[1] + 1e-9, `${mode} tag lines fit height`);
  }
  assert.deepEqual(sticksTagLines('floating'), ['STICKS: FLOATING', 'TAP FOR LOCKED']);
  assert.deepEqual(sticksTagLines('locked'), ['STICKS: LOCKED', 'TAP FOR ADAPTIVE']);
  assert.deepEqual(sticksTagLines('adaptive'), ['STICKS: ADAPTIVE', 'TAP FOR FLOATING']);
});

test('issue #55: stepStick and pickStick lock centre with zero drift and prevent cross-half stealing in adaptive mode', () => {
  const bounds = { x0: 60, x1: 780, y0: 60, y1: 330 };
  // Adaptive drag far past rim keeps spawned base strictly fixed
  const farRight = stepStick({ bx: 210, by: 270, cx: 650, cy: 270, radius: 52, mode: 'adaptive', bounds });
  assert.equal(farRight.bx, 210);
  assert.equal(farRight.by, 270);
  assert.equal(Math.round(farRight.dx), 52);
  assert.equal(farRight.nx, 1);

  // Pulling thumb slightly back while still right of anchor keeps aiming right (no accidental reversal!)
  const partialBack = stepStick({ bx: 210, by: 270, cx: 260, cy: 270, radius: 52, mode: 'adaptive', bounds });
  assert.equal(partialBack.bx, 210);
  assert.ok(partialBack.nx > 0.9, `still moving right without accidental reversal (${partialBack.nx})`);

  // Crossing back past spawned anchor cleanly reverses left
  const reverse = stepStick({ bx: 210, by: 270, cx: 140, cy: 270, radius: 52, mode: 'adaptive', bounds });
  assert.equal(reverse.bx, 210);
  assert.equal(reverse.nx, -1);

  // Adaptive pickStick strictly separates left (move) and right (fire) halves
  assert.equal(pickStick({ cx: 150, width: 800, mode: 'adaptive', moveBusy: false, fireBusy: false }), 'move');
  assert.equal(pickStick({ cx: 200, width: 800, mode: 'adaptive', moveBusy: true, fireBusy: false }), null, 'second left touch does not steal fire stick in adaptive mode');
  assert.equal(pickStick({ cx: 680, width: 800, mode: 'adaptive', moveBusy: false, fireBusy: true }), null, 'second right touch does not steal move stick in adaptive mode');
  assert.equal(pickStick({ cx: 200, width: 800, mode: 'floating', moveBusy: true, fireBusy: false }), 'fire', 'floating mode retains fallback');
});

test('issue #55: createTouchControls adaptive mode snaps to exact touch, anchors drag, resets on lift, persists, and preserves quick stage taps', async () => {
  const { createTouchControls } = await import('../scripts/recomp/web/touch_controls.mjs');
  const makeClassList = () => {
    const s = new Set();
    return {
      add: (...a) => a.forEach((x) => s.add(x)),
      remove: (...a) => a.forEach((x) => s.delete(x)),
      contains: (x) => s.has(x),
      toggle: (x, f) => { const on = f === undefined ? !s.has(x) : !!f; if (on) s.add(x); else s.delete(x); return on; },
    };
  };
  const makeCtx = () => ({ imageSmoothingEnabled: false, clearRect() {}, drawImage() {}, fillRect() {} });
  const makeEl = (tag) => ({
    tagName: tag.toUpperCase(), id: '', className: '', dataset: {}, style: {}, hidden: false,
    width: 0, height: 0, value: '', classList: makeClassList(), _listeners: new Map(),
    setAttribute() {}, remove() {}, append() {}, focus() {}, blur() {},
    setPointerCapture() {}, releasePointerCapture() {}, hasPointerCapture: () => false,
    addEventListener(k, fn) { if (!this._listeners.has(k)) this._listeners.set(k, []); this._listeners.get(k).push(fn); },
    removeEventListener(k, fn) { const l = this._listeners.get(k); if (l) this._listeners.set(k, l.filter((x) => x !== fn)); },
    dispatch(k, ev) { for (const fn of this._listeners.get(k) || []) fn(ev); },
    getContext: () => makeCtx(),
    querySelector(sel) {
      if (sel === '.touch-bar') return barEl;
      if (sel === '.touch-keys') return keysEl;
      if (sel === '.touch-back') return backEl;
      if (sel === '.touch-pad') return padEl;
      if (sel === '.touch-stick-knob') return makeEl('span');
      return makeEl('div');
    },
    querySelectorAll() { return [moveEl, fireEl]; },
    set innerHTML(_v) {},
    contains() { return false; },
  });
  const barEl = makeEl('canvas'), keysEl = makeEl('input'), backEl = makeEl('canvas'), padEl = makeEl('div');
  const moveEl = makeEl('div'); moveEl.dataset.stick = 'move';
  const fireEl = makeEl('div'); fireEl.dataset.stick = 'fire';
  let rootEl = null;
  const mainEl = makeEl('main');
  mainEl.append = (el) => { rootEl = el; };
  const stageEl = makeEl('div');
  // Galaxy Fold 5 unfolded landscape-like viewport (1088x906, 16:9 stage centered vertically)
  let stageRect = { left: 0, top: 147, width: 1088, height: 612 };
  stageEl.getBoundingClientRect = () => stageRect;
  const docEl = makeEl('html');

  const storeMap = new Map();
  const prev = {
    window: globalThis.window, document: globalThis.document, location: globalThis.location,
    localStorage: globalThis.localStorage,
    requestAnimationFrame: globalThis.requestAnimationFrame, cancelAnimationFrame: globalThis.cancelAnimationFrame,
    innerWidth: globalThis.innerWidth, innerHeight: globalThis.innerHeight,
    getComputedStyle: globalThis.getComputedStyle, ResizeObserver: globalThis.ResizeObserver,
    history: globalThis.history,
  };
  let frame = 10;
  const held = new Set();
  const mouseEvents = [];
  const modeChanges = [], lockChanges = [];
  globalThis.innerWidth = 1088; globalThis.innerHeight = 906;
  globalThis.getComputedStyle = () => ({ paddingLeft: '0', paddingRight: '0', paddingBottom: '0' });
  globalThis.ResizeObserver = undefined;
  globalThis.location = { search: '?touch=1' };
  globalThis.history = { pushState() {} };
  globalThis.localStorage = {
    getItem: (k) => (storeMap.has(k) ? storeMap.get(k) : null),
    setItem: (k, v) => storeMap.set(k, String(v)),
    removeItem: (k) => storeMap.delete(k),
  };
  globalThis.requestAnimationFrame = () => 1;
  globalThis.cancelAnimationFrame = () => {};
  globalThis.document = {
    hidden: false, activeElement: null, documentElement: docEl,
    querySelector: (s) => (s === 'main' ? mainEl : null),
    getElementById: (id) => (id === 'stage' ? stageEl : null),
    createElement: (t) => makeEl(t),
    addEventListener() {}, removeEventListener() {},
  };
  globalThis.window = {
    isaacFrame: frame,
    matchMedia: () => ({ matches: true, addEventListener() {}, removeEventListener() {} }),
    addEventListener() {}, removeEventListener() {},
  };

  const ptr = (type, id, x, y) => {
    rootEl.dispatch(type, { button: 0, pointerId: id, clientX: x, clientY: y, pointerType: 'touch', target: rootEl, preventDefault() {}, stopPropagation() {} });
  };

  let tc = null;
  try {
    tc = createTouchControls({
      readFrame: () => frame,
      readState: () => ({ ready: true, running: true, transit: false, cinematic: false, cutscene: false, paused: false, menu: 0, twins: false, better: false, frame: ++frame, blocked: false }),
      emit: (k, down) => { if (down) held.add(k); else held.delete(k); },
      emitMouse: (gx, gy, btn, down) => mouseEvents.push({ gx: Math.round(gx), gy: Math.round(gy), btn, down }),
      onStickModeChange: (m) => modeChanges.push(m),
      onLockChange: (l) => lockChanges.push(l),
      guest: () => null,
      readAsset: async () => null,
    });

    // Cycle floating -> locked -> adaptive -> floating -> locked -> adaptive
    assert.equal(tc.getStickMode(), 'floating');
    assert.equal(tc.cycleStickMode(), 'locked');
    assert.equal(storeMap.get(LOCK_STICKS_KEY), '1');
    assert.equal(rootEl.classList.contains('is-locked'), true);
    assert.equal(rootEl.classList.contains('is-adaptive'), false);
    assert.equal(tc.stickState().move.shown, true, 'locked mode shows resting sticks in landscape');

    assert.equal(tc.cycleStickMode(), 'adaptive');
    assert.equal(storeMap.get(LOCK_STICKS_KEY), 'adaptive');
    assert.equal(rootEl.dataset.stickMode, 'adaptive');
    assert.equal(rootEl.classList.contains('is-locked'), false);
    assert.equal(rootEl.classList.contains('is-adaptive'), true);
    assert.equal(tc.isSticksLocked(), false);
    assert.equal(tc.stickState().stickMode, 'adaptive');
    assert.equal(tc.stickState().adaptive, true);
    assert.equal(tc.stickState().move.shown, false, 'adaptive sticks stay hidden in landscape until touched');
    assert.deepEqual(modeChanges, ['locked', 'adaptive']);
    assert.deepEqual(lockChanges, [true, false]);

    // 1. Initial touch near left edge (x=28, y=790): snaps to EXACT touch coordinate (no clampBase shift, no unintended movement!)
    ptr('pointerdown', 1, 28, 790);
    let st = tc.stickState();
    assert.equal(st.move.bx, 28, 'adaptive move centre snaps to exact touch X even near screen edge');
    assert.equal(st.move.by, 790, 'adaptive move centre snaps to exact touch Y');
    assert.equal(st.move.shown, true);
    assert.equal(st.move.held, true);
    assert.deepEqual([...held], [], 'zero movement emitted on initial touchdown');

    // 2. Drag far right (x=340): base stays strictly anchored at (28, 790) with zero drift
    ptr('pointermove', 1, 340, 790);
    st = tc.stickState();
    assert.equal(st.move.bx, 28, 'base never drifts while dragging far past rim');
    assert.equal(st.move.by, 790);
    assert.ok(held.has('d'), 'dragging right emits d');

    // 3. Slide back to x=120 (still right of anchor 28): MUST keep moving right (no chasing-center reversal!)
    ptr('pointermove', 1, 120, 790);
    st = tc.stickState();
    assert.equal(st.move.bx, 28);
    assert.ok(held.has('d') && !held.has('a'), 'pulling back without crossing anchor never reverses direction');

    // 4. Slide across anchor to x=5 (left of 28 by 23px > move deadzone 13px): reverses left cleanly
    ptr('pointermove', 1, 5, 790);
    assert.ok(held.has('a') && !held.has('d'), 'crossing anchor immediately reverses left');

    // 5. Release resets and hides stick in landscape
    ptr('pointerup', 1, 5, 790);
    st = tc.stickState();
    assert.equal(st.move.held, false);
    assert.equal(st.move.shown, false, 'adaptive stick fades out on lift in landscape');
    assert.deepEqual([...held], [], 'keys released on lift');

    // 6. Fire stick immediate re-tap within old reland radius (40px away) spawns at NEW exact touch coordinate (no relandBase reuse!)
    ptr('pointerdown', 2, 820, 620);
    ptr('pointermove', 2, 820, 500);
    assert.equal(tc.stickState().fire.bx, 820);
    assert.equal(tc.stickState().fire.by, 620);
    assert.ok(held.has('up'), 'fire stick aims up');
    ptr('pointerup', 2, 820, 500);

    ptr('pointerdown', 3, 855, 635); // within 40px of previous (820, 620), immediately after lift
    st = tc.stickState();
    assert.equal(st.fire.bx, 855, 'adaptive fire stick resets on lift and snaps to new X (no relandBase)');
    assert.equal(st.fire.by, 635, 'adaptive fire stick snaps to new Y');
    assert.deepEqual([...held], [], 'new adaptive fire touch starts neutral until dragged');
    ptr('pointermove', 3, 855, 760);
    assert.equal(tc.stickState().fire.bx, 855, 'respawned adaptive fire stick stays anchored during drag');
    assert.equal(tc.stickState().fire.by, 635);
    assert.ok(held.has('down'), 'respawned adaptive fire stick fires down from its new anchor');
    ptr('pointerup', 3, 855, 760);
    assert.deepEqual([...held], [], 'respawned fire keys release cleanly');

    // 7. Quick tap on open stage in adaptive mode still forwards a mouse tap without stick keys
    mouseEvents.length = 0;
    ptr('pointerdown', 4, 544, 453); // center of 1088x612 stage at top=147 -> game (240, 135)
    ptr('pointerup', 4, 544, 453);
    assert.deepEqual([...held], []);
    assert.equal(mouseEvents.length, 1);
    assert.deepEqual(mouseEvents[0], { gx: 240, gy: 135, btn: 0, down: true });

    // 8. Portrait adaptive mode: dimmed resting stick in deck, touch snaps to exact deck coordinate with zero drift, resets to home on lift
    globalThis.innerWidth = 906; globalThis.innerHeight = 1088;
    stageRect = { left: 0, top: 44, width: 906, height: 509.625 };
    tc.destroy();
    tc = createTouchControls({
      readFrame: () => frame,
      readState: () => ({ ready: true, running: true, transit: false, cinematic: false, cutscene: false, paused: false, menu: 0, twins: false, better: false, frame: ++frame, blocked: false }),
      emit: (k, down) => { if (down) held.add(k); else held.delete(k); },
      guest: () => null,
      readAsset: async () => null,
    });
    assert.equal(tc.getStickMode(), 'adaptive', 'adaptive mode restored from localStorage on recreate');
    st = tc.stickState();
    assert.equal(st.move.shown, true, 'portrait adaptive shows resting stick in deck');
    ptr('pointerdown', 10, 140, 820);
    assert.equal(tc.stickState().move.bx, 140, 'portrait adaptive snaps to exact touch X in deck');
    assert.equal(tc.stickState().move.by, 820, 'portrait adaptive snaps to exact touch Y in deck');
    ptr('pointermove', 10, 390, 960);
    assert.equal(tc.stickState().move.bx, 140, 'portrait adaptive drag has zero drift');
    assert.equal(tc.stickState().move.by, 820);
    assert.ok(held.has('d') && held.has('s'));
    ptr('pointerup', 10, 390, 960);
    assert.equal(tc.stickState().move.bx, tc.stickState().move.home.x, 'portrait adaptive returns resting ring to deck home on lift');
    assert.equal(tc.stickState().move.by, tc.stickState().move.home.y);
    assert.deepEqual([...held], []);

    tc.destroy();
    tc = null;
  } finally {
    if (tc) tc.destroy();
    for (const [k, v] of Object.entries(prev)) {
      if (v === undefined) delete globalThis[k];
      else globalThis[k] = v;
    }
  }
});
