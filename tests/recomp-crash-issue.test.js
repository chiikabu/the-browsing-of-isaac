// Release 30c: "Add issue to GitHub" crash-reporting button & prefilled URL builder.
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { buildCrashIssueUrl, CRASH_ISSUE_REPO_URL, CRASH_ISSUE_MAX_URL } from '../scripts/recomp/web/menu_overlay.mjs';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const rdWeb = (f) => readFileSync(join(root, 'scripts', 'recomp', 'web', f), 'utf8');

test('buildCrashIssueUrl builds a structured prefilled GitHub issue URL with environment, mods, and full short log', () => {
  const res = buildCrashIssueUrl({
    errorTitle: 'The module stopped',
    errorText: 'TRAP in main @ 0x00931050: memory access out of bounds',
    logs: [
      '=== host boot ===',
      '[mods] fiendfolio-reloaded: 20814 files registered',
      '[isaac][TRAP] unmapped read at 0xdeadbeef from sub_006e8ae0',
      '  TRAP in main @ 0x00931050: memory access out of bounds',
    ],
    pageUrl: 'https://tboi.online/play.html?secret=supersecret&token=xyz#room',
    build: 'r30a, mods@82d5e26',
    userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) Chrome/140.0.0.0',
    device: 'desktop',
    viewport: '1280x720',
    deviceMemory: 8,
    cores: 16,
    gpu: 'ANGLE (NVIDIA GeForce RTX 4070)',
    frame: 4210,
    mods: [
      { id: 'fiendfolio-reloaded', name: 'Damn, Fiend Folio: RELOADED', version: '1.8' },
      { id: 'repentogon', name: 'REPENTOGON (browser)' },
    ],
  });

  assert.equal(res.truncated, false);
  assert.ok(res.url.startsWith(`${CRASH_ISSUE_REPO_URL}?`));
  assert.ok(res.url.length <= CRASH_ISSUE_MAX_URL, `URL length ${res.url.length} <= ${CRASH_ISSUE_MAX_URL}`);

  const parsed = new URL(res.url);
  assert.equal(parsed.origin + parsed.pathname, CRASH_ISSUE_REPO_URL);
  assert.equal(parsed.searchParams.get('labels'), 'bug');
  assert.equal(parsed.searchParams.get('title'), res.title);
  assert.equal(parsed.searchParams.get('body'), res.body);

  assert.match(res.title, /^Crash: TRAP in main @ 0x00931050: memory access out of bounds$/);
  assert.ok(res.title.length <= 100);
  assert.ok(res.body.includes('### Crash Summary'));
  assert.ok(res.body.includes('### Environment'));
  assert.ok(res.body.includes('### Steps to Reproduce'));
  assert.ok(res.body.includes('<!-- Optional: what room, boss, item, or action triggered this? -->'));
  assert.ok(res.body.includes('### Crash Log'));
  // Query tokens stripped from page URL
  assert.ok(res.body.includes('`https://tboi.online/play.html`'));
  assert.ok(!res.body.includes('supersecret') && !res.body.includes('token=xyz'));
  // Environment & mods included
  assert.ok(res.body.includes('`r30a, mods@82d5e26`'));
  assert.ok(res.body.includes('desktop, 1280x720, 8 GB RAM, 16 cores'));
  assert.ok(res.body.includes('ANGLE (NVIDIA GeForce RTX 4070)'));
  assert.ok(res.body.includes('Frame:** 4210'));
  assert.ok(res.body.includes('Damn, Fiend Folio: RELOADED v1.8 (fiendfolio-reloaded)'));
  assert.ok(res.body.includes('REPENTOGON (browser) (repentogon)'));
  assert.ok(!res.body.includes('Full log copied to clipboard'));
});

