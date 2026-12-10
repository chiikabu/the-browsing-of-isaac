/* host_shims_xinput.c -- XInput, answered by the page's controllers.
 *
 * Gamepad_init (0x00a6cf80) LoadLibraryA's XInput1_4.dll (registered in
 * host_shims_module.c dynamic_dlls), sets [0xc7e301]=1 at 0x00a6d06f, and
 * resolves three names with GetProcAddress (curated DYNAMIC_EXPORTS rows in
 * gen_shims.py): XInputGetState -> [0xc7e2dc], XInputSetState -> [0xc7e2f0],
 * XInputGetCapabilities -> [0xc7e2f4]. Ordinals 100 and 108 (GetStateEx,
 * GetBaseBusInformation) resolve to NULL here; the game falls back to
 * XInputGetState (0x00a6deef) and only logs the missing 108.
 *
 * The hot-plug scan (0x00a6dab0, job 0x00a220c0, one slice per frame) asks
 * XInputGetCapabilities(i, 0, &caps) for i = 0..3: 0 adds an "XInput
 * Controller i+1" device, anything else removes one. The state poll
 * (0x00a6de60) calls XInputGetState(index, &state) per device: 0 is read,
 * anything else removes it. So the two must agree on who is connected; both
 * ask the page the same question. The poll reads wButtons (bits 0..9, 12..15
 * and 10), both triggers and the four thumbs; it keeps no deadzone and never
 * reads dwPacketNumber. XInputSetState (0x00a22d10, the device vtable's rumble
 * slot) passes {left, right} motor words and ignores the result.
 *
 * The page answers: Module.isaacPadState(slot) -> null (not connected) or
 * { packet, buttons, lt, rt, lx, ly, rx, ry } (gamepad.mjs), and
 * Module.isaacPadRumble(slot, left, right) plays the motors. All three are
 * WINAPI (stdcall): the dispatcher's ESP += 4 + argBytes is the callee's
 * purge, so the bodies only set EAX. */
#include "isaac_host.h"
#include "shim_decls.h"

#include <string.h>

#define XI_OK                0u
#define XI_NOT_CONNECTED  1167u           /* ERROR_DEVICE_NOT_CONNECTED */

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
/* The pad in slot `slot` written as XINPUT_STATE (16 bytes) to `out`; 1 when
 * one is connected, 0 when not (out untouched). */
EM_JS(int, isaac_xinput_state_js, (int slot, uint8_t *out), {
    var f = Module.isaacPadState;
    if (typeof f !== "function") return 0;
    var s = null;
    try { s = f(slot); } catch (e) { return 0; }
    if (!s) return 0;
    var dv = new DataView(HEAPU8.buffer, out, 16);
    dv.setUint32(0, s.packet >>> 0, true);
    dv.setUint16(4, s.buttons & 0xffff, true);
    dv.setUint8(6, s.lt & 255);
    dv.setUint8(7, s.rt & 255);
    dv.setInt16(8, s.lx | 0, true);
    dv.setInt16(10, s.ly | 0, true);
    dv.setInt16(12, s.rx | 0, true);
    dv.setInt16(14, s.ry | 0, true);
    return 1;
});
EM_JS(void, isaac_xinput_rumble_js, (int slot, int left, int right), {
    var f = Module.isaacPadRumble;
    if (typeof f === "function") { try { f(slot, left, right); } catch (e) { /* rumble is decoration */ } }
});
#else
static int isaac_xinput_state_js(int slot, uint8_t *out) { (void)slot; (void)out; return 0; }
static void isaac_xinput_rumble_js(int slot, int left, int right) { (void)slot; (void)left; (void)right; }
#endif

/* The page's answer for one slot, or 0 when nothing is there. */
static int xi_poll(uint32_t slot, uint8_t state[16]) {
    if (slot > 3u) return 0;
    memset(state, 0, 16);
    return isaac_xinput_state_js((int)slot, state);
}

/* DWORD XInputGetState(DWORD dwUserIndex, XINPUT_STATE *pState) -- WINAPI, 8. */
void imp_xinput1_4__XInputGetState(CpuState *restrict cpu) {
    uint32_t slot = isaac_arg(cpu, 0), out = isaac_arg(cpu, 1);
    uint8_t st[16];
    if (!xi_poll(slot, st)) { cpu->EAX = XI_NOT_CONNECTED; return; }
    if (out && isaac_is_guest_va(out) && isaac_is_guest_va(out + 15u)) memcpy(isaac_g(out), st, 16);
    cpu->EAX = XI_OK;
}

