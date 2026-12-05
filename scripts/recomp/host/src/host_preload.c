/* host_preload.c -- Release 32 zero-wait opportunistic per-floor preloader.
 *
 * Polled once per presented frame from isaac_web_present() (before the frame's
 * optional idle GPU texture drip). Reads the guest's live Game / Level / Room /
 * RoomDescriptor / RoomConfig_Room layout once a floor finishes initialising,
 * resolves the floor's likely windowed archive slices through the passive KAGE
 * index in host_shims_fs.c, notifies host_gl_lazy.c of the new floor generation,
 * and fires a synchronous, fire-and-forget Module.isaacFloorHint(obj) event so
 * the browser Worker and mod pack loader can warm floor assets off-thread.
 *
 * Invariants:
 *   - Zero added wait: never blocks Level::Init, never suspends JSPI, never
 *     returns a Promise from EM_JS.
 *   - Zero combat lag: steady-state check is ~5 guest reads; returns idle_ok=0
 *     during transitions, first 2 frames of a floor, or busy combat rooms
 *     (> 48 active entities) so idle GPU texture drip never runs under load.
 *   - Strict guest-pointer safety: every guest read is bounds-checked against
 *     isaac_is_guest_va() before dereferencing; corrupt/modded pointers never trap.
 *   - ISAAC_PRELOAD=0 disables floor hints and returns idle_ok=0. */
#include "isaac_host.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

/* Disassembly-verified offsets against tools/isaac-ng.unpacked.exe (R32). */
#define PL_GAME_PTR_VA        0x00c71678u
#define PL_OFF_STAGE          0x00000u  /* Level.m_Stage (1..13) */
#define PL_OFF_STAGE_TYPE     0x00004u  /* Level.m_StageType (0..5) */
#define PL_OFF_ROOMS          0x00014u  /* Level.m_Rooms[169], stride 0xb8 */
#define PL_ROOMDESC_STRIDE    0x000b8u
#define PL_ROOMDESC_DATA      0x00010u  /* RoomConfig_Room *Data */
#define PL_ROOMDESC_OVERRIDE  0x00014u  /* RoomConfig_Room *OverrideData */
#define PL_ROOMCFG_TYPE       0x00008u  /* int32_t Type */
#define PL_ROOMCFG_SUBTYPE    0x00010u  /* uint32_t Subtype (Boss ID in ROOM_BOSS) */
#define PL_ROOMCFG_SPAWNS     0x00040u  /* RoomConfig_Spawn *Spawns */
#define PL_ROOMCFG_SPAWN_CNT  0x00044u  /* uint16_t SpawnCount */
#define PL_ROOMCFG_SPAN       0x00048u
#define PL_SPAWN_STRIDE       0x00010u
#define PL_SPAWN_ENTRIES      0x00004u  /* RoomConfig_Entry *Entries */
#define PL_SPAWN_ENTRY_CNT    0x00008u  /* uint8_t EntryCount */
#define PL_ENTRY_STRIDE       0x0000cu
#define PL_ENTRY_TYPE         0x00000u  /* int32_t Type */
#define PL_ENTRY_VARIANT      0x00004u  /* uint16_t Variant */
#define PL_OFF_ROOM_COUNT     0x182ccu  /* Level.m_RoomCount */
#define PL_OFF_CUR_ROOM       0x18300u  /* Game.m_Room (Room*) */
#define PL_ROOM_ENT_COUNT     0x01264u  /* Room.EntityList.count */
#define PL_ROOM_BACKDROP      0x01d18u  /* Room.m_BackdropType */
#define PL_OFF_RT_STATE       0x1b83cu  /* RoomTransition.m_State (0 = idle) */
#define PL_OFF_START_SEED     0x1bb88u  /* Game.m_Seeds.m_StartSeed */
#define PL_OFF_FRAME_COUNT    0x264f8u  /* Game.m_FrameCount */
#define PL_GAME_SPAN          0x26500u
#define PL_ROOM_SPAN          0x01d20u

#define PL_FS_WIN             (1u << 20)
#define PL_MAX_ROOMS          169u
#define PL_MAX_SPAWNS         512u
#define PL_MAX_ENTRIES        64u
#define PL_MAX_BACKDROPS      16u
#define PL_MAX_BOSSES         16u
#define PL_MAX_RTYPES         32u
#define PL_MAX_ENTITIES       64u
#define PL_MAX_WINDOWS        6u
#define PL_MAX_MODHINTS       16u
#define PL_COMBAT_ENT_LIMIT   48u

