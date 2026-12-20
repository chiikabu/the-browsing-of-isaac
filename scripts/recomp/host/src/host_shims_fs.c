/* host_shims_fs.c -- in-memory guest filesystem for the wasm port.
 *
 * The game's bootstrap demands a real filesystem in the first seconds of
 * main(): it probes the save-data directory (getenv USERPROFILE), creates it
 * with CreateDirectoryA, scans it with FindFirstFileA, opens options/config
 * with fopen, and later writes logs. There is no host filesystem inside WASM
 * yet, so this module provides a self-consistent RAM FS:
 *
 *   - entries: a flat table of {canonical key, is_dir, bytes}
 *   - keys: '/' separators, lowercase, no leading "./", no trailing '/';
 *     "" is the root. Relative paths resolve against "." (the virtual cwd;
 *     the game runs with its data next to it, so cwd == root).
 *   - the root exists at boot (the game's save dir, resolved to "." by the
 *     USERPROFILE default in host_shims_misc.c, is the root)
 *   - FILE* is a guest 32-byte _iobuf from the guest heap with the host
 *     file-table token in the `file` slot (+0x10).
 *   - FindFirstFileA/Next hand out snapshot handles (0x200+idx).
 *
 * Written files are handed to the optional host store on close. Browser
 * renames replace the destination and remove the source atomically.
 */
#include "isaac_host.h"
#define FS_WIN_SLOTS               32u  /* round 41: max LRU windows per windowed file (desktop) */
#define FS_WIN_SLOTS_LOW_RAM        8u  /* R35: low-RAM / mobile LRU window cap (<= 4 GB) */
#define FS_WIN_SLOTS_ULTRA_LOW_RAM  4u  /* R39: ultra-low-RAM cap (<= 2 GB tablets, ISAAC_LOW_RAM=2) */
#include "shim_decls.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <time.h>

#define ERRNO_CELL_VA     (ISAAC_TEB_VA + 0x800u)

/* Capacity. The instance is a ResourceExtractor dump: 10,725 loose files
 * (208 MB of png/anm2/xml/fnt/stb/wav) + ~600 dirs at the install root, the
 * 485-file resources/ subtree, the packed archives, and the game's own
 * save-dir entries. 512 slots overflowed at boot round 10 (resources/ only);
 * 8192 would overflow the whole tree (round 11). Widest directory is
 * gfx/characters/costumes with 1,675 children (per-scan cap below).
 * Round 95: 65536. A workshop mod is seeded under both mod roots, so a
 * 9,403-file mod ("Auri") alone wants 18,806 slots, and at 16,384 the files
 * sorting last (its whole resources/sfx) were dropped without a word. The
 * slot shrank to fit (the window caches moved out, below), so the table costs
 * about what 16,384 slots did. */
/* Release 35: g_fs / g_fs_hash / g_kid_* grow dynamically from FS_SLOTS_INIT
 * (1,024 slots, ~204 KB) up to FS_SLOTS_MAX (65,536 slots) instead of reserving
 * 13.25 MiB of static .bss upfront on vanilla / light-mod sessions. */
#define FS_SLOTS_INIT 1024u
#define FS_SLOTS_MAX  65536u
#define FS_FILE_RG    64u
#define FS_FIND_RG    8u
/* Round 107: 4096 (was 2048). Fiend Folio's resources/gfx/effects/dogs holds
 * 3,563 files, and a listing stopped at the 2,048th; a listing that still
 * meets the cap now says so in the log instead of ending quietly. */
#define FS_FIND_MAX   4096u
#define FILE_TOKEN(x) ((x) + 0x100u)
#define FIND_TOKEN(x) ((x) + 0x200u)

typedef struct {
    char     key[160];
    uint8_t  is_dir;
    uint8_t  live;            /* slot in use (a file may be empty or lazy: data == NULL) */
    uint8_t  lazy;            /* bytes not loaded yet: src names the host file */
    uint8_t  windowed;        /* round 24e: never loaded whole; reads go to the host file */
    uint8_t *data;            /* file bytes (host heap) */
    uint32_t size, cap;
    char    *src;             /* lazy entries: the seed path the loader reads */
    uint8_t  wc;              /* round 95: a windowed entry's caches, 1 + its g_wc index (0: none) */
    uint8_t  ranged;          /* round 107: a lazy file read in place through the positional
                               * reader at the offsets the guest asks for, never loaded whole */
} fs_entry;

/* A windowed entry's FS_WIN-byte caches of the host file, LRU (round 41).
 * Round 95: beside the table rather than in every slot -- their bookkeeping
 * was 532 of a slot's 696 bytes, for the dozen archives that are windowed. */
typedef struct {
    uint32_t h1, h2, off, size;
} fs_arch_ent;
typedef struct {
    uint8_t *win[FS_WIN_SLOTS];
    uint32_t win_off[FS_WIN_SLOTS], win_len[FS_WIN_SLOTS], win_tick[FS_WIN_SLOTS];
    uint8_t  win_last;        /* the slot used last */
    uint8_t  used;
    /* round 99: the archive's WAV header overlay (<key>.ovl, wav_overlay.py):
     * its entry, block count, the blob's size when attached, each block's data offset */
    uint32_t ovl_slot, ovl_n, ovl_size;
    uint32_t *ovl_at;
    /* Release 32: passive KAGE "ARCH000" entry-table index captured as the
     * engine mounts windowed archives (zero extra I/O) for floor preloading. */
    uint32_t     entry_slot;        /* 1 + g_fs slot index */
    uint32_t     arch_table_off;    /* header entry-table byte offset */
    uint32_t     arch_cov_lo;       /* contiguous bytes captured from table start */
    uint32_t     arch_cov_hi;       /* lowest offset captured back from table end */
    uint16_t     arch_count;        /* header entry count (<= 32768) */
    uint8_t      arch_state;        /* 0=unseen, 1=have header, 2=parsed, 3=ignored */
    uint8_t      arch_prio;         /* DLC override priority (higher wins) */
    uint8_t     *arch_raw;          /* temp assembly buffer if table spans 2 windows */
    fs_arch_ent *arch_ents;         /* parsed & sorted by (h1, h2) */
} fs_wincache;
#define FS_WIN_FILES 64u
static fs_wincache g_wc[FS_WIN_FILES];

static fs_entry *g_fs;
static uint32_t  g_fs_cap;

/* Round 12f / Release 35: key -> slot hash index (open addressing, FNV-1a).
 * Capacity is always 4 * g_fs_cap (power of two) and rehashed when g_fs grows. */
static uint32_t *g_fs_hash;          /* slot index + 1, 0 = empty */
static uint32_t  g_fs_hash_cap;
static uint32_t fs_hash_key(const char *k) {
    uint32_t h = 2166136261u;
    for (; *k; ++k) { h ^= (uint8_t)*k; h *= 16777619u; }
    return h;
}
static void fs_hash_insert(uint32_t slot) {
    const uint32_t M = g_fs_hash_cap - 1u;
    uint32_t h = fs_hash_key(g_fs[slot].key) & M;
    while (g_fs_hash[h]) h = (h + 1u) & M;
    g_fs_hash[h] = slot + 1u;
}
/* Take one live slot out of the open-addressing table (backward-shift delete:
 * the table stays exactly what inserting the remaining entries would give a
 * lookup). Called before the slot's key is cleared. Replaces a full rebuild per
 * delete, which made a boot that deletes thousands of files with a large mod
 * installed take minutes (61k entries x every DeleteFileA/RemoveDirectoryA). */
static void fs_hash_remove(uint32_t slot) {
    if (!g_fs_hash || !g_fs_hash_cap) return;
    const uint32_t M = g_fs_hash_cap - 1u;
    uint32_t i = fs_hash_key(g_fs[slot].key) & M;
    while (g_fs_hash[i] && g_fs_hash[i] != slot + 1u) i = (i + 1u) & M;
    if (!g_fs_hash[i]) return;                       /* not indexed */
    for (uint32_t j = (i + 1u) & M; g_fs_hash[j]; j = (j + 1u) & M) {
        uint32_t home = fs_hash_key(g_fs[g_fs_hash[j] - 1u].key) & M;
        /* move j back into the hole at i unless its home lies cyclically in (i, j] */
        int stays = (i <= j) ? (home > i && home <= j) : (home > i || home <= j);
        if (!stays) { g_fs_hash[i] = g_fs_hash[j]; i = j; }
    }
    g_fs_hash[i] = 0;
}
static uint32_t g_file_used[FS_FILE_RG];       /* guest FILE* or 0 = free */
/* open-file registry: guest FILE* -> token -> file index */
static uint32_t g_file_idx[FS_FILE_RG];
static uint64_t g_file_pos[FS_FILE_RG];
static uint8_t  g_file_r[FS_FILE_RG], g_file_w[FS_FILE_RG], g_file_app[FS_FILE_RG];
static int g_file_push[FS_FILE_RG];            /* EOF or one unsigned byte */
static uint8_t g_file_push_back[FS_FILE_RG];   /* ungetc moved the position back */
static int fs_is_open(const fs_entry *e) {
    for (unsigned i = 0; i < FS_FILE_RG; ++i)
        if (g_file_used[i] && g_file_idx[i] == (uint32_t)(e - g_fs)) return 1;
    return 0;
}
/* Per-open-handle transient read-ahead buffer for ranged packed-mod files:
 * .stb/.anm2/.xml parsers read 2-4 bytes per fread() (2M+ JSPI pread calls
 * for 15 MB on Fiend Folio world entry). A 64 KB buffer allocated on demand
 * and freed on fclose() cuts those crossings by ~1000x with 0 persistent RAM. */
#define FS_RANGED_BUF 65536u
static uint8_t *g_file_rbuf[FS_FILE_RG];
static uint32_t g_file_roff[FS_FILE_RG], g_file_rlen[FS_FILE_RG], g_file_rseq[FS_FILE_RG];
static void fs_file_rbuf_drop(uint32_t fi) {
    if (g_file_rbuf[fi]) { free(g_file_rbuf[fi]); g_file_rbuf[fi] = NULL; }
    g_file_roff[fi] = g_file_rlen[fi] = g_file_rseq[fi] = 0u;
}
/* find snapshots */
static uint32_t g_find_used[FS_FIND_RG];
static uint32_t g_find_dir[FS_FIND_RG];        /* entry index */
static uint32_t g_find_cur[FS_FIND_RG];
static uint32_t g_find_n[FS_FIND_RG];
static uint32_t g_find_ids[FS_FIND_RG][FS_FIND_MAX];

/* ISAAC_FS_TRACE=1 logs every path this layer is asked about and what it
 * answered.  The guest builds an in-memory index of its data directories and
 * then resolves archives against that index, so "Failed to open archive file"
 * says nothing about which probe actually failed -- or whether one happened
 * at all.  Off by default: the boot makes thousands of FS calls. */
static int fs_trace(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("ISAAC_FS_TRACE"); v = (e && *e && *e != '0'); }
    return v;
}

__attribute__((unused))
static uint32_t fs_err_last(void) { return isaac_r32(ISAAC_TEB_VA + 0x34u); }
static void fs_err_set(uint32_t e) { isaac_w32(ISAAC_TEB_VA + 0x34u, e); }

/* ---- key normalisation ------------------------------------------------- */
/* Returns 1 on success, 0 if the path is unusable (empty key is the root). */
static int fs_key(const char *p, char *out, size_t cap) {
    char tmp[256];
    size_t n = 0, i = 0;
    /* strip leading "./" sequences */
    while (p[i] == '.' && p[i + 1] == '/' && p[i + 2]) i += 2;
    /* collapse separators: both / and \ */
    for (; p[i] && n + 1 < sizeof tmp; ++i) {
        char c = p[i];
        if (c == '\\') c = '/';
        if (c == '/') {
            while (p[i + 1] == '/' || p[i + 1] == '\\') ++i;
            if (n && tmp[n - 1] != '/') tmp[n++] = '/';
        } else {
            tmp[n++] = (char)tolower((unsigned char)c);
        }
    }
    /* drop a single trailing "/" */
    while (n > 1 && tmp[n - 1] == '/') --n;
    tmp[n] = 0;
    /* drop "." segments.  The leading-"./" strip above cannot handle "./" on
     * its own (nothing follows it) or a "." in the middle, and the game does
     * probe the bare cwd -- GetFileAttributesA("./") was landing on the key
     * "c:/isaac/." and missing. */
    {
        size_t base = (n && tmp[0] == '/') ? 1u : 0u;   /* keep a leading '/' */
        size_t r = base, w = base;
        while (r < n) {
            size_t seg = r;
            while (seg < n && tmp[seg] != '/') ++seg;
            int dot = (seg - r == 1 && tmp[r] == '.');
            if (!dot) {
                if (w > base) tmp[w++] = '/';
                memmove(tmp + w, tmp + r, seg - r);
                w += seg - r;
            }
            r = (seg < n) ? seg + 1 : n;
        }
        n = w;
        tmp[n] = 0;
    }
    /* resolve relative paths against the virtual cwd (the game's data root).
     * On Windows the save dir "." IS the cwd, so both spellings must land on
     * the same key. */
    char cleaned[256];
    size_t cn = 0;
    int absolute = (tmp[0] == '/');
    if (!absolute && !(n >= 3 && tmp[1] == ':')) {
        static const char cwd[] = "c:/isaac";
        if (n) {
            memcpy(cleaned, cwd, sizeof cwd - 1);
            cn = sizeof cwd - 1;
            cleaned[cn++] = '/';
        } else {
            memcpy(cleaned, cwd, sizeof cwd);
            cn = sizeof cwd - 1;
        }
        if (cn + n >= sizeof cleaned) return 0;
        if (n) { memcpy(cleaned + cn, tmp, n + 1); cn += n; }
    } else {
        memcpy(cleaned, tmp, n + 1);
        cn = n;
    }
    if (cn >= cap) return 0;
    memcpy(out, cleaned, cn + 1);
    return 1;
}