/* DWORD XInputGetCapabilities(DWORD dwUserIndex, DWORD dwFlags,
 *                             XINPUT_CAPABILITIES *pCapabilities) -- WINAPI, 12.
 * A gamepad (Type 1, SubType 1) with every button and both motors; the game
 * reads none of it, GLFW's joystick probe reads SubType. */
void imp_xinput1_4__XInputGetCapabilities(CpuState *restrict cpu) {
    uint32_t slot = isaac_arg(cpu, 0), out = isaac_arg(cpu, 2);
    uint8_t st[16];
    (void)isaac_arg(cpu, 1);
    if (!xi_poll(slot, st)) { cpu->EAX = XI_NOT_CONNECTED; return; }
    if (out && isaac_is_guest_va(out) && isaac_is_guest_va(out + 19u)) {
        uint8_t caps[20];
        memset(caps, 0, sizeof caps);
        caps[0] = 1;                                   /* XINPUT_DEVTYPE_GAMEPAD */
        caps[1] = 1;                                   /* XINPUT_DEVSUBTYPE_GAMEPAD */
        caps[4] = 0xff; caps[5] = 0xf3;                /* Gamepad.wButtons: all but 0x0400/0x0800 */
        caps[6] = 0xff; caps[7] = 0xff;                /* triggers */
        for (int i = 8; i < 16; i += 2) { caps[i] = 0xc0; caps[i + 1] = 0xff; }   /* thumbs */
        caps[16] = 0xff; caps[17] = 0xff; caps[18] = 0xff; caps[19] = 0xff;      /* both motors */
        memcpy(isaac_g(out), caps, sizeof caps);
    }
    cpu->EAX = XI_OK;
}

/* DWORD XInputSetState(DWORD dwUserIndex, XINPUT_VIBRATION *pVibration) --
 * WINAPI, 8. {WORD wLeftMotorSpeed, WORD wRightMotorSpeed}. */
void imp_xinput1_4__XInputSetState(CpuState *restrict cpu) {
    uint32_t slot = isaac_arg(cpu, 0), vib = isaac_arg(cpu, 1);
    uint8_t st[16];
    if (!xi_poll(slot, st)) { cpu->EAX = XI_NOT_CONNECTED; return; }
    if (vib && isaac_is_guest_va(vib) && isaac_is_guest_va(vib + 3u)) {
        const uint8_t *v = (const uint8_t *)isaac_g(vib);
        isaac_xinput_rumble_js((int)slot, v[0] | (v[1] << 8), v[2] | (v[3] << 8));
    }
    cpu->EAX = XI_OK;
}

/* ---- Release 37: Native Real-Player Co-op Auto-Spawn (Issue #28) ---------
 * Binary-verified sequence from Repentance's `addplayer` handler
 * (0x0069205e..0x006920f5):
 *   1. PlayerManager::SpawnCoopPlayer(Game + 0x1baa8, playerType) (0x009b9cd0)
 *      -> returns a real full EntityPlayer* (NEVER a co-op baby ghost, works in
 *      Room 1 AND mid-run drop-in, zero debug console / achievement penalty).
 *   2. EntityPlayer::SetControllerIndex(ep, slot, 0) (0x007a6450)
 *      -> binds directly to XInput controller slot 1..3.
 *   3. Position ep at P0's safe walkable coordinates ([+0x33c/+0x340]).
 *   4. HUD::AssignPlayerHUDs(Game + 0x1da04) (0x009a8620).
 *   5. EntityPlayer post-spawn refresh (0x007bc740). */
