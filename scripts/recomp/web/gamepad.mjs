// gamepad.mjs -- controllers, from the browser's Gamepad API to the XInput state
// the game polls.
//
// The game asks XInputGetState for a slot each frame (host_shims_xinput.c);
// the host asks the page, and the page answers from navigator.getGamepads():
// the first four pads the browser reports, in the order it numbers them, are
// slots 0..3. A pad in the "standard" mapping (every common controller in
// Chromium) lays its buttons out the way XInput names them; one without a
// mapping is read the same way, best effort.

// XINPUT_GAMEPAD.wButtons
export const XI = {
  UP: 0x0001, DOWN: 0x0002, LEFT: 0x0004, RIGHT: 0x0008, START: 0x0010, BACK: 0x0020,
  LTHUMB: 0x0040, RTHUMB: 0x0080, LB: 0x0100, RB: 0x0200, A: 0x1000, B: 0x2000, X: 0x4000, Y: 0x8000,
};
// the standard mapping's buttons, in order (6 and 7 are the triggers, read as values)
const STANDARD = [XI.A, XI.B, XI.X, XI.Y, XI.LB, XI.RB, 0, 0, XI.BACK, XI.START, XI.LTHUMB, XI.RTHUMB,
  XI.UP, XI.DOWN, XI.LEFT, XI.RIGHT];

const pressed = (b) => !!b && (typeof b === 'object' ? (b.pressed || b.value > 0.5) : b > 0.5);
const value = (b) => (!b ? 0 : typeof b === 'object' ? Number(b.value) || (b.pressed ? 1 : 0) : Number(b) || 0);
// an axis in [-1, 1] -> a thumb in XInput's signed 16 bits
const thumb = (v) => { const x = Math.max(-1, Math.min(1, Number(v) || 0)); return x < 0 ? Math.round(x * 32768) : Math.round(x * 32767); };

// One Gamepad -> { buttons, lt, rt, lx, ly, rx, ry }: XInput's own fields and
// ranges (triggers 0..255, thumbs -32768..32767 with up positive, the browser's
// axes have down positive).
const EMPTY = Object.freeze([]);
export function xinputState(gp) { return readState(gp, null); }
function readState(gp, previous) {
  if (!gp || gp.connected === false) return null;
  const b = gp.buttons || EMPTY, a = gp.axes || EMPTY;
  let buttons = 0;
  for (let i = 0; i < STANDARD.length; i++) if (STANDARD[i] && pressed(b[i])) buttons |= STANDARD[i];
  const lt = Math.round(Math.max(0, Math.min(1, value(b[6]))) * 255);
  const rt = Math.round(Math.max(0, Math.min(1, value(b[7]))) * 255);
  const lx = thumb(a[0]), ly = thumb(-(Number(a[1]) || 0)), rx = thumb(a[2]), ry = thumb(-(Number(a[3]) || 0));
  if (previous && previous.buttons === buttons && previous.lt === lt && previous.rt === rt &&
      previous.lx === lx && previous.ly === ly && previous.rx === rx && previous.ry === ry) return previous;
  return { buttons, lt, rt, lx, ly, rx, ry };
}

// The slots: the browser's pads in its own order, four at most, each with the
// packet number XInput keeps (it goes up when the state changes).
// memoMs (round 93): the game asks for each of its four slots, every frame, and each
// ask was a navigator.getGamepads() -- 0.5% of a busy frame at CPU x4. Asks within
// memoMs of the last real read share it; the page's menus see a pad at most that old.
// idleMs (round 94): a read that found no pad holds for idleMs instead -- the game's
// input thread still asked every frame, 0.55% of a busy frame at CPU x4 for a player
// with no pad at all. wake() drops the memo; the page calls it on gamepadconnected,
// so a pad is seen at once when the browser announces it and within idleMs otherwise.
export function createPads(getGamepads, { memoMs = 0, idleMs = 0, now = () => performance.now() } = {}) {
  const packets = [0, 0, 0, 0], last = [null, null, null, null], found = [];
  const useMemo = memoMs > 0 || idleMs > 0;
  const idleHold = Math.max(memoMs, idleMs);
  let memo = null, memoAt = -Infinity;
  const list = () => {
    const t = useMemo ? now() : 0;
    if (memo && useMemo) {
      const hold = memo.length ? memoMs : idleHold;
      if (hold > 0 && t - memoAt < hold) return memo;
    }
    let raw = null;
    try { raw = (getGamepads && getGamepads()) || null; } catch { raw = null; }
    // Insert into four reusable slots, retaining browser order for equal indices.
    let count = 0;
    if (raw) for (let i = 0; i < raw.length; i++) {
      const gp = raw[i];
      if (!gp || gp.connected === false) continue;
      let j = count;
      while (j && found[j - 1].index > gp.index) {
        if (j < 4) found[j] = found[j - 1];
        j--;
      }
      if (j < 4) found[j] = gp;
      if (count < 4) count++;
    }
    found.length = count;
    memo = found;
    memoAt = useMemo ? t : -Infinity;
    return memo;
  };
  return {
    wake() { memo = null; memoAt = -Infinity; },
    // slot -> { packet, buttons, lt, rt, lx, ly, rx, ry } or null (not connected)
    state(slot) {
      const s = slot | 0;
      const gp = list()[s];
      const st = readState(gp, last[s]);
      if (st === last[s]) return st;
      if (st) {
        st.packet = packets[s] = (packets[s] + 1) >>> 0;
        Object.freeze(st); // readers can safely retain a snapshot across polls
      }
      last[s] = st;
      return st;
    },
    count: () => list().length,
    // the Gamepad behind a slot (for its vibrationActuator), or null
    pad: (slot) => list()[slot | 0] || null,
  };
}