static fs_entry *fs_find(const char *key) {
    if (!g_fs || !g_fs_hash || !g_fs_hash_cap) return NULL;
    const uint32_t M = g_fs_hash_cap - 1u;
    uint32_t h = fs_hash_key(key) & M;
    for (uint32_t n = 0; n < g_fs_hash_cap && g_fs_hash[h]; ++n, h = (h + 1u) & M) {
        fs_entry *e = &g_fs[g_fs_hash[h] - 1u];
        if (e->live && strcmp(e->key, key) == 0) return e;
    }
    return NULL;
}

/* Directory listing index: parent dir slot -> its direct children, as linked
 * lists in increasing slot order (the order the old full scan produced).
 * Built lazily on the first listing after a create or rename (g_fs_gen);
 * deletes only clear `live`, which a listing checks. */
static uint32_t g_fs_gen = 1u;
static uint32_t g_kid_gen;                   /* generation the index was built for */
static uint32_t *g_kid_head, *g_kid_tail, *g_kid_next;   /* slot + 1, 0 = none */
static uint32_t g_kid_cap;

static uint32_t g_fs_next_free;              /* rotating hint for fs_new */
static uint32_t g_fs_high;                   /* round 95: one past the highest slot ever used; scans stop there */

static int fs_ensure_cap(uint32_t need) {
    if (g_fs_cap >= need) return 1;
    uint32_t ncap = g_fs_cap ? g_fs_cap : FS_SLOTS_INIT;
    while (ncap < need && ncap < FS_SLOTS_MAX) ncap <<= 1;
    if (ncap < need) return 0;
    uint32_t nhcap = ncap * 4u;
    uint32_t *nhash = (uint32_t *)calloc(nhcap, sizeof *nhash);
    if (!nhash) return 0;
    fs_entry *nfs = (fs_entry *)realloc(g_fs, (size_t)ncap * sizeof *nfs);
    if (!nfs) { free(nhash); return 0; }
    memset(nfs + g_fs_cap, 0, (size_t)(ncap - g_fs_cap) * sizeof *nfs);
    free(g_fs_hash);
    g_fs = nfs;
    g_fs_cap = ncap;
    g_fs_hash = nhash;
    g_fs_hash_cap = nhcap;
    for (uint32_t i = 0; i < g_fs_high; ++i)
        if (g_fs[i].live) fs_hash_insert(i);
    return 1;
}
uint32_t isaac_fs_slot_cap(void) { return g_fs_cap; }

static fs_entry *fs_new(const char *key, int is_dir) {
    fs_entry *e = fs_find(key);
    if (e) return e;
    if (!g_fs_cap && !fs_ensure_cap(FS_SLOTS_INIT)) return NULL;
    uint32_t slot = 0xFFFFFFFFu;
    for (uint32_t n = 0; n < g_fs_cap; ++n) {
        uint32_t i = (g_fs_next_free + n) % g_fs_cap;
        if (!g_fs[i].live) { slot = i; break; }
    }
    if (slot == 0xFFFFFFFFu) {
        uint32_t old_cap = g_fs_cap;
        if (old_cap >= FS_SLOTS_MAX || !fs_ensure_cap(old_cap * 2u)) return NULL;
        slot = old_cap;
    }
    memset(&g_fs[slot], 0, sizeof g_fs[slot]);
    strncpy(g_fs[slot].key, key, sizeof g_fs[slot].key - 1);
    g_fs[slot].is_dir = (uint8_t)is_dir;
    g_fs[slot].live = 1;
    fs_hash_insert(slot);
    ++g_fs_gen;
    g_fs_next_free = (slot + 1u) % g_fs_cap;
    if (slot + 1u > g_fs_high) g_fs_high = slot + 1u;
    return &g_fs[slot];
}

static void fs_window_drop(fs_entry *e);
static void fs_free_entry(fs_entry *e) {
    if (e->data) free(e->data);
    if (e->src) free(e->src);
    if (e->wc) fs_window_drop(e);
    fs_hash_remove((uint32_t)(e - g_fs));    /* needs the key: before the memset */
    memset(e, 0, sizeof *e);
    /* No g_fs_gen bump: a listing skips slots that are no longer live, and a
     * slot that is reused gets a new key through fs_new, which does bump it. */
}

/* ---- lazy bytes (round 12f) -------------------------------------------- */
/* The boot seeds 10,725 files (208 MB) before main(); reading and copying
 * them all cost ~3 s of a 12 s boot and 208 MB of host heap for files the
 * run never opens. A lazy entry carries its size and its seed path; the
 * bytes are fetched on the first access through the loader below, which
 * the driver supplies (boot_integration.mjs: Module.isaacLazyRead). The
 * selftest installs a C reader instead. */
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
EM_JS(int, isaac_fs_lazy_read_js, (const char *src, uint8_t *dst, uint32_t len), {
    if (typeof Module.isaacLazyRead !== "function") return 0;
    var s = "";
    for (var i = src; HEAPU8[i]; i++) s += String.fromCharCode(HEAPU8[i]);
    return Module.isaacLazyRead(s, dst, len) ? 1 : 0;
});
#else
static int isaac_fs_lazy_read_js(const char *src, uint8_t *dst, uint32_t len) {
    (void)src; (void)dst; (void)len; return 0;
}
#endif
typedef int (*isaac_fs_lazy_reader)(const char *src, uint8_t *dst, uint32_t len);
static isaac_fs_lazy_reader g_lazy_reader = isaac_fs_lazy_read_js;
void isaac_fs_set_lazy_reader(isaac_fs_lazy_reader fn) { g_lazy_reader = fn ? fn : isaac_fs_lazy_read_js; }
static uint32_t g_lazy_loads, g_lazy_failures, g_lazy_windowed;

/* ---- windowed lazy files (round 24e) ----------------------------------
 * The DLC archives (afterbirth.a 145 MB, afterbirthp.a 604 MB,
 * repentance.a 385 MB) cannot be loaded whole: with music.a and videos.a
 * that is 1.5 GB of file bytes in a wasm32 heap that also holds the game.
 * A lazy entry at or above ISAAC_FS_WINDOW_MIN MiB (default 32) is never
 * materialised when the driver offers Module.isaacLazyPread(src, dst, off,
 * len): fread serves it through one FS_WIN-byte window per file, refilled
 * from the host file at the offset the game asks for. The engine reads
 * every archive front to back at mount (its per-entry checksum), so the
 * window turns ~1.5 million 1 KB freads into ~1,500 host reads. */
#define FS_WIN (1u << 20)
/* Round 41: windows per file. Two windows served the mount loop (table +
 * data) but thrashed on a level load: the engine reads a level's resources
 * scattered over a few dozen MB of the archive, alternating between
 * neighbouring windows, and the two-slot cache refetched 827 MB (831
 * windows) for one run start -- 712 MB of afterbirthp.a alone -- as 1 MB
 * XHR bodies that peaked the renderer at 2.4 GB before the GC caught up.
 * 32 slots (32 MB per windowed file, only while touched) hold the working
 * set; a miss evicts the least recently used. The fill/hit census is in
 * isaac_fs_window_stats(). */
static uint32_t g_win_tick, g_win_fills, g_win_hits;
#ifdef __EMSCRIPTEN__
EM_JS(int, isaac_fs_lazy_pread_avail, (void), {
    return (typeof Module.isaacLazyPread === "function") ? 1 : 0;
});
EM_JS(int, isaac_fs_lazy_pread_js, (const char *src, uint8_t *dst, uint32_t off, uint32_t len), {
    if (typeof Module.isaacLazyPread !== "function") return -1;
    var s = "";
    for (var i = src; HEAPU8[i]; i++) s += String.fromCharCode(HEAPU8[i]);
    var n = Module.isaacLazyPread(s, dst, off, len);
    /* Round 56: a promise suspends the wasm stack (this is a JSPI import,
     * build_boot.py JSPI_IMPORTS) until the page's reader Worker has put the
     * bytes in place; a number is the answer at once. */
    return (typeof n === "number" || (n && typeof n.then === "function")) ? n : -1;
});
#else
static int isaac_fs_lazy_pread_avail(void) { return 0; }
static int isaac_fs_lazy_pread_js(const char *src, uint8_t *dst, uint32_t off, uint32_t len) {
    (void)src; (void)dst; (void)off; (void)len; return -1;
}
#endif
static uint32_t g_window_min_override;            /* selftest: bytes, 0 = env/default */
void isaac_fs_set_window_min(uint32_t bytes) { g_window_min_override = bytes; }
static uint32_t g_win_slots_override;             /* selftest: slots, 0 = env/default */
void isaac_fs_set_win_slots(uint32_t slots) {
    if (slots > FS_WIN_SLOTS) slots = FS_WIN_SLOTS;
    g_win_slots_override = slots;
}
uint32_t isaac_fs_resolve_win_slots(const char *slots_env, const char *low_ram_env) {
    if (slots_env && *slots_env) {
        unsigned long n = strtoul(slots_env, NULL, 10);
        if (n < 1ul) n = 1ul;
        if (n > FS_WIN_SLOTS) n = FS_WIN_SLOTS;
        return (uint32_t)n;
    }
    unsigned long lr = (low_ram_env && *low_ram_env) ? strtoul(low_ram_env, NULL, 10) : 0ul;
    if (lr >= 2ul) return FS_WIN_SLOTS_ULTRA_LOW_RAM;
    if (lr >= 1ul) return FS_WIN_SLOTS_LOW_RAM;
    return FS_WIN_SLOTS;
}
uint32_t isaac_fs_win_slots(void) {
    if (g_win_slots_override) return g_win_slots_override;
    static uint32_t v;
    if (!v) v = isaac_fs_resolve_win_slots(getenv("ISAAC_FS_WIN_SLOTS"), getenv("ISAAC_LOW_RAM"));
    return v;
}
static uint32_t fs_window_min(void) {
    static uint32_t v;
    if (g_window_min_override) return g_window_min_override;
    if (!v) {
        const char *s = getenv("ISAAC_FS_WINDOW_MIN");
        unsigned long mib = (s && *s) ? strtoul(s, NULL, 10) : 32ul;
        v = mib ? (uint32_t)(mib << 20) : 0xFFFFFFFFu;   /* 0 = never window */
    }
    return v;
}
/* A C positional reader (the selftest installs one; the drivers answer
 * through Module.isaacLazyPread instead). */
typedef int (*isaac_fs_lazy_preader)(const char *src, uint8_t *dst, uint32_t off, uint32_t len);
static isaac_fs_lazy_preader g_lazy_preader;
void isaac_fs_set_lazy_preader(isaac_fs_lazy_preader fn) { g_lazy_preader = fn; }

/* Round 31: saves persist. A file the guest opened for writing is handed to
 * the host when it is closed, and a deleted one is announced: the node
 * driver writes it under ISAAC_SAVE_DIR, the browser page into IndexedDB,
 * and both seed it back at the next boot (the persistentgamedata*.dat the
 * game writes on every game over live under Documents/My Games/...). The C
 * hooks are the selftest's; the JS ones are Module.isaacPersist(key, src,
 * dataPtr, len) and Module.isaacUnlink(key, src); `src` is the seed path the
 * file was registered with (verbatim case), "" for a file the game created. */