#define COOP_GAME_PTR_VA    0x00c71678u
#define COOP_MGR_PTR_VA     0x00c7169cu
#define COOP_MENU_MGR_VA    0x00c72a20u
#define COOP_INPUT_MGR_VA   0x00c57b18u
#define COOP_PAD_VTABLE_VA  0x00b82c80u
#define COOP_PM_OFF         0x1baa8u
#define COOP_ROOM_OFF       0x18300u
#define COOP_CAM_OFF        0x11f8u
#define COOP_HUD_OFF        0x1da04u
#define COOP_FRAME_OFF      0x264f8u
#define COOP_POS_X_OFF      0x33cu
#define COOP_POS_Y_OFF      0x340u
#define COOP_CTRL_OFF       0x1618u
#define COOP_PGD_ACH_OFF    0x4cu           /* g_Manager + 0x14 (PGD) + 0x38 (achievements[]) */
#define COOP_ACH_MAX        0x282u          /* PersistentGameData::Unlocked (0x00929aa0) */
#define COOP_EC_PLAYERS_OFF 0x2a678u        /* g_Manager + 0x2a678: EntityConfig::Players vector */
#define COOP_PLAYER_CFG_SZ  0x148u
#define COOP_PLAYER_ACH_OFF 0xe8u
#define COOP_MENU_SEEDS_OFF 0x178u          /* MenuManager::m_seeds (0x5c bytes) */
#define COOP_MENU_SCR_OFF   0x40u           /* MenuManager::m_activeMenu (19 = ONLINE_SCREEN) */
#define COOP_POPUP_MGR_OFF  0x4d070u        /* g_Manager + 0x4d070: PopupManager std::list<Popup*> */
#define COOP_ONLINE_MOD_OFF 0x4a91cu        /* g_Manager + 0x4a91c: online-mod gate (0x0090e7ff) */
#define COOP_SPAWN_VA       0x009b9cd0u
#define COOP_SET_CTRL_VA    0x007a6450u
#define COOP_HUD_ASSIGN_VA  0x009a8620u
#define COOP_CAM_UPDATE_VA  0x00943830u
#define COOP_POST_SPAWN_VA  0x007bc740u
#define COOP_SEEDS_COPY_VA  0x009e9320u
#define COOP_START_GAME_VA  0x00958aa0u
#define COOP_POPUP_STATE_VA 0x009c1260u

static uint8_t  g_coop_spawn_pending[4];
static int32_t  g_coop_spawn_type[4];
static uint8_t  g_coop_start_pending;
static uint8_t  g_coop_dismiss_ticks;
static int32_t  g_coop_start_ptype;
static int32_t  g_coop_start_diff;
static int      g_coop_spawn_any;

/* Dismiss any active PopupManager popups (e.g. "Lost connection to Steam" left
 * over from ONLINE_SCREEN = 19) using the exact 0x0095bb84..0x0095bba2 path. */
static void coop_dismiss_popups(CpuState *restrict cpu, uint32_t mgr) {
    if (!mgr || !isaac_is_guest_range(mgr, COOP_POPUP_MGR_OFF + 4u)) return;
    uint32_t head = isaac_r32(mgr + COOP_POPUP_MGR_OFF);
    if (!head || !isaac_is_guest_range(head, 12u)) return;
    uint32_t node = isaac_r32(head);
    for (unsigned guard = 0; guard < 16u && node && node != head && isaac_is_guest_range(node, 12u); ++guard) {
        uint32_t popup = isaac_r32(node + 8u);
        uint32_t next  = isaac_r32(node);
        if (popup && isaac_is_guest_range(popup, 0xc0u) && isaac_r32(popup + 4u) != 3u) {
            isaac_w32(popup + 0x18u, 0xfefefefeu);
            CpuState psub = *cpu;
            psub.FS_OFFSET = ISAAC_TEB_VA;
            psub.ECX = popup;
            psub.ESP = (cpu->ESP - 0x1000u) & ~0xFu;
            psub.ESP -= 4u; isaac_w32(psub.ESP, 3u); /* CLOSED = 3 */
            psub.ESP -= 4u; isaac_w32(psub.ESP, 0u);
            isaac_guest_call(COOP_POPUP_STATE_VA, &psub);
        }
        node = next;
    }
}

/* Query the active save slot's live PersistentGameData + EntityConfig::Players
 * (exact match for Repentance+ PersistentGameData::Unlocked @ 0x00929aa0 and
 * players.xml achievement attributes loaded at g_Manager + 0x2a678).
 * Isaac (0) is always unlocked; unplayable sub-characters (ach == -2) return 0. */