// While a page menu has the pad (window.isaacPadCaptured), the game sees it
// connected and at rest; a button held when the menu let go stays hidden from
// the game until it is released, so the press that closed a menu does not
// also land on the screen behind it.
export function createPadGate() {
  let masked = 0, previous = null, wasCaptured = false, output = null;
  return (st, captured) => {
    if (!st) { masked = 0; previous = output = null; return st; }
    if (previous === st && captured === wasCaptured) return output;
    previous = Object.isFrozen(st) ? st : null;
    wasCaptured = captured;
    if (captured) {
      masked |= st.buttons;
      output = { ...st, buttons: 0, lt: 0, rt: 0, lx: 0, ly: 0, rx: 0, ry: 0 };
    } else {
      masked &= st.buttons;
      output = masked ? { ...st, buttons: st.buttons & ~masked } : st;
    }
    if (previous && output !== st) Object.freeze(output);
    return output;
  };
}

// The pad as the page's menus read it: edges of A, B, X, Y and Start and of the
// four directions (the d-pad or the left stick past half way), a held
// direction repeating the way a held key does. read() -> ['up', 'a', ...] for
// this poll; settle() takes whatever is held now as already seen (a menu that
// just opened under a held A must not take that A as its own).
export function createPadKeys({ delay = 380, every = 120 } = {}) {
  let prev = 0, dir = null, next = 0;
  const T = 16384;
  const edges = [[XI.A, 'a'], [XI.B, 'b'], [XI.X, 'x'], [XI.Y, 'y'], [XI.START, 'start']];
  const direction = (st) => ((st.buttons & XI.UP) || st.ly > T ? 'up' : (st.buttons & XI.DOWN) || st.ly < -T ? 'down'
    : (st.buttons & XI.LEFT) || st.lx < -T ? 'left' : (st.buttons & XI.RIGHT) || st.lx > T ? 'right' : null);
  return {
    read(st, now) {
      if (!st) { prev = 0; dir = null; return EMPTY; }
      const b = st.buttons;
      const d = direction(st);
      if (b === prev && d === dir && (!d || now < next)) return EMPTY;
      const out = [];
      for (let i = 0; i < edges.length; i++) if ((b & ~prev) & edges[i][0]) out.push(edges[i][1]);
      prev = b;
      if (d !== dir) { dir = d; if (d) { out.push(d); next = now + delay; } }
      else if (d && now >= next) { out.push(d); next = now + every; }
      return out;
    },
    settle(st, now = 0) { prev = st ? st.buttons : 0; dir = st ? direction(st) : null; next = now + delay; },
  };
}

// XInput's motor words -> one Gamepad API effect: both motors off resets the
// actuator; anything else plays for a while, and the game's next call (on or
// off) replaces it.
export function rumble(gp, left, right) {
  const act = gp && gp.vibrationActuator;
  if (!act) return false;
  if (!left && !right) { if (typeof act.reset === 'function') act.reset().catch(() => {}); return true; }
  if (typeof act.playEffect !== 'function') return false;
  act.playEffect('dual-rumble', { startDelay: 0, duration: 400,
    strongMagnitude: Math.min(1, left / 65535), weakMagnitude: Math.min(1, right / 65535) }).catch(() => {});
  return true;
}