typedef int (*isaac_fs_persist_fn)(const char *key, const char *src, const uint8_t *data, uint32_t len);
typedef int (*isaac_fs_unlink_fn)(const char *key, const char *src);
static isaac_fs_persist_fn g_persist_hook;
static isaac_fs_unlink_fn g_unlink_hook;
static uint32_t g_persisted, g_unlinked;
void isaac_fs_set_persist_hooks(isaac_fs_persist_fn p, isaac_fs_unlink_fn u) { g_persist_hook = p; g_unlink_hook = u; }
uint32_t isaac_fs_persisted(void) { return g_persisted; }
uint32_t isaac_fs_unlinked(void) { return g_unlinked; }
#ifdef __EMSCRIPTEN__
EM_JS(int, isaac_fs_persist_js, (const char *key, const char *src, const uint8_t *data, uint32_t len), {
    var k = "", s = "";
    for (var i = key; HEAPU8[i]; i++) k += String.fromCharCode(HEAPU8[i]);
    for (var j = src; HEAPU8[j]; j++) s += String.fromCharCode(HEAPU8[j]);
    var result;
    if (typeof Module.isaacPersist === "function") result = Module.isaacPersist(k, s, data, len);
    else if (typeof window !== "undefined" && typeof window.isaacPersist === "function")
        result = window.isaacPersist(k, HEAPU8.slice(data, data + len));
    if (result === false) return 0;
    if (result !== 0) return 1;
    return typeof location !== "undefined" && new URLSearchParams(location.search).get("persist") === "0" ? -1 : 0;
});
EM_JS(int, isaac_fs_persist_rename_js, (const char *src, const char *dst, const uint8_t *ptr, uint32_t len), {
    var host = typeof window !== "undefined" && typeof window.isaacPersistRename === "function" ? window : Module;
    if (typeof host.isaacPersistRename !== "function") return -1;
    var a = "", b = "";
    for (var i = src; HEAPU8[i]; i++) a += String.fromCharCode(HEAPU8[i]);
    for (var j = dst; HEAPU8[j]; j++) b += String.fromCharCode(HEAPU8[j]);
    var result = host.isaacPersistRename(a, b, HEAPU8.slice(ptr, ptr + len));
    if (result !== false && result !== 0) return 1;
    return typeof location !== "undefined" && new URLSearchParams(location.search).get("persist") === "0" ? -1 : 0;
});
EM_JS(int, isaac_fs_unlink_js, (const char *key, const char *src), {
    var k = "", s = "";
    for (var i = key; HEAPU8[i]; i++) k += String.fromCharCode(HEAPU8[i]);
    for (var j = src; HEAPU8[j]; j++) s += String.fromCharCode(HEAPU8[j]);
    var result;
    if (typeof Module.isaacUnlink === "function") result = Module.isaacUnlink(k, s);
    else if (typeof window !== "undefined" && typeof window.isaacPersistDelete === "function")
        result = window.isaacPersistDelete(k);
    else return -1;
    if (result !== false && result !== 0) return 1;
    return typeof location !== "undefined" && new URLSearchParams(location.search).get("persist") === "0" ? -1 : 0;
});
#else
static int isaac_fs_persist_js(const char *key, const char *src, const uint8_t *data, uint32_t len) {
    (void)key; (void)src; (void)data; (void)len; return -1;
}
static int isaac_fs_persist_rename_js(const char *src, const char *dst, const uint8_t *ptr, uint32_t len) {
    (void)src; (void)dst; (void)ptr; (void)len; return -1;
}
static int isaac_fs_unlink_js(const char *key, const char *src) { (void)key; (void)src; return -1; }
#endif
/* A missing store is valid (RAM-only run). A configured store may reject
 * the operation. The web hooks also return zero when persistence is disabled. */
static int fs_store(const fs_entry *e) {
    static const uint8_t empty[1] = { 0 };
    if (e->size && !e->data) return 0;
    const char *src = e->src ? e->src : "";
    const uint8_t *data = e->data ? e->data : empty;
    int r = g_persist_hook ? g_persist_hook(e->key, src, data, e->size)
                           : isaac_fs_persist_js(e->key, src, data, e->size);
    if (r > 0) ++g_persisted;
    return g_persist_hook ? r > 0 : r != 0;
}
static void fs_persist(fs_entry *e) {
    if (!e || e->is_dir || e->windowed) return;
    if (!e->lazy && !e->ranged) fs_store(e);
}
static int fs_unpersist(const fs_entry *e) {
    if (!e || e->is_dir || e->windowed) return 1;
    const char *src = e->src ? e->src : "";
    int r = g_unlink_hook ? g_unlink_hook(e->key, src) : isaac_fs_unlink_js(e->key, src);
    if (r > 0) ++g_unlinked;
    return g_unlink_hook ? r > 0 : r != 0;
}
static int fs_persist_rename(const fs_entry *e, const fs_entry *moved, const fs_entry *previous) {
    if (moved->size && !moved->data) return 0;
    if (!g_persist_hook && !g_unlink_hook) {
        int r = isaac_fs_persist_rename_js(e->key, moved->key, moved->data, moved->size);
        if (!r) return 0;
        if (r > 0) {
            ++g_persisted;
            ++g_unlinked;
            return 1;
        }
    }
    /* C hooks and older hosts have no atomic rename. Preserve their
     * destination-first protocol and compensate a rejected unlink. */
    if (!fs_store(moved)) return 0;
    int removed = fs_unpersist(e);
    if (!removed) {
        int restored = previous ? fs_store(previous) : fs_unpersist(moved);
        if (!restored) isaac_log("[isaac][fs] could not roll back store for '%s'", moved->key);
    }
    return removed;
}
static int fs_pread_avail(void) { return g_lazy_preader ? 1 : isaac_fs_lazy_pread_avail(); }
static int fs_pread(const char *src, uint8_t *dst, uint32_t off, uint32_t len) {
    return g_lazy_preader ? g_lazy_preader(src, dst, off, len) : isaac_fs_lazy_pread_js(src, dst, off, len);
}
/* Copy [pos, pos+want) of a windowed entry into dst; returns the bytes copied.
 * The mount loop alternates between the entry table at the END of an archive
 * and each entry's data near its start (one window thrashed: 4.7 GB of host
 * reads for 1.5 GB of archives); a level load walks a few dozen MB of
 * scattered resources (two windows thrashed: 827 MB for one run start). The
 * slots are an LRU set; the window used last is tried first. */
/* ---- round 99: WAV header overlays ------------------------------------------
 * With round 98's lazy samples the game parses each WAV's header at boot and
 * reads its PCM when it is first played. The header parse reads the archive
 * entry's first 1 KB blocks, and each of those made the page fetch and decode
 * the whole 1 MiB window around it: 150 of the boot's 182 windows of the two
 * sound archives were touched for headers alone. <archive>.ovl
 * (wav_overlay.py) holds exactly those blocks, raw; a read lying inside one is
 * answered from it -- while lazy samples are on and no fill is running, so
 * the PCM a sound plays still comes through the windows. */
static uint32_t g_ovl_hits, g_ovl_attached;
static uint64_t g_ovl_bytes;
int isaac_fs_overlay_allowed(void) {
    return isaac_snd_lazy_enabled() && !isaac_snd_fill_target();
}
void isaac_fs_overlay_stats(uint32_t *attached, uint32_t *hits, uint64_t *bytes) {
    if (attached) *attached = g_ovl_attached;
    if (hits) *hits = g_ovl_hits;
    if (bytes) *bytes = g_ovl_bytes;
}
static uint32_t fs_u32le(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static fs_entry *fs_overlay_entry(const fs_wincache *w) {
    if (!w->ovl_slot || !g_fs || w->ovl_slot > g_fs_cap) return NULL;
    fs_entry *o = &g_fs[w->ovl_slot - 1u];
    return (o->live && o->data && o->size == w->ovl_size) ? o : NULL;   /* replaced or deleted: gone */
}
/* An overlay blob's block table, checked against the archive's size: each
 * block's data offset in the blob into offs (n entries), its bytes into *data.
 * 0 if the blob is not a well-formed overlay for an archive of `archive` bytes. */
static int fs_overlay_parse(const uint8_t *b, uint32_t sz, uint32_t archive, uint32_t *n_out, uint32_t **offs_out, uint32_t *data) {
    if (!b || sz < 12u || memcmp(b, "IOVL", 4) || fs_u32le(b + 4) != 1u) return 0;
    uint32_t n = fs_u32le(b + 8);
    if (n > (sz - 12u) / 8u) return 0;
    uint32_t at = 12u + 8u * n, prev_end = 0;
    uint32_t *offs = (uint32_t *)malloc((size_t)(n ? n : 1u) * sizeof *offs);
    if (!offs) return 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t off = fs_u32le(b + 12u + 8u * i), len = fs_u32le(b + 16u + 8u * i);
        if (!len || off < prev_end || off > archive || len > archive - off || len > sz - at) { free(offs); return 0; }
        offs[i] = at;
        at += len;
        prev_end = off + len;
    }
    *n_out = n; *offs_out = offs; *data = at - 12u - 8u * n;
    return 1;
}
/* look for <key>.ovl beside a windowed entry (seeded whole); 1 if one is attached */
static int fs_overlay_attach(fs_entry *e, fs_wincache *w) {
    char k2[300];
    if (snprintf(k2, sizeof k2, "%s.ovl", e->key) >= (int)sizeof k2) return 0;
    fs_entry *o = fs_find(k2);
    if (!o || o->is_dir || o->lazy) return 0;
    uint32_t n = 0, bytes = 0, *offs = NULL;
    if (!fs_overlay_parse(o->data, o->size, e->size, &n, &offs, &bytes)) {
        isaac_log("[isaac][fs] %s is not a well-formed header overlay; '%s' is read through its windows only", k2, e->key);
        return 0;
    }
    w->ovl_slot = (uint32_t)(o - g_fs) + 1u; w->ovl_n = n; w->ovl_size = o->size; w->ovl_at = offs;
    ++g_ovl_attached;
    isaac_log("[isaac][fs] '%s': %u WAV header blocks (%u KB) answered without a window (%s)", e->key, n, bytes >> 10, k2);
    return 1;
}
/* [p, p + n) inside one overlay block: copied, n returned; else 0 */
static uint32_t fs_overlay_read(fs_wincache *w, uint64_t p, uint32_t n, uint8_t *dst) {
    if (!w->ovl_n || !n || p > 0xFFFFFFFFull || !isaac_fs_overlay_allowed()) return 0;
    fs_entry *o = fs_overlay_entry(w);
    if (!o) return 0;
    const uint8_t *b = o->data;
    uint32_t lo = 0, hi = w->ovl_n;                     /* the last block starting at or before p */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (fs_u32le(b + 12u + 8u * mid) <= (uint32_t)p) lo = mid + 1u; else hi = mid;
    }
    if (!lo) return 0;
    uint32_t i = lo - 1u, off = fs_u32le(b + 12u + 8u * i), len = fs_u32le(b + 16u + 8u * i);
    if ((uint64_t)p + n > (uint64_t)off + len) return 0;
    memcpy(dst, b + w->ovl_at[i] + ((uint32_t)p - off), n);
    ++g_ovl_hits; g_ovl_bytes += n;
    return n;
}