/* RoomType enum values (Isaac Repentance) */
#define PL_RT_SHOP            2u
#define PL_RT_TREASURE        4u
#define PL_RT_BOSS            5u
#define PL_RT_MINIBOSS        6u
#define PL_RT_SECRET          7u
#define PL_RT_SUPERSECRET     8u
#define PL_RT_ARCADE          9u
#define PL_RT_CHALLENGE       11u
#define PL_RT_LIBRARY         12u
#define PL_RT_SACRIFICE       13u
#define PL_RT_DEVIL           14u
#define PL_RT_ANGEL           15u
#define PL_RT_DICE            21u
#define PL_RT_PLANETARIUM     24u

/* ---- stage & backdrop asset tables (from Repentance stages/music/backdrops.xml) ---- */
typedef struct {
    const char *slug;
    uint32_t    backdrop_id;
    const char *music_path;
    const char *music_layer;
    const char *props_anm2;
} pl_stage_meta;

static const pl_stage_meta *pl_stage_info(uint32_t stage, uint32_t stype) {
    static const pl_stage_meta
        m_basement   = { "basement", 1u, "music/Diptera Sonata(Basement).ogg", "music/Diptera Layer.ogg", "gfx/grid/props_01_basement.anm2" },
        m_cellar     = { "cellar", 2u, "music/The Cellar Alt.ogg", "music/The Cellar Layer.ogg", "gfx/grid/props_01_basement.anm2" },
        m_burning    = { "burning_basement", 3u, "music/Afterbirth/burning basement Loop.ogg", "music/Afterbirth/burning basement Layer.ogg", "gfx/grid/props_01_basement.anm2" },
        m_downpour   = { "downpour", 31u, "music/Repentance/Downpour.ogg", "music/Repentance/Downpour Heavy.ogg", "gfx/grid/props_01_basement.anm2" },
        m_dross      = { "dross", 45u, "music/Repentance/Sewer.ogg", "music/Repentance/Sewer Heavy.ogg", "gfx/grid/props_01_basement.anm2" },
        m_caves      = { "caves", 4u, "music/The Caves.ogg", "music/The Caves Layer.ogg", "gfx/grid/props_03_caves.anm2" },
        m_catacombs  = { "catacombs", 5u, "music/Catacombs.ogg", "music/Catacombs Layer.ogg", "gfx/grid/props_03_caves.anm2" },
        m_flooded    = { "flooded_caves", 6u, "music/Afterbirth/Kave Diluvii (Flooded Caves) loop.ogg", NULL, "gfx/grid/props_03_caves.anm2" },
        m_mines      = { "mines", 32u, "music/Repentance/Mines.ogg", "music/Repentance/Mines Heavy.ogg", "gfx/grid/props_03_caves.anm2" },
        m_ashpit     = { "ashpit", 46u, "music/Repentance/Ash Pit.ogg", NULL, "gfx/grid/props_03_caves.anm2" },
        m_depths     = { "depths", 7u, "music/The Depths.ogg", "music/The Depths Layer.ogg", "gfx/grid/Props_05_Depths.anm2" },
        m_necropolis = { "necropolis", 8u, "music/Necropolis.ogg", "music/Necropolis Layer.ogg", "gfx/grid/Props_05_Depths.anm2" },
        m_dank       = { "dank_depths", 9u, "music/Afterbirth/Pulso Profundum (dank Depths ) Loop.ogg", NULL, "gfx/grid/Props_05_Depths.anm2" },
        m_mausoleum  = { "mausoleum", 33u, "music/Repentance/Mausoleum.ogg", "music/Repentance/Mausoleum Heavy.ogg", "gfx/grid/Props_05_Depths.anm2" },
        m_gehenna    = { "gehenna", 47u, "music/Repentance/Gehenna.ogg", "music/Repentance/Gehenna Heavy.ogg", "gfx/grid/Props_05_Depths.anm2" },
        m_womb       = { "womb", 10u, "music/The Womb Chapter Four.ogg", "music/The Womb Layer.ogg", "gfx/grid/Props_07_The Womb.anm2" },
        m_utero      = { "utero", 11u, "music/Utero.ogg", "music/Utero Heavy.ogg", "gfx/grid/Props_07_The Womb.anm2" },
        m_scarred    = { "scarred_womb", 12u, "music/Afterbirth/Cicatrix (Scarred Womb) Loop.ogg", NULL, "gfx/grid/Props_07_The Womb.anm2" },
        m_corpse     = { "corpse", 34u, "music/Repentance/Corpse.ogg", "music/Repentance/Corpse Layer.ogg", "gfx/grid/props_07_the corpse.anm2" },
        m_bluewomb   = { "blue_womb", 13u, "music/Afterbirth/Nativitate (Dead Womb Floor) Loop.ogg", NULL, "gfx/grid/Props_07_The Womb_blue.anm2" },
        m_sheol      = { "sheol", 14u, "music/Sheol.ogg", "music/Sheol Layer.ogg", NULL },
        m_cathedral  = { "cathedral", 15u, "music/Cathedral Chant.ogg", "music/Cathedral Layer.ogg", NULL },
        m_darkroom   = { "dark_room", 16u, "music/Dark Room Alt Chapter 6.ogg", NULL, NULL },
        m_chest      = { "chest", 17u, "music/Chest Room Chapter 6.ogg", "music/Chest Layer.ogg", NULL },
        m_void       = { "void", 1u, "music/Void.ogg", NULL, NULL },
        m_home       = { "home", 50u, "music/Repentance/Echoes Of Mom.ogg", "music/Repentance/Echoes of Mom Twisted V2.ogg", NULL };

    switch (stage) {
    case 1u: case 2u:
        if (stype == 1u) return &m_cellar;
        if (stype == 2u) return &m_burning;
        if (stype == 4u) return &m_downpour;
        if (stype == 5u) return &m_dross;
        return &m_basement;
    case 3u: case 4u:
        if (stype == 1u) return &m_catacombs;
        if (stype == 2u) return &m_flooded;
        if (stype == 4u) return &m_mines;
        if (stype == 5u) return &m_ashpit;
        return &m_caves;
    case 5u: case 6u:
        if (stype == 1u) return &m_necropolis;
        if (stype == 2u) return &m_dank;
        if (stype == 4u) return &m_mausoleum;
        if (stype == 5u) return &m_gehenna;
        return &m_depths;
    case 7u: case 8u:
        if (stype == 1u) return &m_utero;
        if (stype == 2u) return &m_scarred;
        if (stype >= 4u) return &m_corpse;
        return &m_womb;
    case 9u:  return &m_bluewomb;
    case 10u: return (stype == 1u) ? &m_cathedral : &m_sheol;
    case 11u: return (stype == 1u) ? &m_chest : &m_darkroom;
    case 12u: return &m_void;
    case 13u: return &m_home;
    default:  return &m_basement;
    }
}