int isaac_coop_char_unlocked(int player_type) {
    if (player_type == 0) return 1;
    if (player_type < 0 || player_type > 255) return 0;
    uint32_t mgr = isaac_r32(COOP_MGR_PTR_VA);
    if (!mgr || !isaac_is_guest_range(mgr, COOP_EC_PLAYERS_OFF + 8u)) return 0;
    uint32_t first = isaac_r32(mgr + COOP_EC_PLAYERS_OFF);
    uint32_t last  = isaac_r32(mgr + COOP_EC_PLAYERS_OFF + 4u);
    if (!first || last <= first) return 0;
    uint32_t count = (last - first) / COOP_PLAYER_CFG_SZ;
    if ((uint32_t)player_type >= count) return 0;
    uint32_t at = first + (uint32_t)player_type * COOP_PLAYER_CFG_SZ;
    if (!isaac_is_guest_range(at, COOP_PLAYER_CFG_SZ)) return 0;
    if (isaac_r32(at) != (uint32_t)player_type) return 0;
    int32_t ach = (int32_t)isaac_r32(at + COOP_PLAYER_ACH_OFF);
    if (ach == -2) return 0;
    if (ach <= 0) return 1;
    if ((uint32_t)ach >= COOP_ACH_MAX) return 0;
    if (!isaac_is_guest_range(mgr + COOP_PGD_ACH_OFF + (uint32_t)ach, 1u)) return 0;
    return isaac_r8(mgr + COOP_PGD_ACH_OFF + (uint32_t)ach) != 0 ? 1 : 0;
}

/* Resolve XInput slot (0..3) -> InputManager's live InputDevice::controllerIndex
 * ([obj + 0x0c], verified at 0x004176f0) by matching InputDeviceGamepad's name
 * ([obj + 0x378], verified at 0x00a224a0) == "XInput Controller <slot+1>".
 * Returns -1 if InputManager's hot-plug scan has not yet registered that XInput
 * controller (preventing Repentance's "Controller Disconnected!" pause modal AND
 * handling both Keyboard Host [slot 1 -> ctrl 1] and Gamepad Host [slot 1 -> ctrl 2]). */
static int32_t coop_resolve_controller_index(int xinput_slot) {
    if (xinput_slot < 0 || xinput_slot > 3) return -1;
    uint32_t b = isaac_r32(COOP_INPUT_MGR_VA + 8u);
    uint32_t e = isaac_r32(COOP_INPUT_MGR_VA + 0xcu);
    if (!b || e <= b || ((e - b) & 7u) || (e - b) > 32u * 8u) return -1;
    if (!isaac_is_guest_range(b, e - b)) return -1;
    char want[24];
    memcpy(want, "XInput Controller 1", 20u);
    want[18] = (char)('1' + xinput_slot);
    for (uint32_t p = b; p < e; p += 8u) {
        uint32_t obj = isaac_r32(p);
        if (!obj || !isaac_is_guest_range(obj, 0x37cu)) continue;
        if (isaac_r32(obj) != COOP_PAD_VTABLE_VA) continue;
        uint32_t name_va = isaac_r32(obj + 0x378u);
        if (!name_va || !isaac_is_guest_range(name_va, 20u)) continue;
        if (memcmp(isaac_g(name_va), want, 20u) == 0)
            return (int32_t)isaac_r32(obj + 0x0cu);
    }
    return -1;
}

static uint32_t coop_live_game(uint32_t *out_pb, uint32_t *out_pe, uint32_t *out_p0) {
    uint32_t game = isaac_r32(COOP_GAME_PTR_VA);
    if (!game || !isaac_is_guest_range(game, COOP_FRAME_OFF + 4u)) return 0u;
    uint32_t frame = isaac_r32(game + COOP_FRAME_OFF);
    if (frame < 2u) return 0u;
    uint32_t pb = isaac_r32(game + COOP_PM_OFF);
    uint32_t pe = isaac_r32(game + COOP_PM_OFF + 4u);
    if (!pb || pe <= pb || ((pe - pb) & 3u) || (pe - pb) > 64u * 4u) return 0u;
    if (!isaac_is_guest_range(pb, pe - pb)) return 0u;
    uint32_t p0 = isaac_r32(pb);
    if (!p0 || !isaac_is_guest_range(p0, COOP_CTRL_OFF + 4u)) return 0u;
    if (out_pb) *out_pb = pb;
    if (out_pe) *out_pe = pe;
    if (out_p0) *out_p0 = p0;
    return game;
}