/* ---- Release 32: passive KAGE "ARCH000" archive entry-table indexing ------ */
static uint8_t fs_arch_priority(const char *key) {
    if (!key) return 10u;
    if (strstr(key, "repentance.a") || strstr(key, "resources-dlc3/")) return 50u;
    if (strstr(key, "afterbirthp.a")) return 40u;
    if (strstr(key, "afterbirth.a")) return 30u;
    return 20u;
}
static int fs_arch_ent_cmp(const void *pa, const void *pb) {
    const fs_arch_ent *a = (const fs_arch_ent *)pa;
    const fs_arch_ent *b = (const fs_arch_ent *)pb;
    if (a->h1 != b->h1) return (a->h1 < b->h1) ? -1 : 1;
    if (a->h2 != b->h2) return (a->h2 < b->h2) ? -1 : 1;
    return 0;
}
static void fs_arch_parse_table(fs_wincache *w, const uint8_t *raw) {
    uint32_t n = w->arch_count;
    fs_arch_ent *ents = (fs_arch_ent *)malloc((size_t)n * sizeof *ents);
    if (!ents) {
        free(w->arch_raw); w->arch_raw = NULL;
        w->arch_state = 3u;
        return;
    }
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *rec = raw + (size_t)i * 20u;
        ents[i].h1   = fs_u32le(rec + 0u);
        ents[i].h2   = fs_u32le(rec + 4u);
        ents[i].off  = fs_u32le(rec + 8u);
        ents[i].size = fs_u32le(rec + 12u);
    }
    qsort(ents, n, sizeof *ents, fs_arch_ent_cmp);
    w->arch_ents = ents;
    free(w->arch_raw); w->arch_raw = NULL;
    w->arch_state = 2u;
}
static void fs_arch_feed_window(fs_wincache *w, uint32_t win_off, uint32_t win_len, const uint8_t *buf) {
    if (w->arch_state != 1u || !win_len || !buf) return;
    uint64_t t_start = (uint64_t)w->arch_table_off;
    uint64_t t_bytes = (uint64_t)w->arch_count * 20u;
    uint64_t t_end   = t_start + t_bytes;
    uint64_t w_start = (uint64_t)win_off;
    uint64_t w_end   = w_start + (uint64_t)win_len;
    uint64_t ov_lo   = w_start > t_start ? w_start : t_start;
    uint64_t ov_hi   = w_end < t_end ? w_end : t_end;
    if (ov_lo >= ov_hi) return;
    if (ov_lo == t_start && ov_hi == t_end) {
        fs_arch_parse_table(w, buf + (uint32_t)(ov_lo - w_start));
        return;
    }
    if (!w->arch_raw) {
        w->arch_raw = (uint8_t *)malloc((size_t)t_bytes);
        if (!w->arch_raw) { w->arch_state = 3u; return; }
    }
    uint32_t rel_lo = (uint32_t)(ov_lo - t_start);
    uint32_t rel_hi = (uint32_t)(ov_hi - t_start);
    memcpy(w->arch_raw + rel_lo, buf + (uint32_t)(ov_lo - w_start), (size_t)(rel_hi - rel_lo));
    if (rel_lo <= w->arch_cov_lo && rel_hi > w->arch_cov_lo) w->arch_cov_lo = rel_hi;
    if (rel_hi >= w->arch_cov_hi && rel_lo < w->arch_cov_hi) w->arch_cov_hi = rel_lo;
    if (w->arch_cov_lo >= w->arch_cov_hi) fs_arch_parse_table(w, w->arch_raw);
}
static void fs_arch_observe(const fs_entry *e, fs_wincache *w, uint32_t win_off, uint32_t win_len, const uint8_t *buf) {
    if (w->arch_state >= 2u || !buf) return;
    if (w->arch_state == 0u && win_off == 0u && win_len >= 14u) {
        if (memcmp(buf, "ARCH000", 7) != 0) { w->arch_state = 3u; return; }
        uint32_t toff = fs_u32le(buf + 8u);
        uint16_t cnt  = (uint16_t)((uint16_t)buf[12] | ((uint16_t)buf[13] << 8));
        if (!cnt || cnt > 32768u || (uint64_t)toff + (uint64_t)cnt * 20u > (uint64_t)e->size) {
            w->arch_state = 3u;
            return;
        }
        w->arch_table_off = toff;
        w->arch_count = cnt;
        w->arch_cov_lo = 0u;
        w->arch_cov_hi = (uint32_t)cnt * 20u;
        w->arch_state = 1u;
        for (unsigned j = 0; j < FS_WIN_SLOTS && w->arch_state == 1u; ++j) {
            if (w->win[j] && w->win_len[j])
                fs_arch_feed_window(w, w->win_off[j], w->win_len[j], w->win[j]);
        }
        return;
    }
    if (w->arch_state == 1u) fs_arch_feed_window(w, win_off, win_len, buf);
}
static uint8_t fs_arch_fold_byte(uint8_t c) {
    if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + 32u);
    if (c == '\\') c = '/';
    return c;
}
static void fs_arch_hash_path(const char *rel_path, uint32_t *h1_out, uint32_t *h2_out) {
    const char *p = rel_path;
    while (*p) {
        if (p[0] == '.' && (p[1] == '/' || p[1] == '\\')) { p += 2; continue; }
        if (p[0] == '/' || p[0] == '\\') { ++p; continue; }
        break;
    }
    static const char pfx[] = "resources/";
    int has_pfx = 1;
    for (unsigned i = 0; i < 10u; ++i) {
        if (!p[i] || fs_arch_fold_byte((uint8_t)p[i]) != (uint8_t)pfx[i]) { has_pfx = 0; break; }
    }
    uint32_t h1 = 0x1505u;
    uint32_t h2 = 0x5bb2220eu;
    if (!has_pfx) {
        for (unsigned i = 0; i < 10u; ++i) {
            uint8_t c = (uint8_t)pfx[i];
            h1 = h1 * 33u + c;
            h2 = (h2 ^ c) * 0x01000193u;
        }
    }
    for (; *p; ++p) {
        uint8_t c = fs_arch_fold_byte((uint8_t)*p);
        h1 = h1 * 33u + c;
        h2 = (h2 ^ c) * 0x01000193u;
    }
    *h1_out = h1;
    *h2_out = h2;
}
int isaac_fs_archive_lookup(const char *rel_path, const char **src_out,
                            uint32_t *off_out, uint32_t *size_out) {
    if (!rel_path || !*rel_path) return 0;
    uint32_t h1 = 0u, h2 = 0u;
    fs_arch_hash_path(rel_path, &h1, &h2);
    const char *best_src = NULL;
    uint32_t best_off = 0u, best_size = 0u;
    uint8_t best_prio = 0u;
    for (unsigned i = 0; i < FS_WIN_FILES; ++i) {
        const fs_wincache *w = &g_wc[i];
        if (!w->used || w->arch_state != 2u || !w->entry_slot || !g_fs || w->entry_slot > g_fs_cap || !w->arch_ents || !w->arch_count)
            continue;
        if (best_src && w->arch_prio <= best_prio) continue;
        const fs_entry *e = &g_fs[w->entry_slot - 1u];
        if (!e->live || !e->windowed || e->wc != i + 1u) continue;
        uint32_t lo = 0u, hi = w->arch_count;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2u;
            const fs_arch_ent *m = &w->arch_ents[mid];
            if (m->h1 < h1 || (m->h1 == h1 && m->h2 < h2)) lo = mid + 1u;
            else hi = mid;
        }
        if (lo < w->arch_count && w->arch_ents[lo].h1 == h1 && w->arch_ents[lo].h2 == h2) {
            best_src = e->src ? e->src : e->key;
            best_off = w->arch_ents[lo].off;
            best_size = w->arch_ents[lo].size;
            best_prio = w->arch_prio;
        }
    }
    if (!best_src) return 0;
    if (src_out) *src_out = best_src;
    if (off_out) *off_out = best_off;
    if (size_out) *size_out = best_size;
    return 1;
}
uint32_t isaac_fs_archive_file_size(const char *src) {
    if (!src) return 0u;
    for (unsigned i = 0; i < FS_WIN_FILES; ++i) {
        const fs_wincache *w = &g_wc[i];
        if (!w->used || !w->entry_slot || !g_fs || w->entry_slot > g_fs_cap) continue;
        const fs_entry *e = &g_fs[w->entry_slot - 1u];
        if (!e->live || !e->windowed || e->wc != i + 1u) continue;
        const char *s = e->src ? e->src : e->key;
        if (s == src || strcmp(s, src) == 0) return e->size;
    }
    return 0u;
}
int isaac_fs_window_resident(const char *src, uint32_t win_off) {
    if (!src) return 0;
    for (unsigned i = 0; i < FS_WIN_FILES; ++i) {
        const fs_wincache *w = &g_wc[i];
        if (!w->used || !w->entry_slot || !g_fs || w->entry_slot > g_fs_cap) continue;
        const fs_entry *e = &g_fs[w->entry_slot - 1u];
        if (!e->live || !e->windowed || e->wc != i + 1u) continue;
        const char *s = e->src ? e->src : e->key;
        if (s != src && strcmp(s, src) != 0) continue;
        for (unsigned k = 0; k < FS_WIN_SLOTS; ++k) {
            if (w->win[k] && w->win_len[k] && w->win_off[k] == win_off) return 1;
        }
        return 0;
    }
    return 0;
}

static uint32_t fs_window_read(fs_entry *e, uint64_t pos, uint32_t want, uint8_t *dst) {
    uint32_t done = 0;
    if (!e->wc) return 0;
    {   /* ISAAC_FS_READS=1: every read of a windowed file, and whether a sound fill made it */
        static int on = -1;
        if (on < 0) { const char *v = getenv("ISAAC_FS_READS"); on = (v && *v == '1') ? 1 : 0; }
        if (on) isaac_log("[isaac][fs] read %s %llu %u%s", e->src ? e->src : e->key, (unsigned long long)pos, want,
                          isaac_snd_fill_target() ? " fill" : "");
    }
    fs_wincache *w = &g_wc[e->wc - 1u];
    const unsigned nslots = isaac_fs_win_slots();
    while (done < want) {
        uint64_t p = pos + done;
        unsigned k, hit = nslots;
        if (p >= e->size) break;
        k = w->win_last;
        if (k < nslots && w->win[k] && p >= w->win_off[k] && p < (uint64_t)w->win_off[k] + w->win_len[k]) hit = k;
        else for (k = 0; k < nslots; ++k)
            if (w->win[k] && p >= w->win_off[k] && p < (uint64_t)w->win_off[k] + w->win_len[k]) { hit = k; break; }
        if (hit == nslots) {
            uint32_t got = fs_overlay_read(w, p, want - done, dst + done);
            if (got) { done += got; continue; }               /* round 99: a WAV header block, no window */
            uint64_t start = p & ~(uint64_t)(FS_WIN - 1u);
            uint32_t len = (uint32_t)((e->size - start) < FS_WIN ? (e->size - start) : FS_WIN);
            int n;
            unsigned oldest = 0;
            for (k = 0; k < nslots; ++k) {          /* an empty slot, else the least recently used */
                if (!w->win[k]) { oldest = k; break; }
                if (w->win_tick[k] < w->win_tick[oldest]) oldest = k;
            }
            k = oldest;
            if (!w->win[k]) w->win[k] = (uint8_t *)malloc(FS_WIN);
            if (!w->win[k]) break;
            n = fs_pread(e->src ? e->src : e->key, w->win[k], (uint32_t)start, len);
            ++g_win_fills;
            if (n <= 0) {
                isaac_log("[isaac][fs] windowed read of '%s' at %llu (%u bytes) FAILED (%d)",
                          e->src ? e->src : e->key, (unsigned long long)start, len, n);
                w->win_len[k] = 0;
                break;
            }
            w->win_off[k] = (uint32_t)start; w->win_len[k] = (uint32_t)n;
            fs_arch_observe(e, w, w->win_off[k], w->win_len[k], w->win[k]);
            if (p >= (uint64_t)w->win_off[k] + w->win_len[k]) break;
            hit = k;
        } else ++g_win_hits;
        w->win_tick[hit] = ++g_win_tick;
        w->win_last = (uint8_t)hit;
        {
            uint32_t o = (uint32_t)(p - w->win_off[hit]);
            uint32_t chunk = w->win_len[hit] - o;
            if (chunk > want - done) chunk = want - done;
            memcpy(dst + done, w->win[hit] + o, chunk);
            done += chunk;
        }
    }
    return done;
}
static void fs_window_drop(fs_entry *e) {
    if (e->wc) {
        fs_wincache *w = &g_wc[e->wc - 1u];
        for (unsigned k = 0; k < FS_WIN_SLOTS; ++k) if (w->win[k]) free(w->win[k]);
        free(w->ovl_at);
        free(w->arch_raw);
        free(w->arch_ents);
        memset(w, 0, sizeof *w);              /* and free for the next windowed entry */
        e->wc = 0;
    }
    e->windowed = 0;
}
uint32_t isaac_fs_lazy_windowed(void) { return g_lazy_windowed; }
/* the window census: host reads (fills) and reads served from a resident window */
void isaac_fs_window_stats(uint32_t *fills, uint32_t *hits) { *fills = g_win_fills; *hits = g_win_hits; }

/* ---- ranged lazy files (round 107) ------------------------------------
 * A large mod (Fiend Folio: 20,814 files, 667 MB) is served by the page from
 * content-addressed packs. Loaded whole on first open, as a lazy entry is, its
 * 1,519 WAVs cost 297 MB of host heap and a download of every sound at each
 * boot, because the lazy samples' header pass opens every WAV (round 98) and
 * reads only 8-16-byte pieces up to the `data` chunk header. A ranged entry is
 * never loaded: every read goes to the positional reader (a JSPI import, as
 * for the windowed archives) at the offset and length the guest asked for,
 * straight into the guest's buffer, and nothing of the file stays here. The
 * page answers from what it holds (the WAV header blob, a pack it has) at once
 * and from a pack it has to fetch by suspending the read.
 *
 * Which files are ranged is the page's to say: isaac_fs_seed_lazy_ranged()
 * marks one at registration, and Module.isaacLazyRanged(src) is asked at a
 * lazy file's first open (so the page needs no export of its own). A ranged
 * file opened for writing becomes an ordinary one ("w" starts it empty, "a"
 * copies it in first); host code that wants a file's bytes whole
 * (isaac_fs_peek) is told there are none. */
static uint32_t g_ranged_opened, g_ranged_reads, g_ranged_failures, g_ranged_copied;
static uint64_t g_ranged_bytes;
#ifdef __EMSCRIPTEN__
EM_JS(int, isaac_fs_lazy_ranged_js, (const char *src), {
    if (typeof Module.isaacLazyRanged !== "function") return 0;
    var s = "";
    for (var i = src; HEAPU8[i]; i++) s += String.fromCharCode(HEAPU8[i]);
    return Module.isaacLazyRanged(s) ? 1 : 0;
});
#else
static int isaac_fs_lazy_ranged_js(const char *src) { (void)src; return 0; }
#endif
typedef int (*isaac_fs_ranged_test)(const char *src);
static isaac_fs_ranged_test g_ranged_test;
/* the selftest's stand-in for Module.isaacLazyRanged */
void isaac_fs_set_ranged_test(isaac_fs_ranged_test fn) { g_ranged_test = fn; }
static int fs_ranged_wanted(const char *src) {
    return g_ranged_test ? g_ranged_test(src) : isaac_fs_lazy_ranged_js(src);
}
void isaac_fs_ranged_stats(uint32_t *opened, uint32_t *reads, uint64_t *bytes, uint32_t *failures, uint32_t *copied) {
    if (opened) *opened = g_ranged_opened;
    if (reads) *reads = g_ranged_reads;
    if (bytes) *bytes = g_ranged_bytes;
    if (failures) *failures = g_ranged_failures;
    if (copied) *copied = g_ranged_copied;
}
/* [pos, pos + want) of a ranged entry into dst (clamped to the file); the bytes read */
static uint32_t fs_ranged_read(fs_entry *e, uint64_t pos, uint32_t want, uint8_t *dst) {
    if (!want || pos >= e->size) return 0;
    if (pos + want > e->size) want = (uint32_t)(e->size - pos);
    int n = fs_pread(e->src ? e->src : e->key, dst, (uint32_t)pos, want);
    if (n <= 0) {
        ++g_ranged_failures;
        isaac_log("[isaac][fs] ranged read of '%s' at %llu (%u bytes) FAILED (%d)",
                  e->src ? e->src : e->key, (unsigned long long)pos, want, n);
        return 0;
    }
    if ((uint32_t)n > want) n = (int)want;
    ++g_ranged_reads; g_ranged_bytes += (uint32_t)n;
    return (uint32_t)n;
}
static int fs_key_is_wav(const char *key) {
    size_t n = strlen(key);
    return n >= 4u && memcmp(key + n - 4u, ".wav", 4u) == 0;
}
/* Buffered read for an open read-only ranged handle `fi`. Skips .wav entries
 * (so boot WAV header probes never read past mod.heads and trigger WAV pack
 * loads) and lets the first 2 reads per open pass through directly (preserving
 * 1-2 read probes verbatim). Subsequent small reads fill a transient 64 KB
 * buffer freed on fclose(). */