static const char *pl_backdrop_path(uint32_t id) {
    switch (id) {
    case 1u:  return "gfx/backdrop/01_Basement.png";
    case 2u:  return "gfx/backdrop/02_Cellar.png";
    case 3u:  return "gfx/backdrop/13_The Burning Basement.png";
    case 4u:  return "gfx/backdrop/03_Caves.png";
    case 5u:  return "gfx/backdrop/04_Catacombs.png";
    case 6u:  return "gfx/backdrop/14_The Drowned Caves.png";
    case 7u:  return "gfx/backdrop/05_Depths.png";
    case 8u:  return "gfx/backdrop/06_Necropolis.png";
    case 9u:  return "gfx/backdrop/15_The Dank Depths.png";
    case 10u: return "gfx/backdrop/07_The Womb.png";
    case 11u: return "gfx/backdrop/08_Utero.png";
    case 12u: return "gfx/backdrop/16_The Scarred Womb.png";
    case 13u: return "gfx/backdrop/18_Blue Womb.png";
    case 14u: return "gfx/backdrop/09_Sheol.png";
    case 15u: return "gfx/backdrop/10_Cathedral.png";
    case 16u: return "gfx/backdrop/12_DarkRoom.png";
    case 17u: return "gfx/backdrop/11_Chest.png";
    case 19u: return "gfx/backdrop/0A_Library.png";
    case 20u: return "gfx/backdrop/0B_Shop.png";
    case 21u: return "gfx/backdrop/0C_IsaacsRoom.png";
    case 22u: return "gfx/backdrop/0D_BarrenRoom.png";
    case 23u: return "gfx/backdrop/0F_SecretRoom.png";
    case 24u: return "gfx/backdrop/0E_DiceRoom.png";
    case 25u: return "gfx/backdrop/0E_Arcade.png";
    case 27u: return "gfx/backdrop/17_Blue Secret.png";
    case 30u: return "gfx/backdrop/0G_SacrificeRoom.png";
    case 31u: return "gfx/backdrop/01x_Downpour.png";
    case 32u: return "gfx/backdrop/03x_Mines.png";
    case 33u: return "gfx/backdrop/05x_Mausoleum.png";
    case 34u: return "gfx/backdrop/07x_Corpse.png";
    case 35u: return "gfx/backdrop/planetarium.anm2";
    case 45u: return "gfx/backdrop/02x_Dross.png";
    case 46u: return "gfx/backdrop/04x_Ashpit.png";
    case 47u: return "gfx/backdrop/06x_Gehenna.png";
    case 49u: return "gfx/backdrop/0Ex_Isaacs_Bedroom.png";
    case 50u: return "gfx/backdrop/0Fx_Hallway.png";
    case 51u: return "gfx/backdrop/0Gx_Moms_Bedroom.png";
    default:  return NULL;
    }
}