int isaac_coop_in_run(void) {
    return coop_live_game(NULL, NULL, NULL) != 0u ? 1 : 0;
}

int isaac_coop_slot_active(int slot) {
    if (slot < 0 || slot > 3) return 0;
    uint32_t pb = 0u, pe = 0u;
    if (!coop_live_game(&pb, &pe, NULL)) return 0;
    int32_t want_ctrl = (slot == 0) ? 0 : coop_resolve_controller_index(slot);
    if (slot > 0 && want_ctrl < 0) return 0;
    for (uint32_t p = pb; p < pe; p += 4u) {
        uint32_t ep = isaac_r32(p);
        if (!ep || !isaac_is_guest_range(ep, COOP_CTRL_OFF + 4u)) continue;
        if ((int32_t)isaac_r32(ep + COOP_CTRL_OFF) == want_ctrl) return 1;
    }
    return 0;
}

int isaac_coop_queue_spawn(int player_type, int controller_slot) {
    if (controller_slot < 1 || controller_slot > 3) return 0;
    if (player_type < 0 || player_type > 255) return 0;
    if (player_type > 0 && !isaac_coop_char_unlocked(player_type)) return 0;
    g_coop_spawn_type[controller_slot] = (int32_t)player_type;
    g_coop_spawn_pending[controller_slot] = 1u;
    g_coop_spawn_any = 1;
    return 1;
}

/* Queue a direct native New Run launch straight from ONLINE_SCREEN = 19 (or any
 * menu) via CharacterMenu's exact Manager::StartNewGame call (0x00958aa0). */
int isaac_coop_start_run(int p1_player_type, int difficulty) {
    if (p1_player_type < 0 || p1_player_type > 255 || !isaac_coop_char_unlocked(p1_player_type))
        p1_player_type = 0;
    g_coop_start_ptype = (int32_t)p1_player_type;
    g_coop_start_diff = (difficulty == 1) ? 1 : 0;
    g_coop_start_pending = 1u;
    g_coop_spawn_any = 1;
    return 1;
}

/* Called once per presented frame from imp_gdi32__SwapBuffers; 1-branch no-op
 * when nothing is queued (zero solo overhead). */