static uint32_t fs_ranged_read_fd(uint32_t fi, fs_entry *e, uint64_t pos, uint32_t want, uint8_t *dst) {
    if (!want || pos >= e->size) return 0;
    if (pos + want > e->size) want = (uint32_t)(e->size - pos);
    if (g_file_rbuf[fi] && pos >= g_file_roff[fi] && pos + want <= (uint64_t)g_file_roff[fi] + g_file_rlen[fi]) {
        memcpy(dst, g_file_rbuf[fi] + (uint32_t)(pos - g_file_roff[fi]), want);
        return want;
    }
    if (want >= FS_RANGED_BUF || fs_key_is_wav(e->key))
        return fs_ranged_read(e, pos, want, dst);
    if (g_file_rseq[fi] < 2u) {
        ++g_file_rseq[fi];
        return fs_ranged_read(e, pos, want, dst);
    }
    uint32_t done = 0;
    while (done < want) {
        uint64_t p = pos + done;
        if (p >= e->size) break;
        if (g_file_rbuf[fi] && p >= g_file_roff[fi] && p < (uint64_t)g_file_roff[fi] + g_file_rlen[fi]) {
            uint32_t o = (uint32_t)(p - g_file_roff[fi]);
            uint32_t chunk = g_file_rlen[fi] - o;
            if (chunk > want - done) chunk = want - done;
            memcpy(dst + done, g_file_rbuf[fi] + o, chunk);
            done += chunk;
            continue;
        }
        if (!g_file_rbuf[fi]) g_file_rbuf[fi] = (uint8_t *)malloc(FS_RANGED_BUF);
        if (!g_file_rbuf[fi]) return done + fs_ranged_read(e, p, want - done, dst + done);
        uint32_t fill = (uint32_t)((e->size - p) < FS_RANGED_BUF ? (e->size - p) : FS_RANGED_BUF);
        uint32_t got = fs_ranged_read(e, p, fill, g_file_rbuf[fi]);
        g_file_roff[fi] = (uint32_t)p;
        g_file_rlen[fi] = got;
        if (!got) break;
    }
    return done;
}
/* a ranged entry's bytes, read whole into the host heap: it becomes an ordinary file */
static int fs_ranged_copy_in(fs_entry *e) {
    if (!e->ranged) return 1;
    uint8_t *buf = NULL;
    if (e->size) {
        buf = (uint8_t *)malloc(e->size);
        if (!buf) return 0;
        if (fs_ranged_read(e, 0, e->size, buf) != e->size) { free(buf); return 0; }
    }
    if (e->data) free(e->data);
    e->data = buf; e->cap = e->size; e->ranged = 0;
    ++g_ranged_copied;
    return 1;
}

/* Round 26: the engine verifies every archive entry at mount (a checksum
 * over the whole payload, 1.5 GB with the DLC set). The archives are
 * verified offline, so the lifted mount skips that pass (lift_patches.py
 * BLOCK_PATCHES 0x00a17cee) unless ISAAC_ARCHIVE_VERIFY=1. Called once per
 * entry, so the answer is cached. */
int isaac_archive_verify_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ISAAC_ARCHIVE_VERIFY");
        v = (e && *e && *e != '0') ? 1 : 0;
        isaac_log(v ? "[isaac][fs] ISAAC_ARCHIVE_VERIFY=1: the mount reads and checksums every archive entry"
                    : "[isaac][fs] archive mount trusts the entry tables (ISAAC_ARCHIVE_VERIFY=1 to checksum every entry)");
    }
    return v;
}

static int fs_materialise(fs_entry *e) {
    if (!e || !e->lazy) return 1;
    unsigned wc = 0;
    while (wc < FS_WIN_FILES && g_wc[wc].used) ++wc;
    if (e->size >= fs_window_min() && fs_pread_avail() && wc == FS_WIN_FILES)
        isaac_log("[isaac][fs] no window cache left for '%s'; it is loaded whole", e->src ? e->src : e->key);
    /* round 107: a ranged file (a large mod's, served from packs by the page) is read in
     * place: nothing is allocated, and every read goes to the positional reader */
    if (!e->ranged && fs_ranged_wanted(e->src ? e->src : e->key)) e->ranged = 1;
    if (e->ranged && fs_pread_avail()) {
        e->lazy = 0;
        ++g_ranged_opened;
        return 1;
    }
    e->ranged = 0;                            /* no positional reader: loaded whole below */
    if (e->size >= fs_window_min() && fs_pread_avail() && wc < FS_WIN_FILES) {
        memset(&g_wc[wc], 0, sizeof g_wc[wc]);
        g_wc[wc].used = 1;
        e->wc = (uint8_t)(wc + 1u);
        e->lazy = 0; e->windowed = 1;
        g_wc[wc].entry_slot = (uint32_t)(e - g_fs) + 1u;
        g_wc[wc].arch_prio = fs_arch_priority(e->key);
        ++g_lazy_windowed;
        isaac_log("[isaac][fs] '%s' (%u bytes) is served through a %u KB window, never loaded whole",
                  e->src ? e->src : e->key, e->size, FS_WIN >> 10);
        fs_overlay_attach(e, &g_wc[wc]);
        return 1;
    }
    e->lazy = 0;
    if (!e->size) return 1;
    uint8_t *buf = (uint8_t *)malloc(e->size);
    if (!buf || !g_lazy_reader(e->src ? e->src : e->key, buf, e->size)) {
        ++g_lazy_failures;
        isaac_log("[isaac][fs] lazy load of '%s' (%u bytes) FAILED -- the file reads as empty",
                  e->src ? e->src : e->key, e->size);
        free(buf);
        e->size = 0;
        return 0;
    }
    e->data = buf; e->cap = e->size;
    ++g_lazy_loads;
    return 1;
}
uint32_t isaac_fs_lazy_loads(void) { return g_lazy_loads; }
uint32_t isaac_fs_lazy_failures(void) { return g_lazy_failures; }

/* parent key of a key; "" if none */
static void fs_parent_key(const char *key, char *out, size_t cap) {
    size_t n = strlen(key);
    if (!n) { out[0] = 0; return; }
    const char *slash = strrchr(key, '/');
    size_t m = slash ? (size_t)(slash - key) : 0;
    if (m >= cap) m = cap - 1;
    memcpy(out, key, m);
    out[m] = 0;
}

/* ---- boot-time asset seeding ------------------------------------------- */
/* The RAM-FS starts empty, so the game's first LoadImage on the HUD path
 * (Manager::LoadImage "gfx/ui/coop menu.png" -> KAGE archive get) returns
 * NULL and the lifted code dereferences it (guest fault at 0x009a26c2).
 * The fix is to make the packed archives real files the game opens and
 * parses itself (KAGE reads resources/packed/ .a archives via fopen/fread) — NOT to
 * fake LoadImage. The boot harness calls isaac_fs_seed_adopt() for each archive
 * before main(); paths normalize exactly as fopen's argument does, so a
 * relative "resources/packed/graphics.a" lands on the same key the game
 * later opens (c:/isaac/resources/packed/graphics.a).
 *
 * Owned malloc buffers are adopted without a second allocation or copy;
 * borrowed buffers can still be copied with isaac_fs_seed().
 * Parent directories are materialised so FindFirstFileA/dir scans see the
 * file. Both APIs return 1 on success, 0 on bad path / table full / OOM. */
static int fs_ensure_dirs(const char *key) {
    /* create every ancestor directory entry of `key` (idempotent). */
    char dir[256];
    fs_parent_key(key, dir, sizeof dir);
    if (!dir[0]) return 1;
    /* build ancestors front-to-back so each parent exists first. */
    for (size_t i = 1; dir[i]; ++i) {
        if (dir[i] == '/') {
            char save = dir[i];
            dir[i] = 0;
            if (!fs_find(dir) && !fs_new(dir, 1)) return 0;
            dir[i] = save;
        }
    }
    if (!fs_find(dir) && !fs_new(dir, 1)) return 0;
    return 1;
}

static fs_entry *fs_seed_entry(const char *path) {
    char key[256];
    if (!path || !fs_key(path, key, sizeof key) || !key[0]) return NULL;
    if (!fs_ensure_dirs(key)) return NULL;
    fs_entry *e = fs_new(key, 0);
    return e && !e->is_dir ? e : NULL;
}

static void fs_seed_replace(fs_entry *e, uint8_t *data, uint32_t len) {
    uint32_t slot = (uint32_t)(e - g_fs);
    for (unsigned i = 0; i < FS_FILE_RG; ++i)
        if (g_file_used[i] && g_file_idx[i] == slot) g_file_rlen[i] = 0u;
    if (e->data) free(e->data);
    if (e->src) { free(e->src); e->src = NULL; }
    fs_window_drop(e);
    e->lazy = 0;
    e->ranged = 0;
    e->data = data;
    e->size = len;
    e->cap = len;
}

int isaac_fs_seed(const char *path, const uint8_t *data, uint32_t len) {
    fs_entry *e = fs_seed_entry(path);
    if (!e) return 0;
    uint8_t *buf = NULL;
    if (len) {
        buf = (uint8_t *)malloc(len);
        if (!buf) return 0;
        if (data) memcpy(buf, data, len);
        else memset(buf, 0, len);
    }
    fs_seed_replace(e, buf, len);
    return 1;
}

/* Only a successful call transfers ownership of the caller's malloc buffer.
 * A NULL buffer is valid for an empty file, but not for nonempty data. */
int isaac_fs_seed_adopt(const char *path, uint8_t *data, uint32_t len) {
    if (len && !data) return 0;
    fs_entry *e = fs_seed_entry(path);
    if (!e) return 0;
    fs_seed_replace(e, data, len);
    return 1;
}

/* Lazy seed: the entry exists with its size (directory scans, stat and
 * GetFileSize see it); the bytes come through the lazy reader on first use.
 * `path` is kept verbatim as the loader's argument, so case and separators
 * are the driver's own, not the normalised key's. */
int isaac_fs_seed_lazy(const char *path, uint32_t len) {
    fs_entry *e = fs_seed_entry(path);
    if (!e) return 0;
    if (e->data) { free(e->data); e->data = NULL; }
    fs_window_drop(e);
    if (e->src) free(e->src);
    e->src = strdup(path);
    if (!e->src) return 0;
    e->size = len; e->cap = 0; e->lazy = 1; e->ranged = 0;
    return 1;
}

/* Round 107: a lazy entry that is read in place, never loaded whole (see
 * fs_ranged_read). Without a positional reader it is loaded whole after all. */
int isaac_fs_seed_lazy_ranged(const char *path, uint32_t len) {
    if (!isaac_fs_seed_lazy(path, len)) return 0;
    char key[256];
    fs_entry *e = fs_key(path, key, sizeof key) ? fs_find(key) : NULL;
    if (!e) return 0;
    e->ranged = 1;
    return 1;
}

/* Round 102: a file's bytes for host code -- the REPENTOGON-compatible layer's
 * script (host_rgon.c) is a file of an installed mod, read here rather than
 * through the guest's own fopen. NULL when there is no such file (a mod that
 * is off is not seeded) or it cannot be loaded whole. */
const uint8_t *isaac_fs_peek(const char *path, uint32_t *len) {
    char key[256];
    if (!path || !fs_key(path, key, sizeof key)) return NULL;
    fs_entry *e = fs_find(key);
    if (!e || e->is_dir || e->windowed) return NULL;
    if (e->lazy && !fs_materialise(e)) return NULL;
    if (e->ranged) return NULL;                  /* round 107: read in place, never held whole */
    if (len) *len = e->size;
    return e->data ? e->data : (const uint8_t *)"";
}

/* Round 103: the game's own directory, as its file layer can find it.
 *
 * The game asks Windows for its current directory and builds its mod paths on
 * it ("<cwd>/mods/<dir>//metadata.xml"). On a PC that is "C:\...": absolute,
 * and its file layer (0x00a17180) opens an absolute path as it stands. Here
 * the current directory is "/", so the path comes out as "//mods/<dir>//
 * metadata.xml": not absolute by that test (no drive), and not a name its
 * index of the mounted tree knows either (the index holds "mods/<dir>/
 * metadata.xml"). So ModManager::ListMods could not open any mod's
 * metadata.xml: every mod was named after its folder, the list was sorted by
 * folder and not by name as on a PC (a library that names itself " Custom
 * Stage API" to load first did not), and the game then wrote a stub
 * metadata.xml over the mod's own.
 *
 * The wrapper around 0x00a17180 (lift_patches.py) calls this with the path
 * argument still on the stack: a path that starts "//" is replaced by the
 * same path relative to the game's directory, with its doubled separators
 * folded. Nothing else is touched. ISAAC_FS_PLAIN_PATH=0 leaves it out. */