static const char *pl_boss_music(uint32_t stage, uint32_t stype) {
    if (stage == 6u && stype <= 2u) return "music/Fight Ogg/Mom Fight.ogg";
    if (stage == 8u && stype <= 2u) return "music/Fight Ogg/Womb Fight.ogg";
    if (stage == 8u && stype >= 4u) return "music/Repentance/MOTHER_BOSS_V6.ogg";
    if (stage == 9u)  return "music/Afterbirth/Morituros (dead womb boss) Loop.ogg";
    if (stage == 10u) return (stype == 1u) ? "music/Fight Ogg/Isaac Fight.ogg" : "music/Fight Ogg/Satan Fight.ogg";
    if (stage == 11u) return (stype == 1u) ? "music/Fight Ogg/Chest Fight.ogg" : "music/Fight Ogg/Dark Room Fight.ogg";
    if (stage == 12u) return "music/Fight Ogg/Delirium Fight.ogg";
    if (stage == 13u) return "music/Repentance/Static Boss Light V2.ogg";
    if (stype >= 4u)  return "music/Repentance/Boss ALT.ogg";
    if (stype == 2u)  return "music/Afterbirth/Cerebrum Dispersio (boss alt) Loop.ogg";
    return "music/Fight Ogg/Basic Boss Fight.ogg";
}

/* ---- JS bridge & test hook ------------------------------------------------ */
typedef void (*isaac_preload_hint_cb)(const char *json);
static isaac_preload_hint_cb g_hint_cb;
void isaac_preload_set_hint_cb(isaac_preload_hint_cb cb) { g_hint_cb = cb; }

#ifdef __EMSCRIPTEN__
EM_JS(void, isaac_preload_emit_js, (const char *json), {
    if (typeof Module.isaacFloorHint !== "function") return;
    try {
        var s = "";
        for (var i = json; HEAPU8[i]; i++) s += String.fromCharCode(HEAPU8[i]);
        Module.isaacFloorHint(JSON.parse(s));
    } catch (e) {}
});
EM_JS(void, isaac_preload_sync_drip_js,
      (uint32_t floor_gen, uint32_t drip_count, double drip_bytes, double drip_ms,
       uint32_t skipped_busy, uint32_t skipped_lowram), {
    try {
        Module._isaacGlDripStats = {
            floorGen: floor_gen >>> 0,
            dripCount: drip_count >>> 0,
            dripBytes: drip_bytes,
            dripMs: drip_ms,
            dripSkippedBusy: skipped_busy >>> 0,
            dripSkippedLowram: skipped_lowram >>> 0
        };
    } catch (e) {}
});
#else
static void isaac_preload_emit_js(const char *json) { (void)json; }
static void isaac_preload_sync_drip_js(uint32_t a, uint32_t b, double c, double d, uint32_t e, uint32_t f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}
#endif

/* ---- module state --------------------------------------------------------- */
static int      g_preload_enabled = -1;
static uint32_t g_gen;
static int      g_in_run;
static uint32_t g_seed, g_stage, g_stage_type, g_room_count, g_first_cfg_va;
static uint32_t g_floor_frames;
static uint32_t g_sync_gen, g_sync_count, g_sync_busy, g_sync_lowram;
static int      g_sync_init;

static int pl_enabled(void) {
    if (g_preload_enabled < 0) {
        const char *e = getenv("ISAAC_PRELOAD");
        g_preload_enabled = (e && *e == '0') ? 0 : 1;
    }
    return g_preload_enabled;
}

void isaac_preload_reset(void) {
    g_preload_enabled = -1;
    g_gen = 0u;
    g_in_run = 0;
    g_seed = g_stage = g_stage_type = g_room_count = g_first_cfg_va = 0u;
    g_floor_frames = 0u;
    g_sync_gen = g_sync_count = g_sync_busy = g_sync_lowram = 0u;
    g_sync_init = 0;
}

static inline int pl_guest_span_ok(uint32_t va, uint32_t span) {
    if (!va || !span) return 0;
    uint32_t end = va + span - 1u;
    if (end < va) return 0;
    return isaac_is_guest_va(va) && isaac_is_guest_va(end);
}