test('buildCrashIssueUrl extracts stop line for generic errors, sanitizes title/URLs/fences, and handles empty mods', () => {
  const res = buildCrashIssueUrl({
    errorTitle: 'The run ended with an error',
    errorText: 'main returned 1',
    logs: [
      'normal boot line',
      '[isaac][heap] OUT OF MEMORY allocating 33554432 bytes from https://example.com/a?key=123\r\n\t' + 'x'.repeat(200),
      '```dangerous fence``` & % # ? + = 你好 🔥',
    ],
    pageUrl: 'file:///C:/Users/privateuser/Desktop/isaac.html?foo=bar',
    gpu: 'gpu?',
    mods: [],
  });

  assert.ok(res.title.startsWith('Crash: [isaac][heap] OUT OF MEMORY'));
  assert.ok(res.title.length <= 100, `title capped (${res.title.length})`);
  assert.ok(!res.title.includes('key=123'), 'URL query secret stripped from title');
  assert.ok(!/[\r\n\t]/.test(res.title), 'control chars collapsed in title');
  assert.ok(res.body.includes('`file://<local>`'), 'local file path redacted');
  assert.ok(!res.body.includes('privateuser'), 'local username never leaked');
  assert.ok(!res.body.includes('gpu?'), 'unknown gpu placeholder omitted');
  assert.ok(res.body.includes('Enabled mods:** None'));
  assert.ok(!res.body.includes('```dangerous fence```'), 'triple backticks inside logs are escaped');
  assert.ok(res.body.includes('` ` `dangerous fence` ` `'));
  // Round-trip query decoding preserves special characters
  const parsed = new URL(res.url);
  assert.ok(parsed.searchParams.get('body').includes('& % # ? + = 你好 🔥'));
});

test('buildCrashIssueUrl strictly enforces URL length cap (<= 7200) on huge logs and prioritizes stop/trap lines with clipboard note', () => {
  const filler = Array.from({ length: 400 }, (_, i) => `[odsa] [INFO] - routine room update line ${i} with extra padding ${'a'.repeat(60)}`);
  const trap = [
    '[isaac][TRAP] SIGSEGV in sub_0065d950 (guest VA 0x00000014)',
    '[isaac][crt] exit(1) from 0x00a62543',
    '[isaac][dispatch] 1200451 dispatches (42 block re-entries, 0 misses)',
  ];
  const noiseReport = Array.from({ length: 120 }, (_, i) => `[isaac]   ${i + 1} x sub_0040c6b0`);
  const tail = ['  TRAP in main @ 0x00931050: Program terminated with exit(1)'];

  const res = buildCrashIssueUrl({
    errorTitle: 'The module stopped',
    errorText: 'TRAP in main @ 0x00931050: Program terminated with exit(1)',
    logs: [...filler, ...trap, ...noiseReport, ...tail],
    pageUrl: 'https://tboi.online/',
    userAgent: 'Mozilla/5.0 Chrome/140',
    device: 'mobile',
    viewport: '844x390',
    mods: [{ id: 'fiendfolio-reloaded', name: 'Fiend Folio' }],
  });

  assert.equal(res.truncated, true);
  assert.ok(res.url.length <= CRASH_ISSUE_MAX_URL, `encoded URL ${res.url.length} must be <= ${CRASH_ISSUE_MAX_URL}`);
  assert.ok(res.body.includes('[isaac][TRAP] SIGSEGV in sub_0065d950'), 'stop/trap line preserved in excerpt');
  assert.ok(res.body.includes('[isaac][crt] exit(1)'), 'crt cause preserved');
  assert.ok(res.body.includes('Full log copied to clipboard'), 'truncation clipboard note added');
  assert.ok(!res.body.includes('[isaac]   100 x sub_0040c6b0'), 'noisy stub/dispatch report lines deprioritized');

  // Extreme URL-expansion stress: special chars + 4-byte emoji + 40 mods + small maxUrl
  const nastyMods = Array.from({ length: 40 }, (_, i) => ({ id: `mod-${i}`, name: `Mod #${i} & % ? 🔥` }));
  const nastyLogs = Array.from({ length: 200 }, (_, i) => `🔥💥&?%#=[]{}\\<>"' line ${i} ${'🚀'.repeat(40)}`);
  const extreme = buildCrashIssueUrl({
    errorTitle: 'A script error',
    errorText: 'Crash: ' + '🔥'.repeat(120),
    logs: nastyLogs,
    mods: nastyMods,
    pageUrl: 'https://tboi.online/',
    userAgent: 'UA '.repeat(100),
  });
  assert.equal(extreme.truncated, true);
  assert.ok(extreme.url.length <= CRASH_ISSUE_MAX_URL, `extreme URL ${extreme.url.length} must be <= ${CRASH_ISSUE_MAX_URL}`);
  assert.ok(!extreme.title.startsWith('Crash: Crash:'), 'does not double-prefix Crash:');

  // Tiny custom maxUrl still enforced strictly
  const tiny = buildCrashIssueUrl({
    errorTitle: 'The module stopped',
    errorText: 'Out of memory',
    logs: nastyLogs,
    mods: nastyMods,
    maxUrl: 600,
  });
  assert.ok(tiny.url.length <= 600, `custom cap respected (${tiny.url.length} <= 600)`);
});