void isaac_fs_plain_path_arg(CpuState *restrict cpu) {
    static int on = -1;
    static uint32_t ring[4];
    static unsigned next;
    if (on < 0) { const char *e = getenv("ISAAC_FS_PLAIN_PATH"); on = !(e && *e == '0'); }
    if (!on) return;
    uint32_t slot = cpu->ESP + 4u;
    uint32_t va = isaac_r32(slot);
    if (!va || !isaac_is_guest_va(va) || !isaac_is_guest_va(va + 1)) return;
    if (isaac_r8(va) != '/' || isaac_r8(va + 1) != '/') return;
    char out[512];
    size_t n = 0;
    uint32_t at = va;
    while (isaac_is_guest_va(at) && (isaac_r8(at) == '/' || isaac_r8(at) == '\\')) ++at;
    int sep = 0;
    for (;; ++at) {
        if (!isaac_is_guest_va(at)) return;
        char c = (char)isaac_r8(at);
        if (!c) break;
        if (c == '/' || c == '\\') { sep = 1; continue; }
        if (sep) { if (n + 1 >= sizeof out) return; out[n++] = '/'; sep = 0; }
        if (n + 1 >= sizeof out) return;
        out[n++] = c;
    }
    if (sep && n + 1 < sizeof out) out[n++] = '/';     /* a directory keeps its trailing separator */
    if (!n) return;
    out[n] = 0;
    /* Release 30: HasModData (0x00871980) and RemoveModData (0x00871c10) call
     * 0x00a17180 with "//data/<mod>/saveN.dat". 0x00a17180 only calls _access()
     * on disk when the path carries a Windows drive prefix ("X:/" or "X:\\");
     * relative "data/..." falls through to the boot-time ResourceManager mount
     * index, which never holds data/ files, so HasModData always returned false.
     * Keep "//mods/..." relative (matched in the mount index) and give "//data"
     * / "//data/..." the virtual cwd prefix so direct disk checks and fs_key()
     * agree on "c:/isaac/data/...". */
    if (n >= 4u &&
        tolower((unsigned char)out[0]) == 'd' &&
        tolower((unsigned char)out[1]) == 'a' &&
        tolower((unsigned char)out[2]) == 't' &&
        tolower((unsigned char)out[3]) == 'a' &&
        (out[4] == '/' || out[4] == '\0')) {
        static const char pfx[] = "c:/isaac/";
        const size_t pfx_len = sizeof pfx - 1u;
        if (n + pfx_len >= sizeof out) return;
        memmove(out + pfx_len, out, n + 1u);
        memcpy(out, pfx, pfx_len);
        n += pfx_len;
    }
    unsigned k = next++ & 3u;
    if (!ring[k]) ring[k] = isaac_guest_alloc(sizeof out);
    if (!ring[k]) return;
    memcpy(isaac_g(ring[k]), out, n + 1);
    isaac_w32(slot, ring[k]);
    if (fs_trace()) isaac_log("[isaac][fs] plain path: '%s'", out);
}

/* Round 14f: _access() and friends ask whether a guest path exists. */
int isaac_fs_exists_guest_path(uint32_t path_va) {
    char p[512], key[256];
    (void)isaac_guest_cstr(path_va, p, sizeof p, "_access");
    if (!fs_key(p, key, sizeof key)) return 0;
    return fs_find(key) != NULL;
}

/* ---- guest helpers ----------------------------------------------------- */
static uint32_t fs_iobuf_alloc(uint32_t token) {
    uint32_t fp = isaac_guest_alloc(0x20u);
    if (!fp) return 0;
    for (unsigned k = 0; k < 0x20; k += 4) isaac_w32(fp + k, 0);
    isaac_w32(fp + 0x10u, token);               /* _iobuf.file slot */
    return fp;
}

/* ---- directory / file lifecycle (kernel32) ----------------------------- */

void imp_kernel32__GetFileAttributesA(CpuState *restrict cpu) {
    char p[512], key[256];
    (void)isaac_guest_cstr(isaac_arg(cpu, 0), p, sizeof p, "GetFileAttributesA");
    if (!fs_key(p, key, sizeof key)) { fs_err_set(2u); cpu->EAX = 0xFFFFFFFFu; return; }
    fs_entry *e = fs_find(key);
    if (fs_trace())
        isaac_log("[isaac][fs] GetFileAttributesA('%s') key='%s' -> %s", p, key,
                  e ? (e->is_dir ? "DIR" : "FILE") : "MISS");
    if (!e) { fs_err_set(2u); cpu->EAX = 0xFFFFFFFFu; return; } /* INVALID_FILE_ATTRIBUTES */
    cpu->EAX = e->is_dir ? 0x10u : 0x80u;
}

void imp_kernel32__CreateDirectoryA(CpuState *restrict cpu) {
    char p[512], key[256];
    (void)isaac_guest_cstr(isaac_arg(cpu, 0), p, sizeof p, "CreateDirectoryA");
    (void)isaac_arg(cpu, 1);
    if (!fs_key(p, key, sizeof key)) { fs_err_set(3u); cpu->EAX = 0; return; }
    if (fs_find(key)) { fs_err_set(183u); cpu->EAX = 0; return; }   /* already exists */
    char parent[256];
    fs_parent_key(key, parent, sizeof parent);
    if (parent[0] && !fs_find(parent)) { fs_err_set(3u); cpu->EAX = 0; return; } /* path not found */
    if (!fs_new(key, 1)) { fs_err_set(5u); cpu->EAX = 0; return; }
    fs_err_set(0);
    cpu->EAX = 1;
}

void imp_kernel32__DeleteFileA(CpuState *restrict cpu) {
    char p[512], key[256];
    (void)isaac_guest_cstr(isaac_arg(cpu, 0), p, sizeof p, "DeleteFileA");
    if (!fs_key(p, key, sizeof key)) { fs_err_set(2u); cpu->EAX = 0; return; }
    fs_entry *e = fs_find(key);
    if (!e || e->is_dir) { fs_err_set(2u); cpu->EAX = 0; return; }
    if (fs_is_open(e)) { fs_err_set(32u); cpu->EAX = 0; return; }
    fs_unpersist(e);
    fs_free_entry(e);
    fs_err_set(0);
    cpu->EAX = 1;
}

void imp_kernel32__RemoveDirectoryA(CpuState *restrict cpu) {
    char p[512], key[256];
    (void)isaac_guest_cstr(isaac_arg(cpu, 0), p, sizeof p, "RemoveDirectoryA");
    if (!fs_key(p, key, sizeof key)) { fs_err_set(3u); cpu->EAX = 0; return; }
    if (!key[0] || key[0] == 0) { fs_err_set(5u); cpu->EAX = 0; return; }
    fs_entry *e = fs_find(key);
    if (!e) { fs_err_set(3u); cpu->EAX = 0; return; }
    if (!e->is_dir) { fs_err_set(5u); cpu->EAX = 0; return; }
    /* empty check */
    size_t pref = strlen(key);
    for (unsigned i = 0; i < g_fs_high; ++i) {
        if (!g_fs[i].live) continue;
        if (strncmp(g_fs[i].key, key, pref) == 0 && g_fs[i].key[pref] == '/') {
            fs_err_set(145u); cpu->EAX = 0; return;      /* ERROR_DIR_NOT_EMPTY */
        }
    }
    fs_free_entry(e);
    fs_err_set(0);
    cpu->EAX = 1;
}

/* ---- FindFirst/Next/Close ---------------------------------------------- */

static void fs_find_fill(uint32_t findbuf, fs_entry *e) {
    /* WIN32_FIND_DATAA: attr +0, ctime +4, atime +0xc, wtime +0x14,
     * nSizeHigh +0x1c, nSizeLow +0x20, res0 +0x24, res1 +0x28,
     * cFileName +0x2c (260). */
    isaac_w32(findbuf + 0x00u, e->is_dir ? 0x10u : 0x80u);
    isaac_w32(findbuf + 0x04u, 0); isaac_w32(findbuf + 0x08u, 0);
    isaac_w32(findbuf + 0x0cu, 0); isaac_w32(findbuf + 0x10u, 0);
    isaac_w32(findbuf + 0x14u, 0); isaac_w32(findbuf + 0x18u, 0);
    isaac_w32(findbuf + 0x1cu, 0); isaac_w32(findbuf + 0x20u, e->is_dir ? 0u : e->size);
    isaac_w32(findbuf + 0x24u, 0); isaac_w32(findbuf + 0x28u, 0);
    isaac_w32(findbuf + 0x130u, 0); isaac_w32(findbuf + 0x134u, 0);
    isaac_w32(findbuf + 0x138u, 0); isaac_w32(findbuf + 0x13cu, 0);
    const char *base = strrchr(e->key, '/');
    const char *nm = base ? base + 1 : e->key;
    uint32_t dst = findbuf + 0x2cu;
    while (*nm) {
        *(uint8_t *)isaac_g(dst) = (uint8_t)*nm;
        ++nm; ++dst;
    }
    *(uint8_t *)isaac_g(dst) = 0;
}

/* Strip a trailing wildcard segment (backslash-star or slash-star) in place.
 * Both Find flavours receive "<dir>" + separator + "*" from the game; the
 * RAM-FS enumerates the directory itself. */
static void fs_strip_wildcard(char *p) {
    size_t n = strlen(p);
    if (n >= 2 && p[n - 1] == '*' && (p[n - 2] == '/' || p[n - 2] == '\\'))
        p[n - 2] = 0;
}

static int fs_kids_build(void) {
    if (!g_fs || !g_fs_cap) return 0;
    if (g_kid_cap < g_fs_cap) {
        uint32_t *nh = (uint32_t *)realloc(g_kid_head, (size_t)g_fs_cap * sizeof *nh);
        if (!nh) return 0;
        g_kid_head = nh;
        uint32_t *nt = (uint32_t *)realloc(g_kid_tail, (size_t)g_fs_cap * sizeof *nt);
        if (!nt) return 0;
        g_kid_tail = nt;
        uint32_t *nn = (uint32_t *)realloc(g_kid_next, (size_t)g_fs_cap * sizeof *nn);
        if (!nn) return 0;
        g_kid_next = nn;
        g_kid_cap = g_fs_cap;
    }
    memset(g_kid_head, 0, (size_t)g_fs_cap * sizeof *g_kid_head);
    memset(g_kid_tail, 0, (size_t)g_fs_cap * sizeof *g_kid_tail);
    for (uint32_t i = 0; i < g_fs_high; ++i) {
        if (!g_fs[i].live) continue;
        const char *k = g_fs[i].key;
        const char *sl = strrchr(k, '/');
        if (!sl) continue;
        char pk[256];
        size_t n = (size_t)(sl - k);
        memcpy(pk, k, n); pk[n] = 0;
        fs_entry *p = fs_find(pk);
        if (!p) continue;
        uint32_t ps = (uint32_t)(p - g_fs);
        g_kid_next[i] = 0;
        if (g_kid_tail[ps]) g_kid_next[g_kid_tail[ps] - 1u] = i + 1u; else g_kid_head[ps] = i + 1u;
        g_kid_tail[ps] = i + 1u;
    }
    g_kid_gen = g_fs_gen;
    return 1;
}

/* Open a directory snapshot for `key` (children only, one level).
 * Returns the snapshot id, or -1 when the key is not a directory (caller
 * sets ERROR_FILE_NOT_FOUND) / -2 when the directory has no entries or the
 * snapshot table is full (ERROR_NO_MORE_FILES). Shared by the A and W
 * FindFirstFile shims so both see exactly the same tree. */
static int fs_find_open(const char *key) {
    fs_entry *dir = fs_find(key);
    if (!dir || !dir->is_dir) return -1;
    uint32_t sid = 0xFFFFFFFFu;
    for (unsigned s = 0; s < FS_FIND_RG; ++s) if (!g_find_used[s]) { sid = s; break; }
    if (sid == 0xFFFFFFFFu) return -2;
    if (g_kid_gen != g_fs_gen && !fs_kids_build()) return -2;
    uint32_t cnt = 0;
    for (uint32_t j = g_kid_head[dir - g_fs]; j && cnt < FS_FIND_MAX; j = g_kid_next[j - 1u])
        if (g_fs[j - 1u].live) g_find_ids[sid][cnt++] = j - 1u;   /* deleted since the build */
    if (!cnt) return -2;
    if (cnt == FS_FIND_MAX)
        isaac_log("[isaac][fs] the listing of '%s' stopped at %u entries (FS_FIND_MAX); the rest are not listed", key, cnt);
    if (fs_trace()) {
        /* what the scan will actually hand back, which is the only way to tell a
         * file that is missing from one the caller chose to ignore */
        char names[512]; size_t at = 0; names[0] = 0;
        for (uint32_t j = 0; j < cnt && at + 2 < sizeof names; ++j) {
            const char *k = g_fs[g_find_ids[sid][j]].key;
            const char *b = strrchr(k, '/');
            int w = snprintf(names + at, sizeof names - at, "%s%s", at ? " " : "", b ? b + 1 : k);
            if (w < 0) break;
            at += (size_t)w;
        }
        isaac_log("[isaac][fs] scan '%s' -> %u entries: %s", key, cnt, names);
    }
    g_find_used[sid] = 1;
    g_find_dir[sid] = 0; g_find_cur[sid] = 0; g_find_n[sid] = cnt;
    return (int)sid;
}