static void pl_sync_drip_stats(void) {
    isaac_lazy_drip_stats st;
    memset(&st, 0, sizeof st);
    isaac_gl_lazy_drip_stats(&st);
    if (!g_sync_init || st.floor_gen != g_sync_gen || st.drip_count != g_sync_count ||
        st.drip_skipped_busy != g_sync_busy || st.drip_skipped_lowram != g_sync_lowram) {
        g_sync_init = 1;
        g_sync_gen = st.floor_gen;
        g_sync_count = st.drip_count;
        g_sync_busy = st.drip_skipped_busy;
        g_sync_lowram = st.drip_skipped_lowram;
        isaac_preload_sync_drip_js(st.floor_gen, st.drip_count, (double)st.drip_bytes,
                                   st.drip_ms, st.drip_skipped_busy, st.drip_skipped_lowram);
    }
}

/* ---- deduplicated floor hint collector ------------------------------------ */
typedef struct {
    const char *src;
    uint32_t    off;
    uint32_t    len;
} pl_win;

typedef struct {
    uint32_t backdrops[PL_MAX_BACKDROPS];
    uint32_t n_backdrops;
    uint32_t bosses[PL_MAX_BOSSES];
    uint32_t n_bosses;
    uint32_t rtypes[PL_MAX_RTYPES];
    uint32_t n_rtypes;
    uint32_t ent_type[PL_MAX_ENTITIES];
    uint32_t ent_var[PL_MAX_ENTITIES];
    uint32_t n_ents;
    pl_win   wins[PL_MAX_WINDOWS];
    uint32_t n_wins;
    char     mod_hints[PL_MAX_MODHINTS][32];
    uint32_t n_mod_hints;
} pl_floor_plan;

static void pl_add_u32(uint32_t *arr, uint32_t *n, uint32_t cap, uint32_t v) {
    if (!v || *n >= cap) return;
    for (uint32_t i = 0; i < *n; ++i) if (arr[i] == v) return;
    arr[(*n)++] = v;
}
static int pl_has_u32(const uint32_t *arr, uint32_t n, uint32_t v) {
    for (uint32_t i = 0; i < n; ++i) if (arr[i] == v) return 1;
    return 0;
}
static void pl_add_ent(pl_floor_plan *p, uint32_t ty, uint32_t var) {
    if (p->n_ents >= PL_MAX_ENTITIES) return;
    for (uint32_t i = 0; i < p->n_ents; ++i)
        if (p->ent_type[i] == ty && p->ent_var[i] == var) return;
    p->ent_type[p->n_ents] = ty;
    p->ent_var[p->n_ents] = var;
    ++p->n_ents;
}
static void pl_add_modhint(pl_floor_plan *p, const char *tok) {
    if (!tok || !*tok || p->n_mod_hints >= PL_MAX_MODHINTS) return;
    for (uint32_t i = 0; i < p->n_mod_hints; ++i)
        if (strcmp(p->mod_hints[i], tok) == 0) return;
    snprintf(p->mod_hints[p->n_mod_hints], sizeof p->mod_hints[0], "%s", tok);
    ++p->n_mod_hints;
}
static void pl_add_win(pl_floor_plan *p, const char *src, uint32_t win_off, uint32_t file_size) {
    if (!src || p->n_wins >= PL_MAX_WINDOWS) return;
    if (isaac_fs_window_resident(src, win_off)) return;
    uint32_t len = PL_FS_WIN;
    if (file_size > 0u) {
        if (win_off >= file_size) return;
        uint32_t rem = file_size - win_off;
        if (rem < len) len = rem;
    }
    for (uint32_t i = 0; i < p->n_wins; ++i)
        if (p->wins[i].off == win_off && (p->wins[i].src == src || strcmp(p->wins[i].src, src) == 0))
            return;
    p->wins[p->n_wins].src = src;
    p->wins[p->n_wins].off = win_off;
    p->wins[p->n_wins].len = len;
    ++p->n_wins;
}
static void pl_lookup_asset(pl_floor_plan *p, const char *rel_path, uint32_t max_wins) {
    if (!rel_path || p->n_wins >= PL_MAX_WINDOWS) return;
    const char *src = NULL;
    uint32_t off = 0u, sz = 0u;
    if (!isaac_fs_archive_lookup(rel_path, &src, &off, &sz)) return;
    uint32_t fsz = isaac_fs_archive_file_size(src);
    uint32_t w0 = off & ~(PL_FS_WIN - 1u);
    pl_add_win(p, src, w0, fsz);
    if (max_wins > 1u && sz > 0u) {
        uint64_t end = (uint64_t)off + (uint64_t)sz;
        uint32_t w1 = w0 + PL_FS_WIN;
        if (end > (uint64_t)w1 && (!fsz || w1 < fsz))
            pl_add_win(p, src, w1, fsz);
    }
}

/* ---- bounds-checked JSON builder ------------------------------------------ */
typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} pl_jb;