void isaac_coop_drain_spawns(CpuState *restrict cpu) {
    static int in_drain;
    if (!cpu) return;
    /* Issue #43: browser WebRTC co-op runs locally on the host; clear Nicalis's
     * ONLINE_MODS_NEEDS_RESTART / BANNED gate (2..4 at Manager+0x4a91c, checked
     * by 0x0090e7d0 when clicking ONLINE) so mods/debug console never block it. */
    {
        uint32_t mgr = isaac_r32(COOP_MGR_PTR_VA);
        if (mgr && isaac_is_guest_range(mgr + COOP_ONLINE_MOD_OFF, 4u)) {
            uint32_t st = isaac_r32(mgr + COOP_ONLINE_MOD_OFF);
            if (st >= 2u && st <= 4u) isaac_w32(mgr + COOP_ONLINE_MOD_OFF, 0u);
        }
    }
    if (!g_coop_spawn_any || in_drain) return;
    in_drain = 1;

    /* 0. Direct New Run launch from Multiplayer Lobby (CharacterMenu @ 0x00949f57..0x00949f72). */
    if (g_coop_start_pending) {
        uint32_t mgr = isaac_r32(COOP_MGR_PTR_VA);
        uint32_t menu_mgr = isaac_r32(COOP_MENU_MGR_VA);
        if (mgr && menu_mgr && isaac_is_guest_range(menu_mgr, COOP_MENU_SEEDS_OFF + 0x5cu)) {
            int32_t ptype = g_coop_start_ptype;
            int32_t diff  = g_coop_start_diff;
            g_coop_start_pending = 0u;
            g_coop_dismiss_ticks = 60u;
            /* Clear ONLINE_SCREEN (19) & any active Steam disconnect popup. */
            if (isaac_r32(menu_mgr + COOP_MENU_SCR_OFF) == 19u) {
                isaac_w32(menu_mgr + COOP_MENU_SCR_OFF, 3u);
                isaac_w32(menu_mgr + 4u, isaac_r32(menu_mgr));
            }
            coop_dismiss_popups(cpu, mgr);
            /* Stack layout for Manager::StartNewGame(playerType, challenge=0, Seeds, difficulty)
             * (__stdcall, ret 0x68): [ESP+4]=ptype, [ESP+8]=0, [ESP+0xc..0x67]=Seeds(0x5c), [ESP+0x68]=diff. */
            uint32_t base_esp = (cpu->ESP - 0x1000u) & ~0xFu;
            uint32_t diff_sp  = base_esp - 4u;
            uint32_t seeds_sp = diff_sp - 0x5cu;
            isaac_w32(diff_sp, (uint32_t)diff);

            CpuState sub = *cpu;
            sub.FS_OFFSET = ISAAC_TEB_VA;
            sub.ECX = seeds_sp;
            sub.ESP = seeds_sp - 8u;
            isaac_w32(sub.ESP + 4u, menu_mgr + COOP_MENU_SEEDS_OFF);
            isaac_w32(sub.ESP, 0u);
            isaac_guest_call(COOP_SEEDS_COPY_VA, &sub);

            sub = *cpu;
            sub.FS_OFFSET = ISAAC_TEB_VA;
            sub.ESP = seeds_sp - 12u;
            isaac_w32(sub.ESP + 8u, 0u);               /* challenge = 0 */
            isaac_w32(sub.ESP + 4u, (uint32_t)ptype);  /* P1 playerType */
            isaac_w32(sub.ESP, 0u);                    /* return address */
            isaac_guest_call(COOP_START_GAME_VA, &sub);
            isaac_log("[isaac][coop] StartNewGame(p1=%d, diff=%d) queued directly from lobby",
                      (int)ptype, (int)diff);
        }
        g_coop_spawn_any = (g_coop_start_pending | g_coop_dismiss_ticks | g_coop_spawn_pending[1] | g_coop_spawn_pending[2] | g_coop_spawn_pending[3]) ? 1 : 0;
        in_drain = 0;
        return;
    }

    if (g_coop_dismiss_ticks) {
        --g_coop_dismiss_ticks;
        uint32_t mgr = isaac_r32(COOP_MGR_PTR_VA);
        coop_dismiss_popups(cpu, mgr);
    }

    uint32_t pb = 0u, pe = 0u, p0 = 0u;
    uint32_t game = coop_live_game(&pb, &pe, &p0);
    if (!game) {
        g_coop_spawn_any = (g_coop_start_pending | g_coop_dismiss_ticks | g_coop_spawn_pending[1] | g_coop_spawn_pending[2] | g_coop_spawn_pending[3]) ? 1 : 0;
        in_drain = 0;
        return;
    }
    for (int slot = 1; slot <= 3; ++slot) {
        if (!g_coop_spawn_pending[slot]) continue;
        /* Wait until InputManager's hot-plug scan has registered "XInput Controller <slot+1>"
         * so Repentance never triggers the "Controller Disconnected!" pause modal. */
        int32_t dev_ctrl = coop_resolve_controller_index(slot);
        if (dev_ctrl < 0) continue;
        if (isaac_coop_slot_active(slot)) {
            g_coop_spawn_pending[slot] = 0u;
            continue;
        }
        if (!coop_live_game(&pb, &pe, &p0)) break;
        uint32_t nplayers = (pe - pb) >> 2;
        if (nplayers >= 4u) {
            g_coop_spawn_pending[slot] = 0u;
            isaac_log("[isaac][coop] skipping spawn for slot %d: already at %u players", slot, nplayers);
            continue;
        }
        int32_t ptype = g_coop_spawn_type[slot];
        g_coop_spawn_pending[slot] = 0u;
        if (ptype > 0 && !isaac_coop_char_unlocked(ptype)) {
            isaac_log("[isaac][coop] refusing locked character type=%d on slot %d", (int)ptype, slot);
            continue;
        }

        /* 1. PlayerManager::SpawnCoopPlayer(pm, playerType) -- __thiscall, ret 4 */
        CpuState sub = *cpu;
        sub.FS_OFFSET = ISAAC_TEB_VA;
        sub.ECX = game + COOP_PM_OFF;
        sub.ESP = (cpu->ESP - 0x1000u) & ~0xFu;
        sub.ESP -= 4u; isaac_w32(sub.ESP, (uint32_t)ptype);
        sub.ESP -= 4u; isaac_w32(sub.ESP, 0u);
        isaac_guest_call(COOP_SPAWN_VA, &sub);
        uint32_t ep = sub.EAX;
        if (!ep || !isaac_is_guest_range(ep, COOP_CTRL_OFF + 4u)) {
            isaac_log("[isaac][coop] SpawnCoopPlayer(type=%d, slot=%d) returned 0x%08x", (int)ptype, slot, ep);
            continue;
        }

        /* 2. EntityPlayer::SetControllerIndex(ep, dev_ctrl, 0) -- __thiscall, ret 8 */
        sub = *cpu;
        sub.FS_OFFSET = ISAAC_TEB_VA;
        sub.ECX = ep;
        sub.ESP = (cpu->ESP - 0x1000u) & ~0xFu;
        sub.ESP -= 4u; isaac_w32(sub.ESP, 0u);
        sub.ESP -= 4u; isaac_w32(sub.ESP, (uint32_t)dev_ctrl);
        sub.ESP -= 4u; isaac_w32(sub.ESP, 0u);
        isaac_guest_call(COOP_SET_CTRL_VA, &sub);

        /* 3. Place new player at P0's safe standing coordinates (never clips walls/pits). */
        isaac_w32(ep + COOP_POS_X_OFF, isaac_r32(p0 + COOP_POS_X_OFF));
        isaac_w32(ep + COOP_POS_Y_OFF, isaac_r32(p0 + COOP_POS_Y_OFF));

        /* 4. HUD::AssignPlayerHUDs(Game + 0x1da04) -- __thiscall, ret */
        sub = *cpu;
        sub.FS_OFFSET = ISAAC_TEB_VA;
        sub.ECX = game + COOP_HUD_OFF;
        sub.ESP = (cpu->ESP - 0x1000u) & ~0xFu;
        sub.ESP -= 4u; isaac_w32(sub.ESP, 0u);
        isaac_guest_call(COOP_HUD_ASSIGN_VA, &sub);

        /* 4b. Room::Camera::Update (0x0042a7b7..0x0042a7c8) so multi-player camera tracks all players. */
        uint32_t room = isaac_r32(game + COOP_ROOM_OFF);
        if (room && isaac_is_guest_range(room, COOP_CAM_OFF + 4u)) {
            uint32_t cam = isaac_r32(room + COOP_CAM_OFF);
            if (cam && isaac_is_guest_range(cam, 0x90u)) {
                sub = *cpu;
                sub.FS_OFFSET = ISAAC_TEB_VA;
                sub.ECX = cam;
                sub.ESP = (cpu->ESP - 0x1000u) & ~0xFu;
                sub.ESP -= 4u; isaac_w32(sub.ESP, 0u);
                isaac_guest_call(COOP_CAM_UPDATE_VA, &sub);
            }
        }

        /* 5. EntityPlayer post-spawn cache refresh -- __thiscall, ret */
        sub = *cpu;
        sub.FS_OFFSET = ISAAC_TEB_VA;
        sub.ECX = ep;
        sub.ESP = (cpu->ESP - 0x1000u) & ~0xFu;
        sub.ESP -= 4u; isaac_w32(sub.ESP, 0u);
        isaac_guest_call(COOP_POST_SPAWN_VA, &sub);

        uint32_t after_n = nplayers + 1u;
        if (coop_live_game(&pb, &pe, NULL)) after_n = (pe - pb) >> 2;
        isaac_log("[isaac][coop] spawned real EntityPlayer 0x%08x (type=%d) on slot %d (ctrl=%d, players=%u)",
                  ep, (int)ptype, slot, (int)dev_ctrl, after_n);
    }
    g_coop_spawn_any = (g_coop_start_pending | g_coop_dismiss_ticks | g_coop_spawn_pending[1] | g_coop_spawn_pending[2] | g_coop_spawn_pending[3]) ? 1 : 0;
    in_drain = 0;
}