void imp_kernel32__FindFirstFileA(CpuState *restrict cpu) {
    char p[512]; uint32_t findbuf = isaac_arg(cpu, 1);
    (void)isaac_guest_cstr(isaac_arg(cpu, 0), p, sizeof p, "FindFirstFileA");
    fs_strip_wildcard(p);
    char key[256];
    if (!fs_key(p, key, sizeof key)) { fs_err_set(2u); cpu->EAX = 0xFFFFFFFFu; return; }
    int sid = fs_find_open(key);
    if (fs_trace())
        isaac_log("[isaac][fs] FindFirstFileA('%s') key='%s' -> %s", p, key,
                  sid >= 0 ? "DIR" : (sid == -1 ? "MISS" : "DIR (empty)"));
    if (sid == -1) { fs_err_set(2u); cpu->EAX = 0xFFFFFFFFu; return; }
    if (sid == -2) { fs_err_set(18u); cpu->EAX = 0xFFFFFFFFu; return; } /* no files -> exhausted */
    fs_find_fill(findbuf, &g_fs[g_find_ids[sid][0]]);
    fs_err_set(0);
    cpu->EAX = FIND_TOKEN((uint32_t)sid);
}

void imp_kernel32__FindNextFileA(CpuState *restrict cpu) {
    uint32_t h = isaac_arg(cpu, 0), findbuf = isaac_arg(cpu, 1);
    uint32_t sid = h - FIND_TOKEN(0);
    if (sid >= FS_FIND_RG || !g_find_used[sid]) { fs_err_set(6u); cpu->EAX = 0; return; }
    uint32_t c = g_find_cur[sid] + 1;
    if (c >= g_find_n[sid]) { fs_err_set(18u); cpu->EAX = 0; return; }
    g_find_cur[sid] = c;
    fs_find_fill(findbuf, &g_fs[g_find_ids[sid][c]]);
    fs_err_set(0);
    cpu->EAX = 1;
}

void imp_kernel32__FindClose(CpuState *restrict cpu) {
    uint32_t h = isaac_arg(cpu, 0);
    uint32_t sid = h - FIND_TOKEN(0);
    if (sid < FS_FIND_RG && g_find_used[sid]) g_find_used[sid] = 0;
    cpu->EAX = 1;
}

/* ---- the WIDE pair: KAGE's directory scan -------------------------------
 * The engine's readdir (0x00a172e0 over the opendir at 0x00a16f50) does
 * mbstowcs_s(dir) -> GetFullPathNameW -> append "\*" -> FindFirstFileW, then
 * FindNextFileW through a register-held import (mov edx,[0xb1825c] -- which
 * is why the call-site census recorded FindNextFileW as "never called"), and
 * brings each cFileName back with wcstombs_s. The mount-root index that
 * resolves EVERY relative path (0x00a16c60) is built from that scan at KAGE
 * init (0x00a710a0 -> 0x00a15f10 -> vtable+0x18 = 0x00a687f0). With this pair
 * stubbed, the root's std::map stayed empty and all 18 packed archives
 * failed to open before any fopen (boot round 9, recomp-architecture.md §18).
 *
 * WIN32_FIND_DATAW: attr +0, ctime +4, atime +0xc, wtime +0x14, nSizeHigh
 * +0x1c, nSizeLow +0x20, res0 +0x24, res1 +0x28, cFileName WCHAR[260] +0x2c,
 * cAlternateFileName WCHAR[14] +0x234 (struct 0x250). The game reads the
 * attribute (0x10 dir / 0x40 device / else file), cFileName at DIR+0x244
 * and cAlternateFileName at DIR+0x44c with the find data at DIR+0x218. */
static void fs_guest_wcstr(uint32_t va, char *p, size_t cap) {
    /* NUL-terminated UTF-16 guest string -> UTF-8 host string (RAM-FS keys
     * are ASCII; anything else is carried through as UTF-8 and lowercased
     * by fs_key like any other byte). */
    size_t n = 0;
    while (n + 4 < cap && isaac_is_guest_va(va + 1)) {
        uint16_t u = isaac_r16(va);
        va += 2;
        if (!u) break;
        if (u < 0x80) p[n++] = (char)u;
        else if (u < 0x800) { p[n++] = (char)(0xC0u | (u >> 6)); p[n++] = (char)(0x80u | (u & 0x3Fu)); }
        else { p[n++] = (char)(0xE0u | (u >> 12)); p[n++] = (char)(0x80u | ((u >> 6) & 0x3Fu)); p[n++] = (char)(0x80u | (u & 0x3Fu)); }
    }
    p[n] = 0;
}

static void fs_find_fill_w(uint32_t findbuf, const fs_entry *e) {
    isaac_w32(findbuf + 0x00u, e->is_dir ? 0x10u : 0x80u);
    for (uint32_t k = 4; k < 0x2cu; k += 4) isaac_w32(findbuf + k, 0);
    if (!e->is_dir) isaac_w32(findbuf + 0x20u, e->size);   /* nFileSizeLow */
    const char *base = strrchr(e->key, '/');
    const char *nm = base ? base + 1 : e->key;
    uint32_t dst = findbuf + 0x2cu;
    for (unsigned i = 0; nm[i] && i < 259; ++i, dst += 2)
        isaac_w16(dst, (uint16_t)(uint8_t)nm[i]);        /* keys are ASCII */
    isaac_w16(dst, 0);
    isaac_w16(findbuf + 0x234u, 0);                      /* cAlternateFileName = "" */
}

void imp_kernel32__FindFirstFileW(CpuState *restrict cpu) {
    char p[512]; uint32_t findbuf = isaac_arg(cpu, 1);
    fs_guest_wcstr(isaac_arg(cpu, 0), p, sizeof p);
    fs_strip_wildcard(p);
    char key[256];
    if (!fs_key(p, key, sizeof key)) { fs_err_set(2u); cpu->EAX = 0xFFFFFFFFu; return; }
    int sid = fs_find_open(key);
    if (fs_trace())
        isaac_log("[isaac][fs] FindFirstFileW('%s') key='%s' -> %s", p, key,
                  sid >= 0 ? "DIR" : (sid == -1 ? "MISS" : "DIR (empty)"));
    if (sid == -1) { fs_err_set(2u); cpu->EAX = 0xFFFFFFFFu; return; }
    if (sid == -2) { fs_err_set(18u); cpu->EAX = 0xFFFFFFFFu; return; }
    fs_find_fill_w(findbuf, &g_fs[g_find_ids[sid][0]]);
    fs_err_set(0);
    cpu->EAX = FIND_TOKEN((uint32_t)sid);
}

void imp_kernel32__FindNextFileW(CpuState *restrict cpu) {
    uint32_t h = isaac_arg(cpu, 0), findbuf = isaac_arg(cpu, 1);
    uint32_t sid = h - FIND_TOKEN(0);
    if (sid >= FS_FIND_RG || !g_find_used[sid]) { fs_err_set(6u); cpu->EAX = 0; return; }
    uint32_t c = g_find_cur[sid] + 1;
    if (c >= g_find_n[sid]) { fs_err_set(18u); cpu->EAX = 0; return; }
    g_find_cur[sid] = c;
    fs_find_fill_w(findbuf, &g_fs[g_find_ids[sid][c]]);
    fs_err_set(0);
    cpu->EAX = 1;
}

/* ---- stdio FILE family -------------------------------------------------- */
static uint32_t fs_file_index(uint32_t fp) {
    if (!fp || (fp & 3u) || !isaac_is_guest_range(fp, 0x14u)) return UINT32_MAX;
    uint32_t i = isaac_r32(fp + 0x10u) - FILE_TOKEN(0);
    return i < FS_FILE_RG && g_file_used[i] == fp ? i : UINT32_MAX;
}

/* Check even unopened lazy archives before truncating. Ranged mod files
 * convert to ordinary writable entries, preserving bytes on a/r+ only. */
static int fs_prepare_write(fs_entry *e, int truncate) {
    if (e->is_dir || e->windowed) return 13;
    if (e->lazy && e->size >= fs_window_min() && fs_pread_avail() &&
        !e->ranged && !fs_ranged_wanted(e->src ? e->src : e->key)) return 13;
    if (truncate) {
        e->lazy = e->ranged = 0;
        e->size = 0;
    } else if (e->lazy || e->ranged) {
        fs_entry before = *e;
        if (!fs_materialise(e) || !fs_ranged_copy_in(e)) {
            *e = before;
            return 5;
        }
    }
    return 0;
}

static fs_entry *fs_file_entry(uint32_t idx) {
    uint32_t ei = g_file_idx[idx];
    if (!g_fs || ei >= g_fs_cap) return NULL;
    fs_materialise(&g_fs[ei]);                /* lazy bytes arrive on first use */
    return &g_fs[ei];
}

void imp_api_ms_win_crt_stdio__fopen(CpuState *restrict cpu) {
    char p[512], key[256];
    (void)isaac_guest_cstr(isaac_arg(cpu, 0), p, sizeof p, "fopen");
    if (!fs_key(p, key, sizeof key)) { isaac_w32(ERRNO_CELL_VA, 2u); cpu->EAX = 0; return; }
    /* empty key (root) is never a file */
    if (!p[0] || !key[0]) { isaac_w32(ERRNO_CELL_VA, 2u); cpu->EAX = 0; return; }
    char mode[16];
    (void)isaac_guest_cstr(isaac_arg(cpu, 1), mode, sizeof mode, "fopen mode");
    fs_entry *e = fs_find(key);
    if (fs_trace())
        isaac_log("[isaac][fs] fopen('%s') key='%s' -> %s", p, key,
                  e ? (e->is_dir ? "DIR" : "hit") : "MISS");
    const int append = mode[0] == 'a', truncate = mode[0] == 'w';
    const int update = strchr(mode, '+') != NULL;
    const int writing = append || truncate || update;
    cpu->EAX = 0;
    if ((!append && !truncate && mode[0] != 'r') || strlen(key) >= sizeof e->key) {
        isaac_w32(ERRNO_CELL_VA, 22u); return;
    }
    if ((!e && mode[0] == 'r') || (e && e->is_dir)) { isaac_w32(ERRNO_CELL_VA, 2u); return; }
    uint32_t fi = 0;
    while (fi < FS_FILE_RG && g_file_used[fi]) ++fi;
    if (fi == FS_FILE_RG) { isaac_w32(ERRNO_CELL_VA, 24u); return; }
    /* Allocate both handle resources before creating or changing the entry. */
    uint32_t fp = fs_iobuf_alloc(FILE_TOKEN(fi));
    if (!fp) { isaac_w32(ERRNO_CELL_VA, 12u); return; }
    if (!e) e = fs_new(key, 0);
    int error = !e ? 12 : writing ? fs_prepare_write(e, truncate) : 0;
    if (error) {
        isaac_guest_free(fp);
        isaac_w32(ERRNO_CELL_VA, (uint32_t)error);
        return;
    }
    g_file_used[fi] = fp;
    g_file_idx[fi] = (uint32_t)(e - g_fs);
    g_file_pos[fi] = append ? e->size : 0;
    g_file_r[fi] = mode[0] == 'r' || update;
    g_file_w[fi] = writing;
    g_file_app[fi] = append;
    g_file_push[fi] = EOF;
    fs_file_rbuf_drop(fi);
    cpu->EAX = fp;
}

void imp_api_ms_win_crt_stdio__fclose(CpuState *restrict cpu) {
    uint32_t fp = isaac_arg(cpu, 0);
    uint32_t fi = fs_file_index(fp);
    if (fi != UINT32_MAX) {
        if (g_file_w[fi]) fs_persist(fs_file_entry(fi));   /* round 31: a written file reaches the host store */
        fs_file_rbuf_drop(fi);
        g_file_used[fi] = 0;
        g_file_push[fi] = EOF;
        isaac_guest_free(fp);
    }
    cpu->EAX = 0;
}

void imp_api_ms_win_crt_stdio__fflush(CpuState *restrict cpu) {
    (void)cpu;
    cpu->EAX = 0;
}

static uint8_t fs_take_push(uint32_t fi) {
    uint8_t byte = (uint8_t)g_file_push[fi];
    g_file_push[fi] = EOF;
    g_file_pos[fi] += g_file_push_back[fi];
    return byte;
}