static void jb_ch(pl_jb *j, char c) {
    if (j->len + 1u < j->cap) {
        j->buf[j->len++] = c;
        j->buf[j->len] = '\0';
    }
}
static void jb_raw(pl_jb *j, const char *s) {
    if (!s) return;
    while (*s && j->len + 1u < j->cap) j->buf[j->len++] = *s++;
    if (j->cap) j->buf[j->len] = '\0';
}
static void jb_u32(pl_jb *j, uint32_t v) {
    char tmp[16];
    snprintf(tmp, sizeof tmp, "%u", v);
    jb_raw(j, tmp);
}
static void jb_str(pl_jb *j, const char *s) {
    jb_ch(j, '"');
    if (s) {
        for (; *s; ++s) {
            unsigned char c = (unsigned char)*s;
            if (c == '"' || c == '\\') { jb_ch(j, '\\'); jb_ch(j, (char)c); }
            else if (c >= 0x20u && c < 0x7fu) jb_ch(j, (char)c);
        }
    }
    jb_ch(j, '"');
}

static void pl_emit_floor_hint(uint32_t game, uint32_t room, uint32_t seed,
                               uint32_t stage, uint32_t stype, uint32_t room_count,
                               int is_new_run) {
    static pl_floor_plan plan;
    static char json_buf[8192];
    memset(&plan, 0, sizeof plan);

    const pl_stage_meta *sm = pl_stage_info(stage, stype);
    uint32_t cur_bd = isaac_r32(room + PL_ROOM_BACKDROP);
    pl_add_u32(plan.backdrops, &plan.n_backdrops, PL_MAX_BACKDROPS, cur_bd);
    pl_add_u32(plan.backdrops, &plan.n_backdrops, PL_MAX_BACKDROPS, sm->backdrop_id);

    /* Walk Level.m_Rooms[0..room_count-1] safely. */
    uint32_t lim = room_count < PL_MAX_ROOMS ? room_count : PL_MAX_ROOMS;
    for (uint32_t i = 0; i < lim; ++i) {
        uint32_t desc = game + PL_OFF_ROOMS + i * PL_ROOMDESC_STRIDE;
        if (!pl_guest_span_ok(desc, PL_ROOMDESC_STRIDE)) break;
        uint32_t cfg = isaac_r32(desc + PL_ROOMDESC_OVERRIDE);
        if (!cfg) cfg = isaac_r32(desc + PL_ROOMDESC_DATA);
        if (!pl_guest_span_ok(cfg, PL_ROOMCFG_SPAN)) continue;

        uint32_t rtype = isaac_r32(cfg + PL_ROOMCFG_TYPE);
        uint32_t rsub  = isaac_r32(cfg + PL_ROOMCFG_SUBTYPE);
        pl_add_u32(plan.rtypes, &plan.n_rtypes, PL_MAX_RTYPES, rtype);
        if ((rtype == PL_RT_BOSS || rtype == PL_RT_MINIBOSS) && rsub > 0u)
            pl_add_u32(plan.bosses, &plan.n_bosses, PL_MAX_BOSSES, rsub);

        /* Record special-room backdrops when present on this floor. */
        if (rtype == PL_RT_SHOP)        pl_add_u32(plan.backdrops, &plan.n_backdrops, PL_MAX_BACKDROPS, 20u);
        else if (rtype == PL_RT_SECRET) pl_add_u32(plan.backdrops, &plan.n_backdrops, PL_MAX_BACKDROPS, 23u);
        else if (rtype == PL_RT_ARCADE) pl_add_u32(plan.backdrops, &plan.n_backdrops, PL_MAX_BACKDROPS, 25u);
        else if (rtype == PL_RT_LIBRARY) pl_add_u32(plan.backdrops, &plan.n_backdrops, PL_MAX_BACKDROPS, 19u);
        else if (rtype == PL_RT_SACRIFICE) pl_add_u32(plan.backdrops, &plan.n_backdrops, PL_MAX_BACKDROPS, 30u);
        else if (rtype == PL_RT_DICE)   pl_add_u32(plan.backdrops, &plan.n_backdrops, PL_MAX_BACKDROPS, 24u);
        else if (rtype == PL_RT_PLANETARIUM) pl_add_u32(plan.backdrops, &plan.n_backdrops, PL_MAX_BACKDROPS, 35u);

        /* Walk RoomConfig_Spawn -> RoomConfig_Entry for enemy/boss entity types. */
        if (plan.n_ents < PL_MAX_ENTITIES) {
            uint32_t sp_va  = isaac_r32(cfg + PL_ROOMCFG_SPAWNS);
            uint32_t sp_cnt = isaac_r16(cfg + PL_ROOMCFG_SPAWN_CNT);
            if (sp_cnt > PL_MAX_SPAWNS) sp_cnt = PL_MAX_SPAWNS;
            if (sp_va && sp_cnt && pl_guest_span_ok(sp_va, sp_cnt * PL_SPAWN_STRIDE)) {
                for (uint32_t si = 0; si < sp_cnt && plan.n_ents < PL_MAX_ENTITIES; ++si) {
                    uint32_t sp = sp_va + si * PL_SPAWN_STRIDE;
                    uint32_t ent_va  = isaac_r32(sp + PL_SPAWN_ENTRIES);
                    uint32_t ent_cnt = isaac_r8(sp + PL_SPAWN_ENTRY_CNT);
                    if (ent_cnt > PL_MAX_ENTRIES) ent_cnt = PL_MAX_ENTRIES;
                    if (!ent_va || !ent_cnt || !pl_guest_span_ok(ent_va, ent_cnt * PL_ENTRY_STRIDE))
                        continue;
                    for (uint32_t ei = 0; ei < ent_cnt && plan.n_ents < PL_MAX_ENTITIES; ++ei) {
                        uint32_t ev = ent_va + ei * PL_ENTRY_STRIDE;
                        int32_t  ty = (int32_t)isaac_r32(ev + PL_ENTRY_TYPE);
                        uint32_t vr = isaac_r16(ev + PL_ENTRY_VARIANT);
                        if (ty >= 10 && ty < 1000) pl_add_ent(&plan, (uint32_t)ty, vr);
                    }
                }
            }
        }
    }

    /* Resolve ONLY the highest-precision un-resident windows (<= 6) for first
     * visits: guaranteed Boss Room music/jingle/calm + current stage streaming
     * music continuation, layer, props, and backdrop. Optional rooms are left
     * to repeat-visit stageTrails so 30 Mbps links are never starved. */
    int has_boss = pl_has_u32(plan.rtypes, plan.n_rtypes, PL_RT_BOSS) ||
                   pl_has_u32(plan.rtypes, plan.n_rtypes, PL_RT_MINIBOSS);
    if (has_boss) {
        pl_lookup_asset(&plan, pl_boss_music(stage, stype), 1u);
        pl_lookup_asset(&plan, "music/JINGLE OGG/Boss Fight intro jingle V2.1.ogg", 2u);
        pl_lookup_asset(&plan, "music/The Calm.ogg", 1u);
    }
    pl_lookup_asset(&plan, sm->music_path, 2u);
    pl_lookup_asset(&plan, sm->music_layer, 1u);
    pl_lookup_asset(&plan, sm->props_anm2, 1u);
    pl_lookup_asset(&plan, pl_backdrop_path(sm->backdrop_id), 1u);

    /* Build compact mod pack matching tokens (stage, boss, top entity IDs). */
    pl_add_modhint(&plan, sm->slug);
    if (has_boss) pl_add_modhint(&plan, "boss");
    if (pl_has_u32(plan.rtypes, plan.n_rtypes, PL_RT_SHOP)) pl_add_modhint(&plan, "shop");
    for (uint32_t i = 0; i < plan.n_bosses; ++i) {
        char tok[32];
        snprintf(tok, sizeof tok, "boss_%02u", plan.bosses[i]);
        pl_add_modhint(&plan, tok);
    }
    for (uint32_t i = 0; i < plan.n_ents && plan.n_mod_hints < PL_MAX_MODHINTS; ++i) {
        char tok[32];
        snprintf(tok, sizeof tok, "%03u.%03u", plan.ent_type[i], plan.ent_var[i]);
        pl_add_modhint(&plan, tok);
    }

    /* Serialize compact JSON payload matching #161 Module.isaacFloorHint contract. */
    char stage_key[48];
    snprintf(stage_key, sizeof stage_key, "%u:%u:%s", stage, stype, sm->slug);
    pl_jb j = { json_buf, sizeof json_buf, 0u };
    json_buf[0] = '\0';
    jb_raw(&j, "{\"v\":1,\"gen\":");         jb_u32(&j, g_gen);
    jb_raw(&j, ",\"seed\":");               jb_u32(&j, seed);
    jb_raw(&j, ",\"stage\":");              jb_u32(&j, stage);
    jb_raw(&j, ",\"stageType\":");          jb_u32(&j, stype);
    jb_raw(&j, ",\"stageKey\":");           jb_str(&j, stage_key);
    jb_raw(&j, ",\"isNewRun\":");           jb_raw(&j, is_new_run ? "true" : "false");
    jb_raw(&j, ",\"roomCount\":");          jb_u32(&j, room_count);
    jb_raw(&j, ",\"backdrops\":[");
    for (uint32_t i = 0; i < plan.n_backdrops; ++i) { if (i) jb_ch(&j, ','); jb_u32(&j, plan.backdrops[i]); }
    jb_raw(&j, "],\"bossIds\":[");
    for (uint32_t i = 0; i < plan.n_bosses; ++i) { if (i) jb_ch(&j, ','); jb_u32(&j, plan.bosses[i]); }
    jb_raw(&j, "],\"roomTypes\":[");
    for (uint32_t i = 0; i < plan.n_rtypes; ++i) { if (i) jb_ch(&j, ','); jb_u32(&j, plan.rtypes[i]); }
    jb_raw(&j, "],\"entities\":[");
    for (uint32_t i = 0; i < plan.n_ents; ++i) {
        if (i) jb_ch(&j, ',');
        jb_ch(&j, '['); jb_u32(&j, plan.ent_type[i]); jb_ch(&j, ','); jb_u32(&j, plan.ent_var[i]); jb_ch(&j, ']');
    }
    jb_raw(&j, "],\"windows\":[");
    for (uint32_t i = 0; i < plan.n_wins; ++i) {
        if (i) jb_ch(&j, ',');
        jb_ch(&j, '['); jb_str(&j, plan.wins[i].src); jb_ch(&j, ',');
        jb_u32(&j, plan.wins[i].off); jb_ch(&j, ','); jb_u32(&j, plan.wins[i].len); jb_ch(&j, ']');
    }
    jb_raw(&j, "],\"modHints\":[");
    for (uint32_t i = 0; i < plan.n_mod_hints; ++i) {
        if (i) jb_ch(&j, ',');
        jb_str(&j, plan.mod_hints[i]);
    }
    jb_raw(&j, "]}");

    if (g_hint_cb) g_hint_cb(json_buf);
    else isaac_preload_emit_js(json_buf);
}