test('play.html and play.mjs wire the Add issue to GitHub crash button safely', () => {
  const html = rdWeb('play.html');
  const play = rdWeb('play.mjs');
  assert.ok(html.includes('<button id="issue-btn" type="button">Add issue to GitHub</button>'), 'play.html renders #issue-btn inside #error');
  assert.ok(play.includes('buildCrashIssueUrl'), 'play.mjs imports buildCrashIssueUrl');
  assert.ok(play.includes("window.open(built.url, '_blank', 'noopener,noreferrer')"), 'opens GitHub issue form in a new tab with noopener,noreferrer');
  assert.ok(play.includes('built.truncated && navigator.clipboard && navigator.clipboard.writeText'), 'copies full log to clipboard when truncated');
  assert.ok(play.includes("if ($('issue-btn')) $('issue-btn').hidden = !!ended || unsupported || offline;"), 'hides GitHub issue button for non-crash ended runs, unsupported browsers, and offline errors');
  assert.ok(play.includes('window.isaacCrashIssueUrl = currentCrashIssue;'), 'exposes URL builder for tests/drivers');
});

test('R36 #37: harmless Frame 0 XInputGetCapabilitiesEx_proc warning does not steal crash excerpt from late TRAP in main', () => {
  const bootLines = [
    '[odsa] [INFO] - Using XInput 1.4',
    '[odsa] [ERROR] - XInputGetCapabilitiesEx_proc function not found in the XInput DLL.',
    '[odsa] [INFO] - Game Version: J460',
  ];
  const filler = Array.from({ length: 300 }, (_, i) => `[odsa] [INFO] - routine room log ${i} ${'x'.repeat(40)}`);
  const lateTrap = [
    '[isaac][va_ring] last VAs: 0x0d210000 0x0d210040',
    '  TRAP in main @ 0x00931050: memory access out of bounds',
    '    at wasm://wasm/001234',
    'RESULT: main trapped',
    '  frames presented: 3839; lazy reads: 42 files, 12.4 MB',
  ];
  const res = buildCrashIssueUrl({
    errorTitle: 'The module stopped',
    errorText: 'TRAP in main @ 0x00931050: memory access out of bounds',
    logs: [...bootLines, ...filler, ...lateTrap],
    pageUrl: 'https://tboi.online/',
    frame: 3839,
    mods: [{ id: 'fiendfolio-reloaded', name: 'Fiend Folio' }],
  });
  assert.equal(res.truncated, true);
  assert.ok(res.url.length <= CRASH_ISSUE_MAX_URL);
  assert.ok(!res.body.includes('**Stop / Trap:** `[odsa] [ERROR] - XInputGetCapabilitiesEx_proc'), 'XInput boot warning must not be misidentified as Stop / Trap');
  assert.ok(res.body.includes('[isaac][va_ring] last VAs: 0x0d210000'), 'preserves late va_ring context before trap');
  assert.ok(res.body.includes('TRAP in main @ 0x00931050: memory access out of bounds'), 'preserves late TRAP line');
  assert.ok(res.body.includes('frames presented: 3839'), 'preserves live presented frame count');
});