void imp_api_ms_win_crt_stdio__fread(CpuState *restrict cpu) {
    uint32_t dst = isaac_arg(cpu, 0), sz = isaac_arg(cpu, 1),
             nm = isaac_arg(cpu, 2), fp = isaac_arg(cpu, 3);
    uint64_t want = (uint64_t)sz * nm;
    uint32_t fi = fs_file_index(fp);
    cpu->EAX = 0;
    if (!want || fi == UINT32_MAX || !g_file_r[fi] || want > UINT32_MAX ||
        !dst || !isaac_is_guest_range(dst, (uint32_t)want)) return;
    uint64_t start = g_file_pos[fi];
    uint32_t pushed = g_file_push[fi] != EOF;
    if (pushed) *(uint8_t *)isaac_g(dst++) = fs_take_push(fi);
    uint32_t got = 0;
    if (want > pushed) {
        fs_entry *e = fs_file_entry(fi);
        uint64_t pos = g_file_pos[fi];
        if (e && pos < e->size) {
            uint32_t avail = e->size - (uint32_t)pos;
            got = avail < want - pushed ? avail : (uint32_t)want - pushed;
            if (e->windowed) got = fs_window_read(e, pos, got, (uint8_t *)isaac_g(dst));
            else if (e->ranged) got = fs_ranged_read_fd(fi, e, pos, got, (uint8_t *)isaac_g(dst));
            else if (e->data) memcpy(isaac_g(dst), e->data + (size_t)pos, got);
            else got = 0;
            g_file_pos[fi] = pos + got;
        }
    }
    got += pushed;
    /* ISAAC_FS_READ_TRACE=<substring>: log the reads of the files whose key
     * contains it, with offset and length. The open trace alone cannot tell a
     * file that is merely opened from one whose payload is actually pulled --
     * round 16 needed to know which of those the game does to sfx.a. */
    {
        static const char *pat = (const char *)1;
        if (pat == (const char *)1) pat = getenv("ISAAC_FS_READ_TRACE");
        if (pat && *pat && fi != 0xFFFFFFFFu) {
            fs_entry *e = fs_file_entry(fi);
            if (e && strstr(e->key, pat))
                isaac_log("[isaac][fs] fread('%s') off=%llu want=%llu got=%u",
                          e->key, (unsigned long long)start, (unsigned long long)want, got);
        }
    }
    cpu->EAX = got / sz;
}

/* Validate before allocating. A failed realloc leaves the old contents,
 * capacity and position intact. Even a retained tail after "w" is a hole. */
static int fs_write(uint32_t fi, const void *bytes, uint32_t count) {
    if (!count || fi == UINT32_MAX || !g_file_w[fi]) return 0;
    fs_entry *e = fs_file_entry(fi);
    if (!e || e->lazy || e->ranged) return 0;
    if (e->windowed) {
        isaac_log("[isaac][fs] fwrite to the windowed file '%s': refused", e->key);
        return 0;
    }
    uint64_t pos = g_file_app[fi] ? e->size : g_file_pos[fi];
    if (pos > UINT32_MAX - count) return 0;
    uint32_t end = (uint32_t)pos + count;
    if (end > e->cap) {
        uint32_t cap = e->cap < 4096u ? 4096u : e->cap;
        while (cap < end) cap = cap > UINT32_MAX / 2u ? end : cap * 2u;
        uint8_t *data = realloc(e->data, cap);
        if (!data) return 0;
        e->data = data;
        e->cap = cap;
    }
    if (pos > e->size) memset(e->data + e->size, 0, (size_t)pos - e->size);
    memcpy(e->data + (size_t)pos, bytes, count);
    if (end > e->size) e->size = end;
    g_file_pos[fi] = end;
    g_file_push[fi] = EOF;
    return 1;
}

void imp_api_ms_win_crt_stdio__fwrite(CpuState *restrict cpu) {
    uint32_t src = isaac_arg(cpu, 0), sz = isaac_arg(cpu, 1),
             nm = isaac_arg(cpu, 2), fp = isaac_arg(cpu, 3);
    uint64_t want = (uint64_t)sz * nm;
    cpu->EAX = 0;
    if (want && want <= UINT32_MAX && src && isaac_is_guest_range(src, (uint32_t)want) &&
        fs_write(fs_file_index(fp), isaac_g(src), (uint32_t)want)) cpu->EAX = nm;
}

void imp_api_ms_win_crt_stdio__fgetc(CpuState *restrict cpu) {
    uint32_t fi = fs_file_index(isaac_arg(cpu, 0));
    cpu->EAX = UINT32_MAX;
    if (fi == UINT32_MAX || !g_file_r[fi]) return;
    if (g_file_push[fi] != EOF) { cpu->EAX = fs_take_push(fi); return; }
    fs_entry *e = fs_file_entry(fi);
    uint64_t pos = g_file_pos[fi];
    if (!e || pos >= e->size) return;
    uint8_t b;
    if (e->windowed) {
        if (fs_window_read(e, pos, 1u, &b) != 1u) return;
    } else if (e->ranged) {
        if (fs_ranged_read_fd(fi, e, pos, 1u, &b) != 1u) return;
    } else {
        if (!e->data) return;
        b = e->data[(size_t)pos];
    }
    ++g_file_pos[fi];
    cpu->EAX = b;
}

void imp_api_ms_win_crt_stdio__fputc(CpuState *restrict cpu) {
    uint8_t ch = (uint8_t)isaac_arg(cpu, 0);
    cpu->EAX = fs_write(fs_file_index(isaac_arg(cpu, 1)), &ch, 1u) ? ch : UINT32_MAX;
}

void imp_api_ms_win_crt_stdio__ungetc(CpuState *restrict cpu) {
    uint32_t ch = isaac_arg(cpu, 0), fi = fs_file_index(isaac_arg(cpu, 1));
    cpu->EAX = UINT32_MAX;
    if (ch == UINT32_MAX || fi == UINT32_MAX || !g_file_r[fi] || g_file_push[fi] != EOF) return;
    g_file_push[fi] = (uint8_t)ch;
    g_file_push_back[fi] = g_file_pos[fi] != 0;
    g_file_pos[fi] -= g_file_push_back[fi];
    cpu->EAX = (uint8_t)ch;
}

static uint32_t fs_seek(uint32_t fp, int64_t off, uint32_t whence) {
    uint32_t fi = fs_file_index(fp);
    if (fi == UINT32_MAX || whence > 2) return UINT32_MAX;
    fs_entry *e = fs_file_entry(fi);
    if (!e) return UINT32_MAX;
    int64_t base = whence == 1 ? (int64_t)g_file_pos[fi] : whence == 2 ? e->size : 0;
    if (off < -base || off > INT64_MAX - base) return UINT32_MAX;
    g_file_pos[fi] = (uint64_t)(base + off);
    g_file_push[fi] = EOF;
    return 0;
}

void imp_api_ms_win_crt_stdio__fseek(CpuState *restrict cpu) {
    cpu->EAX = fs_seek(isaac_arg(cpu, 0), (int32_t)isaac_arg(cpu, 1), isaac_arg(cpu, 2));
}

void imp_api_ms_win_crt_stdio___fseeki64(CpuState *restrict cpu) {
    uint64_t off = isaac_arg(cpu, 1) | ((uint64_t)isaac_arg(cpu, 2) << 32);
    cpu->EAX = fs_seek(isaac_arg(cpu, 0), (int64_t)off, isaac_arg(cpu, 3));
}

void imp_api_ms_win_crt_stdio__rewind(CpuState *restrict cpu) {
    (void)fs_seek(isaac_arg(cpu, 0), 0, 0);
}

void imp_api_ms_win_crt_stdio__ftell(CpuState *restrict cpu) {
    uint32_t fp = isaac_arg(cpu, 0);
    uint32_t fi = fs_file_index(fp);
    cpu->EAX = (fi == 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)g_file_pos[fi];
    cpu->EDX = 0;
}

void imp_api_ms_win_crt_stdio__fgetpos(CpuState *restrict cpu) {
    uint32_t fp = isaac_arg(cpu, 0), ppos = isaac_arg(cpu, 1);
    uint32_t fi = fs_file_index(fp);
    if (fi == 0xFFFFFFFFu) { cpu->EAX = (uint32_t)-1; return; }
    uint64_t v = g_file_pos[fi];
    isaac_w32(ppos, (uint32_t)v);
    isaac_w32(ppos + 4, (uint32_t)(v >> 32));
    cpu->EAX = 0;
}

void imp_api_ms_win_crt_stdio__fsetpos(CpuState *restrict cpu) {
    uint32_t fp = isaac_arg(cpu, 0), ppos = isaac_arg(cpu, 1);
    uint32_t fi = fs_file_index(fp);
    if (fi == 0xFFFFFFFFu) { cpu->EAX = (uint32_t)-1; return; }
    uint64_t v = (uint64_t)isaac_r32(ppos) | ((uint64_t)isaac_r32(ppos + 4) << 32);
    fs_entry *e = fs_file_entry(fi);
    if (!e || v > e->size) { cpu->EAX = (uint32_t)-1; return; }
    g_file_pos[fi] = v;
    g_file_push[fi] = EOF;
    cpu->EAX = 0;
}

void imp_api_ms_win_crt_stdio__setvbuf(CpuState *restrict cpu) {
    (void)cpu;
    cpu->EAX = 0;
}

void imp_api_ms_win_crt_stdio___fileno(CpuState *restrict cpu) {
    uint32_t fp = isaac_arg(cpu, 0);
    cpu->EAX = fp ? isaac_r32(fp + 0x10u) : (uint32_t)-1;
}

void imp_api_ms_win_crt_stdio___get_osfhandle(CpuState *restrict cpu) {
    cpu->EAX = isaac_arg(cpu, 0);               /* token doubles as the HANDLE */
}

void imp_api_ms_win_crt_filesystem___lock_file(CpuState *restrict cpu) {
    (void)cpu;
}
void imp_api_ms_win_crt_filesystem___unlock_file(CpuState *restrict cpu) {
    (void)cpu;
}

void imp_api_ms_win_crt_filesystem__remove(CpuState *restrict cpu) {
    char p[512], key[256];
    (void)isaac_guest_cstr(isaac_arg(cpu, 0), p, sizeof p, "remove");
    if (!fs_key(p, key, sizeof key)) { isaac_w32(ERRNO_CELL_VA, 2u); cpu->EAX = (uint32_t)-1; return; }
    fs_entry *e = fs_find(key);
    if (!e || e->is_dir) { isaac_w32(ERRNO_CELL_VA, 2u); cpu->EAX = (uint32_t)-1; return; }
    if (fs_is_open(e)) { isaac_w32(ERRNO_CELL_VA, 13u); cpu->EAX = UINT32_MAX; return; }
    fs_unpersist(e);
    fs_free_entry(e);
    isaac_w32(ERRNO_CELL_VA, 0);
    cpu->EAX = 0;
}

void imp_kernel32__MoveFileExA(CpuState *restrict cpu) {
    char a[512], b[512], ka[256], kb[256];
    (void)isaac_guest_cstr(isaac_arg(cpu, 0), a, sizeof a, "MoveFileExA");
    (void)isaac_guest_cstr(isaac_arg(cpu, 1), b, sizeof b, "MoveFileExA");
    uint32_t flags = isaac_arg(cpu, 2);
    cpu->EAX = 0;
    if (!a[0] || !b[0] || !fs_key(a, ka, sizeof ka) || !fs_key(b, kb, sizeof kb) ||
        strlen(kb) >= sizeof g_fs[0].key) { fs_err_set(87u); return; }
    fs_entry *e = fs_find(ka);
    if (!e) { fs_err_set(2u); cpu->EAX = 0; return; }
    fs_entry *d = fs_find(kb);
    if (d == e) { fs_err_set(0); cpu->EAX = 1; return; }   /* same file */
    if (d && !(flags & 1u)) { fs_err_set(183u); return; } /* MOVEFILE_REPLACE_EXISTING */
    if (d && fs_is_open(d)) { fs_err_set(32u); return; } /* ERROR_SHARING_VIOLATION */
    if (d && (d->is_dir || e->is_dir)) { fs_err_set(5u); return; }
    const fs_entry source = *e;
    fs_entry destination;
    if (d) destination = *d;
    if ((d && fs_prepare_write(d, 0)) || (!e->is_dir && fs_prepare_write(e, 0))) goto rollback;

    /* Keep both original slots until the host accepts the move. */
    fs_entry moved = *e;
    strcpy(moved.key, kb);
    moved.src = d ? d->src : NULL;
    if (!e->is_dir && !fs_persist_rename(e, &moved, d)) goto rollback;
    if (d) { d->src = NULL; fs_free_entry(d); }
    fs_hash_remove((uint32_t)(e - g_fs));    /* re-index under the new key */
    free(e->src);
    *e = moved;
    fs_hash_insert((uint32_t)(e - g_fs));
    ++g_fs_gen;
    fs_err_set(0);
    cpu->EAX = 1;
    return;

rollback:
    /* Copy-in can turn a ranged/lazy entry into an eager allocation.
     * Undo that conversion too. Neither key nor hash slot has moved yet. */
    if (e->data != source.data) free(e->data);
    *e = source;
    if (d) {
        if (d->data != destination.data) free(d->data);
        *d = destination;
    }
    fs_err_set(5u);
}

void imp_kernel32__LockFileEx(CpuState *restrict cpu) {
    (void)cpu;
    cpu->EAX = 1;
}
void imp_kernel32__UnlockFileEx(CpuState *restrict cpu) {
    (void)cpu;
    cpu->EAX = 1;
}

void imp_kernel32__GetFileTime(CpuState *restrict cpu) {
    uint32_t f = isaac_arg(cpu, 0), ct = isaac_arg(cpu, 1),
             at = isaac_arg(cpu, 2), wt = isaac_arg(cpu, 3);
    (void)f;
    uint64_t now = (uint64_t)time(NULL) + 11644473600ull;  /* epoch->1601 */
    uint64_t ft = now * 10000000ull;
    if (ct) { isaac_w32(ct, (uint32_t)ft); isaac_w32(ct + 4, (uint32_t)(ft >> 32)); }
    if (at) { isaac_w32(at, (uint32_t)ft); isaac_w32(at + 4, (uint32_t)(ft >> 32)); }
    if (wt) { isaac_w32(wt, (uint32_t)ft); isaac_w32(wt + 4, (uint32_t)(ft >> 32)); }
    cpu->EAX = 1;
}