int isaac_preload_tick(void) {
    pl_sync_drip_stats();
    if (!pl_enabled()) return 0;

    uint32_t game = isaac_r32(PL_GAME_PTR_VA);
    if (!pl_guest_span_ok(game, PL_GAME_SPAN)) {
        g_in_run = 0;
        return 0;
    }

    uint32_t stage      = isaac_r32(game + PL_OFF_STAGE);
    uint32_t stage_type = isaac_r32(game + PL_OFF_STAGE_TYPE);
    uint32_t room_count = isaac_r32(game + PL_OFF_ROOM_COUNT);
    uint32_t room       = isaac_r32(game + PL_OFF_CUR_ROOM);
    uint32_t rt_state   = isaac_r32(game + PL_OFF_RT_STATE);
    uint32_t seed       = isaac_r32(game + PL_OFF_START_SEED);

    if (!seed || stage < 1u || stage > 13u || stage_type > 15u ||
        room_count == 0u || room_count > PL_MAX_ROOMS ||
        !pl_guest_span_ok(room, PL_ROOM_SPAN)) {
        g_in_run = 0;
        return 0;
    }

    /* Require RoomDescriptor[0] to hold a valid RoomConfig_Room* so we never
     * fire while Level::Init is mid-way through populating m_Rooms. */
    uint32_t desc0 = game + PL_OFF_ROOMS;
    uint32_t cfg0  = isaac_r32(desc0 + PL_ROOMDESC_OVERRIDE);
    if (!cfg0) cfg0 = isaac_r32(desc0 + PL_ROOMDESC_DATA);
    if (!pl_guest_span_ok(cfg0, PL_ROOMCFG_SPAN)) {
        g_in_run = 0;
        return 0;
    }

    int changed = (!g_in_run || seed != g_seed || stage != g_stage ||
                   stage_type != g_stage_type || room_count != g_room_count ||
                   cfg0 != g_first_cfg_va);
    if (changed) {
        int is_new_run = (!g_in_run || g_gen == 0u || seed != g_seed || stage < g_stage) ? 1 : 0;
        ++g_gen;
        g_in_run = 1;
        g_seed = seed;
        g_stage = stage;
        g_stage_type = stage_type;
        g_room_count = room_count;
        g_first_cfg_va = cfg0;
        g_floor_frames = 0u;
        isaac_gl_lazy_on_floor(g_gen);
        pl_emit_floor_hint(game, room, seed, stage, stage_type, room_count, is_new_run);
        pl_sync_drip_stats();
    }

    ++g_floor_frames;
    uint32_t ent_count = isaac_r32(room + PL_ROOM_ENT_COUNT);
    return (rt_state == 0u && g_floor_frames > 2u && ent_count <= PL_COMBAT_ENT_LIMIT) ? 1 : 0;
}
