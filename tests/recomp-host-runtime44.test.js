// Release 44 host regressions. Compile the actual shims with a controlled
// clock, allocation failures and store hooks. No game image is needed.
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { after, test } from 'node:test';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('../', import.meta.url));
const host = join(root, 'scripts/recomp/host');
const src = name => readFileSync(join(host, 'src', name + '.c'), 'utf8');
function span(text, from, to) {
  const start = text.indexOf(from);
  const end = text.indexOf(to, start + from.length);
  assert.ok(start >= 0 && end > start, from);
  return text.slice(start, end);
}

const fixture = String.raw`
#include "isaac_host.h"
#include <assert.h>
#include <emscripten.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Count actual reads in the allocator, including reads inside blk_size. */
static uint32_t watched_block, watched_footer;
static unsigned header_reads, flag_reads, prefix_reads, footer_reads;
static uint32_t heap_read(uint32_t va) {
    if (va == watched_block) ++header_reads;
    if (va == watched_block + 4) ++flag_reads;
    if (va == watched_block + 8) ++prefix_reads;
    if (va == watched_footer) ++footer_reads;
    return isaac_r32(va);
}
#define isaac_r32 heap_read
#include "host_shims_heap.c"
#undef isaac_r32
#include "host_snd_lazy.c"

static int fail_handle, fail_growth;
static unsigned transferred_rows;
static uint32_t alloc_handle(uint32_t n) { return fail_handle ? 0 : isaac_guest_alloc(n); }
static void *grow_file(void *p, size_t n) { return fail_growth ? NULL : realloc(p, n); }
#define isaac_guest_alloc alloc_handle
#define realloc grow_file
#include "host_shims_fs.c"
#undef realloc
#undef isaac_guest_alloc

static double clock_ms;
#define emscripten_get_now() clock_ms
#include "host_audio.c"
#undef emscripten_get_now
#include "host_gl_lazy.c"
#include "host_gl_clientarrays.c"

/* The cold uniform walk measures the input C string once. Count that
 * operation separately from the verify-mode snapshot walk. */
static unsigned name_scans, locks;
static void *count_scan(const void *s, int c, size_t n) {
    ++name_scans;
    return memchr(s,c,n);
}
#define memchr count_scan
#include "host_fastpath.c"
#undef memchr
void isaac_threads_note_cs(uint32_t cs) { (void)cs; ++locks; }

void isaac_log(const char *format, ...) { (void)format; }
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static CpuState cpu;
enum { PATH = 0x100000, MODE = PATH + 512, DATA = PATH + 1024, DEST = PATH + 2048 };
static uint32_t call(void (*fn)(CpuState *), uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    cpu.ESP = ISAAC_STACK_TOP_VA - 4096;
    isaac_w32(cpu.ESP, 0x12345678);
    isaac_w32(cpu.ESP + 4, a); isaac_w32(cpu.ESP + 8, b);
    isaac_w32(cpu.ESP + 12, c); isaac_w32(cpu.ESP + 16, d);
    fn(&cpu);
    return cpu.EAX;
}
#define IO(fn,a,b,c,d) call(imp_api_ms_win_crt_stdio__##fn,a,b,c,d)
#define GET(fp) IO(fgetc,fp,0,0,0)
#define PUT(fp,ch) IO(fputc,ch,fp,0,0)
#define PUSH(fp,ch) IO(ungetc,ch,fp,0,0)
#define POS(fp) IO(ftell,fp,0,0,0)
#define CLOSE(fp) IO(fclose,fp,0,0,0)
static uint32_t open_file(const char *path, const char *mode) {
    strcpy(isaac_g(PATH), path); strcpy(isaac_g(MODE), mode);
    return IO(fopen, PATH, MODE, 0, 0);
}
static void content(const char *path, const char *bytes, unsigned len) {
    uint32_t size;
    const uint8_t *p = isaac_fs_peek(path, &size);
    CHECK(p && size == len && !memcmp(p, bytes, len));
}
static void pushback(void) {
    CHECK(isaac_fs_seed("s", (const uint8_t *)"abcd", 4));
    uint32_t a = open_file("s","rb"), b = open_file("s","r");
    CHECK(a && b && GET(a) == 'a' && GET(b) == 'a');
    CHECK(PUSH(a, UINT32_MAX) == UINT32_MAX && POS(a) == 1);
    CHECK(PUSH(a, 0x1ff) == 255 && POS(a) == 0);
    CHECK(PUSH(a, 'y') == UINT32_MAX && GET(b) == 'b');
    CHECK(IO(fread,DATA,0,7,a) == 0 && GET(a) == 255 && POS(a) == 1);
    CHECK(PUSH(a, 0x100) == 0 && IO(fread,DATA,2,3,a) == 2);
    CHECK(!memcmp(isaac_g(DATA), "\0bcd", 4) && POS(a) == 4);
    CHECK(GET(a) == UINT32_MAX && PUSH(a, 'Z') == 'Z');
    CHECK(IO(fseek,a,0,1,0) == 0 && GET(a) == 'd');
    CHECK(PUSH(a, 9) == 9 && IO(fseek,a,0,3,0) == UINT32_MAX && GET(a) == 9);
    CHECK(PUSH(a, 8) == 8);
    IO(rewind,a,0,0,0);
    CHECK(POS(a) == 0 && PUSH(a, 'p') == 'p' && GET(a) == 'p' && GET(a) == 'a');
    CHECK(PUSH(a, 'q') == 'q' && IO(_fseeki64,a,2,0,0) == 0 && GET(a) == 'c');
    CHECK(PUSH(a, 'x') == 'x');
    isaac_w32(DATA,0); isaac_w32(DATA+4,0);
    CHECK(IO(fsetpos,a,DATA,0,0) == 0 && GET(a) == 'a');
    CHECK(PUSH(a, 'x') == 'x');
    CLOSE(a);
    CHECK(PUSH(a, 1) == UINT32_MAX && PUSH(0,1) == UINT32_MAX && PUSH(0xfffffff0,1) == UINT32_MAX);
    a = open_file("s","r");
    CHECK(GET(a) == 'a');
    CLOSE(a); CLOSE(b);
}
static int read_fail;
static int pread_test(const char *src, uint8_t *dst, uint32_t off, uint32_t n) {
    if (read_fail) return -1;
    for (uint32_t i = 0; i < n; ++i) dst[i] = 'a' + off + i;
    return (int)n;
}
static void archives(void) {
    isaac_fs_set_lazy_preader(pread_test);
    isaac_fs_set_window_min(4);
    CHECK(isaac_fs_seed_lazy("archive", 8));
    const char *modes[] = { "w", "wb+", "a", "r+" };
    for (unsigned i = 0; i < 4; ++i) CHECK(!open_file("archive", modes[i]));
    uint32_t fp = open_file("archive","rb");
    read_fail = 1;
    CHECK(fp && GET(fp) == UINT32_MAX && POS(fp) == 0);
    for (unsigned i = 0; i < 4; ++i) CHECK(!open_file("archive", modes[i]));
    read_fail = 0;
    CHECK(GET(fp) == 'a' && IO(fseek,fp,0,2,0) == 0 && POS(fp) == 8);
    CLOSE(fp);
    CHECK(isaac_fs_seed_lazy_ranged("range", 8));
    read_fail = 1;
    fp = open_file("range","r");
    CHECK(fp && GET(fp) == UINT32_MAX && POS(fp) == 0);
    CHECK(!open_file("range","a") && !open_file("range","r+"));
    read_fail = 0;
    CHECK(GET(fp) == 'a');
    CLOSE(fp);
    fp = open_file("range","r+b");
    CHECK(fp && GET(fp) == 'a' && PUT(fp,'X') == 'X');
    CLOSE(fp);
    content("range","aXcdefgh",8);
    CHECK(isaac_fs_seed("null",NULL,0));
    fp = open_file("null","rb");
    fs_entry *e = fs_file_entry(fs_file_index(fp));
    e->size = 2;
    CHECK(GET(fp) == UINT32_MAX && POS(fp) == 0);
    e->size = 0;
    CLOSE(fp);
}
static void files(void) {
    CHECK(!open_file("new","r+") && !open_file("new","rb"));
    fail_handle = 1;
    CHECK(!open_file("new","w") && !fs_find("c:/isaac/new"));
    fail_handle = 0;
    uint32_t fp = open_file("new","ab");
    CHECK(fp && PUT(fp,'A') == 'A' && PUSH(fp,'?') == UINT32_MAX);
    CLOSE(fp);
    fail_handle = 1;
    CHECK(!open_file("new","w+"));
    fail_handle = 0;
    content("new","A",1);
    fp = open_file("new","a+");
    CHECK(fp && IO(fseek,fp,0,0,0) == 0 && PUT(fp,0x142) == 'B' && POS(fp) == 2);
    memcpy(isaac_g(DATA),"CD",2);
    CHECK(IO(fseek,fp,0,0,0) == 0 && IO(fwrite,DATA,2,1,fp) == 1 && POS(fp) == 4);
    CLOSE(fp);
    content("new","ABCD",4);
    fp = open_file("new","w+");
    CHECK(fp && GET(fp) == UINT32_MAX);
    CHECK(IO(fseek,fp,3,0,0) == 0 && PUT(fp,'!') == '!');
    CHECK(IO(fseek,fp,7,0,0) == 0 && IO(fwrite,DATA,1,2,fp) == 2);
    content("new","\0\0\0!\0\0\0CD",9);
    fs_entry *e = fs_file_entry(fs_file_index(fp));
    uint32_t cap = e->cap;
    CHECK(IO(fseek,fp,cap+1,0,0) == 0);
    CHECK(!IO(fwrite,DATA,1,0,fp) && !IO(fwrite,DATA,0,1,fp));
    CHECK(!IO(fwrite,DATA,0x80000000u,2,fp) && !IO(fwrite,UINT32_MAX,1,2,fp));
    fail_growth = 1;
    CHECK(PUT(fp,'?') == UINT32_MAX && IO(fwrite,DATA,1,2,fp) == 0);
    CHECK(e->cap == cap && POS(fp) == cap+1 && e->size == 9);
    fail_growth = 0;
    CHECK(PUT(fp,'!') == '!' && e->cap == cap*2);
    for (uint32_t i = 9; i <= cap; ++i) CHECK(e->data[i] == 0);
    CHECK(IO(fseek,fp,cap*2,0,0) == 0 && IO(fwrite,DATA,1,2,fp) == 2 && e->cap == cap*4);
    CHECK(IO(_fseeki64,fp,UINT32_MAX,0,0) == 0 && PUT(fp,'!') == UINT32_MAX);
    CHECK(IO(_fseeki64,fp,UINT32_MAX,INT32_MAX,0) == 0 && IO(fwrite,DATA,2,1,fp) == 0);
    CHECK(IO(fseek,fp,1,1,0) == UINT32_MAX && e->size == cap*2+2 && e->cap == cap*4);
    CLOSE(fp);
    uint32_t handles[FS_FILE_RG];
    for (unsigned i = 0; i < FS_FILE_RG; ++i) CHECK((handles[i] = open_file("new","rb")));
    CHECK(!open_file("new","w") && !open_file("missing","a") && e->size == cap*2+2);
    for (unsigned i = 0; i < FS_FILE_RG; ++i) CLOSE(handles[i]);
}
static int reject_store, reject_unlink, writes, unlinks;
static char saved[8];
static int store_test(const char *key, const char *src, const uint8_t *data, uint32_t n) {
    CHECK(strstr(key,"dest") && n < sizeof saved);
    ++writes;
    if (reject_store) return 0;
    memcpy(saved,data,n);
    return 1;
}
static int unlink_test(const char *key, const char *src) {
    ++unlinks;
    return !(reject_unlink && strstr(key, "source"));
}
static uint32_t move_file(int replace) {
    strcpy(isaac_g(PATH), "dir/source");
    strcpy(isaac_g(DEST), "dir/dest");
    return call(imp_kernel32__MoveFileExA,PATH,DEST,replace,0);
}
static void rename_test(void) {
    CHECK(isaac_fs_seed("dir/source",(const uint8_t *)"NEW!",4));
    CHECK(isaac_fs_seed("dir/dest",(const uint8_t *)"OLD",3));
    isaac_fs_set_persist_hooks(store_test,unlink_test);
    CHECK(!move_file(0) && isaac_r32(ISAAC_TEB_VA + 0x34u) == 183);
    uint32_t fp = open_file("dir/dest","r");
    CHECK(!move_file(1) && isaac_r32(ISAAC_TEB_VA + 0x34u) == 32 && GET(fp) == 'O');
    CHECK(!writes && !unlinks);
    CLOSE(fp);
    reject_store = 1;
    CHECK(!move_file(1) && writes == 1 && !unlinks);
    reject_store = 0; reject_unlink = 1;
    CHECK(!move_file(1) && writes == 3 && unlinks == 1 && !memcmp(saved,"OLD",3));
    content("dir/source","NEW!",4); content("dir/dest","OLD",3);
    strcpy(isaac_g(PATH),"dir/*");
    memset(isaac_g(DATA),0xff,320);
    uint32_t h = call(imp_kernel32__FindFirstFileA,PATH,DATA,0,0);
    CHECK(h != UINT32_MAX);
    for (int i = 0; i < 2; ++i) {
        if (i) CHECK(call(imp_kernel32__FindNextFileA,h,DATA,0,0));
        CHECK(!isaac_r32(DATA+28));
        CHECK(isaac_r32(DATA+32) == (!strcmp(isaac_g(DATA+44),"dest") ? 3u : 4u));
    }
    reject_unlink = 0;
    fp = open_file("dir/source","r");
    CHECK(move_file(1) && !memcmp(saved,"NEW!",4) && GET(fp) == 'N');
    CHECK(!open_file("dir/source","r"));
    content("dir/dest","NEW!",4);
    CLOSE(fp);
    // A rejected move must not leave a packed mod's read-only bytes copied
    // into memory or disconnect the file from its positional reader.
    isaac_fs_set_lazy_preader(pread_test);
    CHECK(isaac_fs_seed_lazy_ranged("dir/source",4));
    CHECK(isaac_fs_seed_lazy_ranged("dir/dest",3));
    reject_unlink = 1;
    CHECK(!move_file(1));
    fs_entry *a = fs_find("c:/isaac/dir/source"), *b = fs_find("c:/isaac/dir/dest");
    CHECK(a && b && a->lazy && b->lazy && a->ranged && b->ranged && !a->data && !b->data);
    CHECK(a->size == 4 && b->size == 3 && !memcmp(saved,"abc",3));
}
static void browser_rename(void) {
    const char *src = "dir/save.tmp", *dst = "dir/persistentgamedata1.dat";
    CHECK(isaac_fs_seed(src,(const uint8_t *)"NEW!",4));
    CHECK(isaac_fs_seed(dst,(const uint8_t *)"OLD",3));
    strcpy(isaac_g(PATH),src);
    strcpy(isaac_g(DEST),dst);
    EM_ASM({
        globalThis.window = ({
            moves: 0, separate: 0,
            isaacPersistRename: function(a, b, bytes) {
                if (a !== "c:/isaac/dir/save.tmp" || b !== "c:/isaac/dir/persistentgamedata1.dat" ||
                    !(bytes instanceof Uint8Array) || String.fromCharCode(...bytes) !== "NEW!") throw Error("bad rename arguments");
                bytes[0] = 0; // must be a copy, even on rejection
                return ++this.moves === 2;
            },
            isaacPersist: function() { ++this.separate; return false; },
            isaacPersistDelete: function() { ++this.separate; }
        });
    });
    CHECK(!call(imp_kernel32__MoveFileExA,PATH,DEST,1,0));
    CHECK(isaac_r32(ISAAC_TEB_VA + 0x34u) == 5);
    CHECK(!isaac_fs_persisted() && !isaac_fs_unlinked());
    content(src,"NEW!",4); content(dst,"OLD",3);
    CHECK(call(imp_kernel32__MoveFileExA,PATH,DEST,1,0) == 1);
    CHECK(isaac_fs_persisted() == 1 && isaac_fs_unlinked() == 1);
    CHECK(!fs_find("c:/isaac/dir/save.tmp"));
    content(dst,"NEW!",4);
    CHECK(EM_ASM_INT({ return window.moves === 2 && window.separate === 0; }));
    CHECK(!isaac_fs_persist_js(dst,"",(const uint8_t *)"NEW!",4));
    EM_ASM({ window.isaacPersist = function() {}; });
    CHECK(isaac_fs_persist_js(dst,"",NULL,0) == 1);
    EM_ASM({ delete window.isaacPersist; });
    CHECK(isaac_fs_persist_js(dst,"",NULL,0) == 1);
}
`;

const checks = String.raw`
static uint64_t charge(void) {
    uint64_t value;
    memcpy(&value,isaac_g(0xc7f618u),8);
    return value;
}
static uint32_t kage(uint32_t op, uint32_t ptr, uint32_t size) {
    cpu.ESP = ISAAC_STACK_TOP_VA - 256;
    isaac_w32(cpu.ESP, 0x1234);
    isaac_w32(cpu.ESP + 4,size); isaac_w32(cpu.ESP + 8,0);
    cpu.ECX = op | 0x100u;
    cpu.EDX = ptr;
    CHECK(isaac_fast_kage_alloc(&cpu) && cpu.EIP == 0x1234 && cpu.ESP == ISAAC_STACK_TOP_VA - 252);
    return cpu.EAX;
}
static void ownership(void) {
    uint32_t p = kage(0,0,101), q = kage(0,0,201);
    CHECK(p && q && charge() == 310);
    uint32_t plain = isaac_guest_alloc(64);
    isaac_w32(plain,3); /* too small to include the size prefix */
    uint64_t live = g_stat.live;
    kage(1,plain+4,0); kage(1,p+8,0); kage(1,UINT32_MAX,0);
    kage(1,1,0); kage(1,g_arena_hi+8,0);
    CHECK(charge() == 310 && g_stat.live == live);
    uint32_t block = p-4-HDR_BYTES, end = block+blk_size(block)-FTR_BYTES;
    uint32_t footer = isaac_r32(end);
    isaac_w32(end,footer ^ 1u);
    kage(1,p,0);
    CHECK(charge() == 310 && g_stat.live == live);
    isaac_w32(end,footer);
    isaac_w32(p-4,104);
    kage(1,p,0);
    CHECK(charge() == 310 && g_stat.live == live);
    isaac_w32(p-4,105);
    kage(1,p,0); kage(1,p,0);
    CHECK(charge() == 205);
    CHECK(isaac_snd_lazy_record(q,201,"s.wav") && isaac_guest_shrink(q,16));
    kage(1,q,0);
    CHECK(!charge() && !isaac_snd_lazy_pending());
    isaac_guest_free(plain);
    CHECK(!g_stat.live && isaac_heap_free_blocks() == 1);
}
static void inline_kage(void) {
    /* 0x00828ea7 and 0x009592b6 call CRT malloc and charge the prefix
     * themselves. Start near a carry to exercise the full 64-bit debit. */
    const uint64_t base = UINT32_MAX - 3u;
    const uint32_t sizes[] = {8u, 0x28u, 4u, 44u};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
        const uint32_t sz = sizes[i];
        const uint32_t blk = call(imp_api_ms_win_crt_heap__malloc,sz,0,0,0);
        CHECK(blk && isaac_r32(blk-HDR_BYTES+4) == FLAG_USED);
        isaac_w32(blk,sz);
        uint64_t total = base + sz;
        memcpy(isaac_g(0xc7f618u),&total,8);
        const uint32_t frees = g_stat.frees;
        kage(1,blk+4,0);
        CHECK(charge() == base && !g_stat.live && g_stat.frees == frees+1);
        kage(1,blk+4,0);
        CHECK(charge() == base && !g_stat.live && g_stat.frees == frees+1);
    }

    const uint32_t blk = guest_malloc(256), b = blk-HDR_BYTES;
    CHECK(blk && isaac_r32(b+4) == FLAG_USED);
    const uint32_t raw = isaac_r32(b), cap = raw-HDR_BYTES-FTR_BYTES;
    const uint64_t total = base + 256u, live = g_stat.live;
    memcpy(isaac_g(0xc7f618u),&total,8);
    isaac_w32(blk,cap+1);
    kage(1,blk+4,0);
    CHECK(charge() == total && g_stat.live == live);
    isaac_w32(blk,256);
    /* A plausible interior block and prefix, but no preceding block. */
    const uint32_t fake = blk+16;
    isaac_w32(fake-FTR_BYTES,0);
    isaac_w32(fake,MIN_BLOCK);
    isaac_w32(fake+4,FLAG_USED);
    isaac_w32(fake+HDR_BYTES,8);
    isaac_w32(fake+MIN_BLOCK-FTR_BYTES,MIN_BLOCK | FLAG_USED);
    kage(1,fake+HDR_BYTES+4,0);
    CHECK(charge() == total && g_stat.live == live);
    /* A masked size can still agree with the footer. Free must reject
     * the corrupt raw header before debiting the counter. */
    const uint32_t corrupt = g_stat.corrupt;
    isaac_w32(b,raw | 1u);
    kage(1,blk+4,0);
    CHECK(charge() == total && g_stat.live == live && g_stat.corrupt == corrupt + 1u);
    isaac_w32(b,raw);
    CHECK(isaac_snd_lazy_record(blk+4,252,"inline.wav") && isaac_guest_shrink(blk+4,16));
    CHECK(blk_size(b)-HDR_BYTES-FTR_BYTES < 256 && isaac_r32(b+4) == (FLAG_USED | FLAG_LAZY));
    kage(1,blk+4,0);
    CHECK(charge() == base && !g_stat.live && !isaac_snd_lazy_pending());
    CHECK(isaac_heap_free_blocks() == 1);
}
static void kage_single_pass(void) {
    for (unsigned overflow = 0; overflow < 2; ++overflow) {
        const uint32_t reserve = overflow ? guest_malloc(ISAAC_HEAP_SIZE-HDR_BYTES-FTR_BYTES) : 0;
        const uint64_t base = g_stat.live;
        const uint32_t left = guest_malloc(32), p = kage(0,0,41);
        CHECK(p && left && charge() == 45 && g_isaac_ovf_n == overflow);
        watched_block = p - 4u - HDR_BYTES;
        watched_footer = watched_block + blk_size(watched_block) - FTR_BYTES;
        CHECK((watched_block >= g_arena_hi) == overflow);
        const uint32_t prev = isaac_r32(watched_block - FTR_BYTES);
        isaac_w32(watched_block - FTR_BYTES,prev ^ FLAG_USED);
        kage(1,p,0);
        CHECK(charge() == 45 && blk_used(watched_block));
        isaac_w32(watched_block - FTR_BYTES,prev);
        CHECK(guest_free(left) && g_tc_total == 1);
        header_reads = flag_reads = prefix_reads = footer_reads = 0;
        CHECK(kage(1,p,0) == 0);
        CHECK(header_reads == 1 && flag_reads == 1 && prefix_reads == 1 && footer_reads == 1);
        CHECK(!charge() && g_stat.live == base && g_tc_total == 2);
        CHECK(isaac_r32(watched_block + 4u) == FLAG_TCACHE && blk_used(watched_block));
        CHECK(kage(0,0,41) == p && charge() == 45);
        kage(1,p,0);
        tcache_flush();
        CHECK(!charge() && !g_tc_total && !blk_used(left-HDR_BYTES));
        if (reserve) CHECK(guest_free(reserve));
        CHECK(!g_stat.live);
    }
}
static void shrink_test(int overflow) {
    uint32_t reserve = overflow ? isaac_guest_alloc(ISAAC_HEAP_SIZE-HDR_BYTES-FTR_BYTES) : 0;
    uint32_t left = isaac_guest_alloc(40), p = isaac_guest_alloc(4096), right = isaac_guest_alloc(40);
    CHECK(left && p && right && p == left + blk_size(left-8) && right == p + blk_size(p-8));
    CHECK(g_isaac_ovf_n == (unsigned)overflow);
    isaac_guest_free(left); isaac_guest_free(right);
    CHECK(g_tc_total == 2 && !isaac_guest_shrink(right,8));
    CHECK(isaac_snd_lazy_record(p+8,4000,"s.wav"));
    CHECK(isaac_guest_shrink(p+8,16) && g_tc_total == 2);
    uint32_t tail = p-8+blk_size(p-8);
    CHECK(tail + blk_size(tail) == right-8 && isaac_r32(right-12) == blk_size(tail));
    CHECK(isaac_r32(right-4) == FLAG_TCACHE && isaac_r32(left-4) == FLAG_TCACHE);
    CHECK(isaac_guest_alloc(40) == right && isaac_guest_alloc(40) == left);
    isaac_guest_free(left); isaac_guest_free(right);
    tcache_flush();
    uint32_t lo, hi;
    CHECK(heap_region(p,&lo,&hi) && tail+blk_size(tail) == hi);
    CHECK(isaac_r32(hi-FTR_BYTES) == hi-tail && isaac_snd_lazy_pending() == 1);
    isaac_guest_free(p);
    CHECK(!isaac_snd_lazy_pending() && blk_size(lo) == hi-lo && !blk_used(lo));
    if (reserve) isaac_guest_free(reserve);
    CHECK(!g_stat.live && g_isaac_ovf_n == (unsigned)overflow);
}
enum {
    SHADER = 0x1800000, SLOTS = SHADER+256, KEY = SHADER+2048, STORED = KEY+128,
    OTHER = STORED+128, VERSIONS = OTHER+128, OLD = VERSIONS+68, LAST = OLD+64,
    IDS = LAST+64, LITERAL = ISAAC_RDATA_VA+0x2000
};
static void uniform_call(int handled, unsigned scans) {
    CpuState actual = cpu, expected = cpu;
    void *snapshot = isaac_fast_shader_uniform_snapshot(&cpu);
    CHECK(snapshot);
    name_scans = 0;
    CHECK(isaac_fast_shader_uniform(&actual) == handled);
    CHECK(name_scans == scans);
    if (handled) {
        expected.EAX = isaac_r32(DATA+4);
        expected.EDX = DATA+8;
        expected.ECX = isaac_r32(0xbf93b4u) ^ ((cpu.ESP-12u) & ~7u);
        expected.CF = expected.AF = expected.SF = expected.OF = 0;
        expected.PF = expected.ZF = 1;
        expected.EIP = 0x4321;
        expected.ESP += 20;
    }
    CHECK(!memcmp(&actual,&expected,sizeof actual));
    CHECK(isaac_fast_shader_uniform_verify(snapshot,0));
    free(snapshot);
}
static void uniform_cache(void) {
    setenv("ISAAC_FASTPATH_VERIFY","1",1);
    CHECK(isaac_fastpath_mode() == 2);
    cpu.ESP = ISAAC_STACK_TOP_VA-256;
    cpu.FS_OFFSET = ISAAC_TEB_VA;
    cpu.ECX = SHADER;
    isaac_w32(cpu.ESP,0x4321); isaac_w32(cpu.ESP+4,KEY);
    isaac_w32(cpu.ESP+8,9); isaac_w32(cpu.ESP+12,DATA);
    isaac_w32(0xbf93b4u,0xdeadbeef);
    strcpy(isaac_g(KEY),"TintColor");
    strcpy(isaac_g(STORED),"TintColor");
    strcpy(isaac_g(OTHER),"Offset");
    isaac_w32(SHADER+0x34,SLOTS); isaac_w32(SHADER+0x38,SLOTS+72);
    isaac_w32(SHADER+0x40,IDS); isaac_w32(SHADER+0x44,IDS+12);
    isaac_w32(IDS+8,1);
    isaac_w32(VERSIONS,OLD); isaac_w32(VERSIONS+4,LAST);
    isaac_w32(OLD-4,8); isaac_w32(LAST-4,8);
    isaac_w32(DATA,0x80000000); isaac_w32(DATA+4,0x7fc00421);
    memcpy(isaac_g(LAST),isaac_g(DATA),8);
    const uint32_t target = SLOTS+48;
    for (uint32_t p = SLOTS; p <= target; p += 24) {
        isaac_w32(p,p == target ? STORED : OTHER);
        isaac_w32(p+4,1); isaac_w32(p+8,8);
        isaac_w32(p+12,VERSIONS); isaac_w32(p+16,VERSIONS+(p == target ? 8 : 4));
    }
    uniform_call(1,1); uniform_call(1,0); /* copied key, warm hit */
    isaac_w32(target+16,VERSIONS+4);
    uniform_call(0,0); /* same slot, changed latest version */
    isaac_w32(target+16,VERSIONS+8);
    isaac_w32(DATA+4,0x7fc00422);
    uniform_call(0,0); /* incoming width wins over slot type */
    isaac_w32(DATA+4,0x7fc00421);
    isaac_w32(target+4,0x101);
    uniform_call(0,1); /* inactive, no later match */
    isaac_w32(target+4,1);
    strcpy(isaac_g(STORED),"TintColon");
    uniform_call(0,1); /* identical prefix at same pointer */
    strcpy(isaac_g(KEY),"TintColon");
    uniform_call(1,0);
    strcpy(isaac_g(KEY),"TintColonX"); strcpy(isaac_g(STORED),"TintColonY");
    uniform_call(0,1); /* both old terminators overwritten */
    strcpy(isaac_g(STORED),"TintColonX");
    uniform_call(1,1); uniform_call(1,0);
    isaac_w32(SLOTS,KEY);
    uniform_call(0,1); /* an earlier duplicate now selects OLD */
    isaac_w32(SLOTS+4,0);
    uniform_call(1,1); /* inactive duplicate, target is first active again */
    isaac_w32(SLOTS,OTHER);
    uniform_call(1,0);
    strcpy(isaac_g(OTHER),"TintColonY");
    uniform_call(1,0); /* same first eight bytes, different suffix */
    strcpy(isaac_g(OTHER),"TintColonX");
    isaac_w32(SLOTS+4,1);
    uniform_call(0,1); /* earlier matching suffix is now active */
    strcpy(isaac_g(OTHER),"Offset");
    uniform_call(1,1);
    /* A shortened key can leave different bytes after the new NUL in
     * an earlier active row. Those bytes cannot distinguish the names. */
    strcpy(isaac_g(KEY),"Ti"); strcpy(isaac_g(STORED),"Ti"); strcpy(isaac_g(OTHER),"Ti");
    uniform_call(0,1);
    strcpy(isaac_g(KEY),"TintColonX"); strcpy(isaac_g(STORED),"TintColonX");
    strcpy(isaac_g(OTHER),"Offset");
    uniform_call(1,1);
    isaac_w32(SHADER+0x34,SLOTS+24);
    uniform_call(1,1); /* changed begin, target still in range */
    memcpy(isaac_g(target+24),isaac_g(target),24);
    isaac_w32(SHADER+0x38,target+48);
    uniform_call(1,1); /* changed end */
    isaac_w32(target,OTHER);
    uniform_call(1,1); uniform_call(1,0); /* moved to last slot */
    isaac_w32(SHADER+0x38,target+24);
    uniform_call(0,1);
    strcpy(isaac_g(LITERAL),"Literal");
    isaac_w32(cpu.ESP+4,LITERAL); isaac_w32(target,LITERAL);
    uniform_call(1,1); uniform_call(1,0);
    isaac_w32(target,OTHER);
    uniform_call(0,1); /* pointer-equal literal was replaced */
    /* Two keys with identical low 16 bits collide in the direct map. */
    const uint32_t alias = KEY+0x10000;
    strcpy(isaac_g(alias),"TintColonX");
    isaac_w32(target,STORED); isaac_w32(cpu.ESP+4,KEY);
    uniform_call(1,1); uniform_call(1,0);
    isaac_w32(cpu.ESP+4,alias);
    uniform_call(1,1); uniform_call(1,0);
    isaac_w32(cpu.ESP+4,KEY);
    uniform_call(1,1);
    /* An invalid earlier name, even inactive, must force the lift. */
    isaac_w32(SLOTS+24,0); isaac_w32(SLOTS+28,0);
    CpuState actual = cpu;
    CHECK(!isaac_fast_shader_uniform(&actual) && !memcmp(&actual,&cpu,sizeof cpu));
}
static void collectible_ids(void) {
    enum { PLAYER = 0x1800000, MGR = 0x1900000, CONFIG = 0x1a00000, COUNTS = CONFIG+8192 };
    const int exceptions[] = {3,9,59,118,153,182,224,231,257,305,313,327,328,330,570,596};
    isaac_w32(0xc7169cu,MGR);
    isaac_w32(MGR+0x2a404,CONFIG); isaac_w32(MGR+0x2a408,CONFIG+4096);
    isaac_w32(PLAYER+0x16c8,COUNTS); isaac_w32(PLAYER+0x16cc,COUNTS+4096);
    for (int id = 1; id < 1024; ++id) {
        int special = 0;
        for (unsigned j = 0; j < sizeof exceptions/sizeof *exceptions; ++j)
            special |= id == exceptions[j];
        isaac_w32(CONFIG+4*id,CONFIG);
        isaac_w32(COUNTS+4*id,id & 1);
        CHECK(isaac_fast_has_collectible(PLAYER,id,0) == (special ? -1 : (id & 1)));
        CHECK(isaac_fast_has_collectible(PLAYER,id,1) == (id & 1));
    }
    CHECK(isaac_fast_has_collectible(PLAYER,0,0) == -1);
    CHECK(isaac_fast_has_collectible(PLAYER,1024,0) == 0);
}
static void batch_texture(void) {
    enum { BATCH = 0x1800000, TEX = BATCH+128, SENT = TEX+128, NODE = SENT+64,
           HANDLE = NODE+64, VT = HANDLE+64, MUTEX = VT+64, CS = MUTEX+64, SH = CS+64 };
    isaac_w32(0xc37988,SENT); isaac_w32(0xc3798c,1);
    isaac_w32(SENT+4,NODE); isaac_w32(NODE,SENT);
    isaac_w32(TEX+0x48,42); isaac_w32(NODE+0x10,42);
    isaac_w32(NODE+0x14,TEX); isaac_w32(NODE+0x18,HANDLE);
    isaac_w32(HANDLE,VT); isaac_w16(HANDLE+4,3);
    isaac_w32(VT+4,0x40c6b0); isaac_w32(VT+8,0x40c690); isaac_w32(VT+12,0x40c630);
    isaac_w32(HANDLE+8,MUTEX); isaac_w32(HANDLE+12,1); isaac_w32(HANDLE+16,CS);
    isaac_w32(MUTEX+12,0xa157f0); isaac_w32(MUTEX+16,0xa159a0);
    isaac_w32(0xc379b8,SH);
    isaac_w32(SH+0x40,DATA); isaac_w32(SH+0x44,DATA+8);
    isaac_w32(BATCH+0x28,DEST); isaac_w32(BATCH+0x30,DEST+4);
    CHECK(!isaac_fast_a66e30(BATCH,TEX) && !locks && isaac_r16(HANDLE+4) == 3);
    isaac_w32(BATCH+0x30,DEST+8);
    CHECK(isaac_fast_a66e30(BATCH,TEX) && locks == 2 && isaac_r16(HANDLE+4) == 4);
    CHECK(isaac_r32(BATCH+8) == TEX && isaac_r32(BATCH+12) == HANDLE);
    isaac_w32(DATA+4,0xabcdef);
    CHECK(isaac_fast_a66e30(BATCH,TEX) && locks == 3 && isaac_r16(HANDLE+4) == 4);
    CHECK(isaac_r32(DEST+4) == 0xabcdef && isaac_r32(BATCH+0x2c) == DEST+8);
    isaac_w32(CS+0x18,1);
    CHECK(!isaac_fast_a66e30(BATCH,TEX) && locks == 3);
    CHECK(!isaac_fast_sp_assign(BATCH+8,ISAAC_GUEST_LIMIT_VA-4));
    CHECK(!isaac_fast_a66e30(BATCH,0) && !isaac_fast_a66e30(ISAAC_GUEST_LIMIT_VA-8,TEX));
}
static void audio_index(void) {
    uint32_t buf[1800], source[150];
    for (unsigned i = 0; i < 1800; ++i) {
        buf[i] = buf_new()->id;
        if (i < 150) source[i] = src_new()->id;
    }
    CHECK(!g_buf_index.overflow && !g_src_index.overflow);
    for (unsigned i = 0; i < 1800; ++i) {
        CHECK(buf_find(buf[i]) == &g_buf[i] && !buf_find(buf[i] + 1) && !src_find(buf[i]));
        if (i < 150) CHECK(src_find(source[i]) == &g_src[i] && !buf_find(source[i]));
    }
    for (unsigned i = 0; i < 1800; i += 3) {
        isaac_w32(DATA,buf[i]);
        isaac_audio_delete_buffers(1,DATA);
        CHECK(!buf_find(buf[i]));
        if (i < 150) {
            isaac_w32(DATA,source[i]);
            isaac_audio_delete_sources(1,DATA);
            CHECK(!src_find(source[i]));
        }
    }
    for (unsigned i = 0; i < g_nbuf; ++i) CHECK(buf_find(g_buf[i].id) == &g_buf[i]);
    for (unsigned i = 0; i < g_nsrc; ++i) CHECK(src_find(g_src[i].id) == &g_src[i]);
    // Exceed the probe budget and leave a hole before a displaced object.
    uint32_t collisions[12];
    for (unsigned i = 0; i < 12; ++i) {
        g_next_token += 4096u*16u-16u;
        collisions[i] = buf_new()->id;
    }
    CHECK(g_buf_index.overflow > 0);
    g_next_token = collisions[11] - 16u;
    CHECK(src_new()->id != collisions[11]); /* still live outside the hash table */
    isaac_w32(DATA,collisions[1]); isaac_audio_delete_buffers(1,DATA);
    for (unsigned i = 0; i < 12; ++i) CHECK((buf_find(collisions[i]) != NULL) == (i != 1));
    while (g_nbuf) {
        isaac_w32(DATA,g_buf[0].id); isaac_audio_delete_buffers(1,DATA);
    }
    CHECK(!g_buf_index.overflow);
}
static void audio_wrap(void) {
    g_next_token = 0;
    CHECK(buf_new()->id == 16 && src_new()->id == 32);
    g_next_token = UINT32_MAX - 31u;
    isaac_audio_gen_buffers(1,DATA);
    CHECK(isaac_r32(DATA) == UINT32_MAX - 15u);
    isaac_audio_gen_sources(1,DATA);
    CHECK(isaac_r32(DATA) == 48);
    g_next_token = UINT32_MAX - 15u;
    isaac_audio_gen_buffers(1,DATA);
    CHECK(isaac_r32(DATA) == 64);
    CHECK(g_nbuf == 3 && g_nsrc == 2);
    CHECK(buf_find(16) == &g_buf[0] && src_find(32) == &g_src[0]);
    CHECK(src_find(48) == &g_src[1] && buf_find(64) == &g_buf[2]);
    CHECK(!src_find(0) && !buf_find(0));
}
static void audio_clock(void) {
    uint32_t b = buf_new()->id, s = src_new()->id;
    isaac_audio_buffer_data(b,AL_FORMAT_MONO16,DATA,2000,1000);
    isaac_audio_source_i(s,AL_BUFFER,b);
    isaac_audio_play(s);
    isaac_audio_clock_seed(0);
    clock_ms = 250;
    CHECK(isaac_audio_get_source_i(s,AL_SAMPLE_OFFSET) == 250);
    clock_ms = 500;
    CHECK(isaac_audio_get_source_f(s,AL_SEC_OFFSET) == 0.5f);
    clock_ms = 750;
    CHECK(isaac_audio_get_source_i(s,AL_BYTE_OFFSET) == 1500);
    clock_ms = 1001;
    CHECK(!isaac_audio_get_source_f(s,AL_SEC_OFFSET) && src_find(s)->state == AL_STOPPED);
    s = src_new()->id;
    for (unsigned i = 0; i < AL_MAX_QUEUE+2; ++i) isaac_w32(DATA+4*i,b);
    isaac_audio_queue(s,AL_MAX_QUEUE,DATA);
    CHECK(g_stat_queue_full == 1 && !g_stat_queue_dropped);
    isaac_audio_queue(s,2,DATA);
    CHECK(g_stat_queue_dropped == 2 && src_find(s)->qn == AL_MAX_QUEUE);
    isaac_audio_play(s);
    clock_ms += 1250;
    CHECK(isaac_audio_get_source_i(s,AL_SAMPLE_OFFSET) == 250 && src_find(s)->processed == 1);
    isaac_audio_queue(s,1,DATA);
    CHECK(g_stat_queue_full == 2 && g_stat_queue_dropped == 2 && !src_find(s)->processed);
}
static unsigned nested, uploads;
static const uint8_t *outer;
static void upload(uint32_t target,uint32_t level,uint32_t ifmt,uint32_t w,uint32_t h,
                   uint32_t border,uint32_t fmt,uint32_t type,uint32_t y,uint32_t rows,const uint8_t *px) {
    if (!px) return;
    CHECK(rows == 8 && w == 128);
    if (nested) {
        CHECK(px != outer && px[0] == 17 && px[4095] == 17);
        if (!y) isaac_lazy_scratch_reset();
    } else {
        CHECK(px[0] == 9 && px[4095] == 9);
        if (!uploads++ && isaac_lazy_tex_pending(2)) {
            outer = px; nested = 1;
            CHECK(!isaac_lazy_tex_materialize(1,upload));
            CHECK(isaac_lazy_tex_materialize(2,upload));
            nested = 0;
            CHECK(px[0] == 9 && px[4095] == 9);
        }
    }
}
static void defer(uint32_t name, uint8_t v) {
    static uint8_t pixels[65536];
    memset(pixels,v,sizeof pixels);
    CHECK(isaac_lazy_tex_defer(name,LAZY_TEXTURE_2D,0,LAZY_RGBA,128,128,0,LAZY_RGBA,LAZY_UBYTE,pixels));
}
static void textures(void) {
    g_lazy_low_ram = 0; CHECK(lazy_band_bytes() == 4194304);
    g_lazy_low_ram = 1; CHECK(lazy_band_bytes() == 1048576);
    g_lazy_low_ram = 2; CHECK(lazy_band_bytes() == 524288);
    isaac_lazy_set_band(4096);
    defer(1,9); defer(2,17);
    CHECK(isaac_lazy_tex_materialize(1,upload));
    CHECK(!g_lazy_scratch && !g_lazy_pending && uploads == 16 && g_lazy_materialized == 2);
    defer(3,9); CHECK(isaac_lazy_tex_materialize(3,upload));
    uint8_t *last = g_lazy_scratch;
    CHECK(last && g_lazy_scratch_cap == 4096);
    defer(4,9); CHECK(isaac_lazy_tex_materialize(4,upload) && g_lazy_scratch == last);
    isaac_gl_lazy_on_floor(1);
    CHECK(!g_lazy_scratch);
    defer(5,9); CHECK(isaac_lazy_tex_materialize(5,upload));
    g_quad_ibo[0] = 7; g_quad_ibo[1] = 8; g_quad_quads[0] = g_quad_quads[1] = 20;
    g_quad_pat_set = 1; g_quad_pat[2] = 3;
    isaac_gl_reset_state();
    CHECK(!g_lazy_scratch && !g_quad_pat_set && !g_quad_pat[2]);
    CHECK(!g_quad_ibo[0] && !g_quad_ibo[1] && !g_quad_quads[0] && !g_quad_quads[1]);
    tex_note_image(5,2,GL_RGB,GL_UNSIGNED_BYTE);
    tex_note_image(5,2,GL_RGBA,GL_UNSIGNED_BYTE);
    tex_note_image(5,2,GL_LUMINANCE,GL_UNSIGNED_BYTE);
    tex_note_image(5,2,GL_ALPHA,GL_UNSIGNED_BYTE);
    tex_note_image(5,2,GL_LUMINANCE_ALPHA,GL_UNSIGNED_BYTE);
    CHECK(isaac_gl_tex_image_bytes() == 110 && g_tex_rgba_bytes == 200 && !g_tex_upload_bytes);
    CHECK(tex_bpp(GL_RGB,GL_UNSIGNED_SHORT_5_6_5) == 2 && tex_bpp(GL_RG,GL_FLOAT) == 8);
    static uint8_t px[1024*1024*3];
    g_gl_low_ram = 2;
    g_tex_band_mode = 1;
    tex_upload(GL_TEXTURE_2D,0,GL_RGB,1024,1024,0,GL_RGB,GL_UNSIGNED_BYTE,px);
    CHECK(g_tex_banded == 1 && g_tex_bands == 7 && g_tex_upload_bytes == sizeof px && transferred_rows == 1024);
    lazy_upload(GL_TEXTURE_2D,0,GL_RGBA,32,32,0,GL_RGBA,GL_UNSIGNED_BYTE,0,0,NULL);
    CHECK(g_tex_upload_bytes == sizeof px);
    lazy_upload(GL_TEXTURE_2D,0,GL_RGBA,32,32,0,GL_RGBA,GL_UNSIGNED_BYTE,0,8,px);
    CHECK(g_tex_upload_bytes == sizeof px + 1024 && isaac_gl_tex_image_bytes() == 110 && transferred_rows == 1032);
    CHECK(!g_tex_uploads); /* materializing bands does not count as a new guest upload */
}
static void mmx(void) {
    const uint32_t counts[] = {0,1,7,15,16,31,63,64,65,128,0x10000,UINT32_MAX};
    uint32_t a = 0x80017fffu;
    for (int i = 0; i < 1024; ++i) {
        for (unsigned j = 0; j < sizeof counts/sizeof *counts; ++j) {
            uint32_t n = counts[j];
            CHECK(recomp_other_psraw(&cpu,a,n) == (uint32_t)recomp_other64_psraw(&cpu,a,n));
            CHECK(recomp_other_psllw(&cpu,a,n) == (uint32_t)recomp_other64_psllw(&cpu,a,n));
        }
        a = a*1664525u + 1013904223u;
    }
    CHECK(recomp_other_psubusw(&cpu,0xffff0000,0x0001ffff) == 0xfffe0000);
    CHECK(recomp_other_psubusw(&cpu,0x0000ffff,0xffff0000) == 0x0000ffff);
}
int main(int argc, char **argv) {
    CHECK(argc == 2);
    if (!strcmp(argv[1],"pushback")) pushback();
    else if (!strcmp(argv[1],"archives")) archives();
    else if (!strcmp(argv[1],"files")) files();
    else if (!strcmp(argv[1],"rename")) rename_test();
    else if (!strcmp(argv[1],"browser-rename")) browser_rename();
    else if (!strcmp(argv[1],"ownership")) ownership();
    else if (!strcmp(argv[1],"inline-kage")) inline_kage();
    else if (!strcmp(argv[1],"single-pass")) kage_single_pass();
    else if (!strcmp(argv[1],"uniform")) uniform_cache();
    else if (!strcmp(argv[1],"collectible")) collectible_ids();
    else if (!strcmp(argv[1],"batch")) batch_texture();
    else if (!strcmp(argv[1],"shrink")) shrink_test(0);
    else if (!strcmp(argv[1],"overflow")) shrink_test(1);
    else if (!strcmp(argv[1],"index")) audio_index();
    else if (!strcmp(argv[1],"audio-wrap")) audio_wrap();
    else if (!strcmp(argv[1],"clock")) audio_clock();
    else if (!strcmp(argv[1],"textures")) textures();
    else if (!strcmp(argv[1],"mmx")) mmx();
    else if (!strncmp(argv[1],"gate",4)) {
        if (argv[1][4]) setenv("ISAAC_SKIPWAIT",argv[1]+4,1);
        else unsetenv("ISAAC_SKIPWAIT");
        CHECK(gate_wait_mode() == (argv[1][4] ? atoi(argv[1]+4) : 4));
    } else return 1;
    puts("passed");
    return 0;
}
`;

const build = String.raw`
import sys, subprocess
from pathlib import Path
root, temp = map(Path, sys.argv[1:])
sys.path.insert(0,str(root / "scripts/recomp/lift"))
from build_boot import ensure_emsdk_env, find_emcc
ensure_emsdk_env()
emcc = find_emcc()
if not emcc: sys.exit("emcc required")
host = root / "scripts/recomp/host"
cmd = [emcc, str(temp/"probe.c"), "-std=gnu11", "-O2", "-Wall", "-Wextra",
       "-Werror", "-Wno-unused-parameter", "-msimd128", "-I", str(host/"src"),
       "-I", str(host/"include"), "-I", str(host/"generated"), "-sENVIRONMENT=node",
       "-sGLOBAL_BASE=117440512", "-sINITIAL_MEMORY=134217728", "-sSTACK_SIZE=1048576",
       "-sALLOW_MEMORY_GROWTH=1", "-sEXIT_RUNTIME=1", "-o", str(temp/"probe.cjs")]
if emcc.endswith(".py"): cmd.insert(0, sys.executable)
sys.exit(subprocess.call(cmd))
`;

const scratch = join(root, 'output/decomp/_scratch');
mkdirSync(scratch, {recursive: true});
const temp = mkdtempSync(join(scratch, 'host44-'));
after(() => rmSync(temp, { recursive: true, force: true }));

function run(exe, args) {
  const result = spawnSync(exe, args, { encoding: 'utf8', cwd: root, timeout: 120000 });
  assert.equal(result.status, 0, result.error?.message ?? result.stderr + result.stdout);
  return result.stdout;
}

test('compiled Wasm host behavior', async t => {
  const rt = readFileSync(join(root,'scripts/recomp/lift/recomp_rt.c'), 'utf8');
  const code = [fixture,
    // Isolate self-contained routines from web and generated-state dependencies.
    span(src('host_gl_webgl'), '#define TEX_BAND_BYTES ', '#include <emscripten.h>'),
    '#define glTexImage2D(...) ((void)0)\n#define glTexSubImage2D(t,l,x,y,w,h,...) (transferred_rows += (h))',
    span(src('host_gl_webgl'), 'static void tex_upload(', '/* the 2D texture bound'),
    span(src('host_shims_win'), 'static int gate_wait_mode(', 'static void gate_wait('),
    span(rt, 'static __inline int16_t rc_sat16(', '#undef RC_W16'),
    checks].join('\n');
  writeFileSync(join(temp, 'probe.c'), code);
  run(process.env.PYTHON || (process.platform === 'win32' ? 'python' : 'python3'), ['-B', '-c', build, root, temp]);
  const cases = {
    pushback: 'one-byte pushback per readable handle, partial reads, seek and close',
    archives: 'read failures preserve positions, lazy archives stay intact, ranged r+ copies in',
    files: 'open failure rollback, append on every write, sparse growth, EOF and overflow',
    rename: 'replacement flags, sharing violations, persistence rollback and ANSI find sizes',
    'browser-rename': 'MoveFileExA rolls back a browser refusal and never sends separate write/delete calls',
    ownership: 'KAGE rejects undersized, interior, corrupt and repeated frees, charges lazy stubs exactly once',
    'inline-kage': 'inlined KAGE malloc prefixes free once, including lazy stubs, with no debit on rejection',
    'single-pass': 'KAGE reads block metadata once, validates cached predecessors and reuses arena and overflow blocks',
    uniform: 'uniform lookup hits, misses, mutation, duplicates and vector changes preserve CPU and version history',
    collectible: 'all collectible IDs through 1023 preserve exception and ignore-modifier results',
    batch: 'texture cache hits still check capacity, handle and mutex state before updating the batch',
    shrink: 'cached neighbors survive a sound shrink and coalesce on flush',
    overflow: 'the same shrink and coalescing within an overflow segment',
    index: 'OpenAL lookup across growth, hash collisions, overflow, deletion and moved slots',
    'audio-wrap': 'OpenAL handles wrap past zero and live buffers and sources without replacing their mappings',
    clock: 'offset polls refresh the audio clock and queue saturation is counted',
    textures: 'nested lazy materialization, tier budgets, reset, quad lifetime and true texel sizes',
    mmx: 'packed shifts use whole counts and unsigned differences saturate by lane',
  };
  for (const [name, title] of Object.entries(cases)) {
    await t.test(title, () => assert.match(run(process.execPath, [join(temp,'probe.cjs'),name]), /passed/));
  }
  await t.test('default and explicit ISAAC_SKIPWAIT values in separate processes', () => {
    for (const mode of ['', 0, 1, 2, 3, 4])
      assert.match(run(process.execPath,[join(temp,'probe.cjs'),'gate' + mode]), /passed/);
  });
});

test('WebAudio one-shot completion is shared and a stale event cannot clear the replacement', () => {
  const web = src('host_audio_web');
  function invoke(name, args) {
    const fn = span(web, 'EM_JS(void, isaac_audio_js_' + name + ',', '\n});');
    return new Function('Module', ...args, fn.slice(fn.indexOf('{') + 1));
  }
  const ctx = {
    state: 'running',
    createGain: () => ({connect() {}, gain: {}}),
    createBufferSource: () => ({
      playbackRate: {}, connect() {}, start() {}, stop() {},
      disconnect() { this.detached = true; },
    }),
  };
  const a = {ctx, master: {}};
  const module = {isaacAudio: a};
  invoke('init',['trace','max_lead'])(module,0,1);
  const play = invoke('play',['src','buffer','gain','pitch','looping','streaming','head','offset_sec']);
  const ab = { duration: 1 };
  a.buffers.set(1,ab);
  const start = () => play(module,42,1,1,1,0,0,0,0);
  start();
  const source = a.sources.get(42);
  const first = source.node;
  const handler = first.onended;
  start();
  const second = source.node;
  assert.notEqual(first, second);
  assert.equal(first.detached, true);
  assert.equal(first._isaacSource, null);
  assert.equal(second.buffer, ab);
  assert.equal(second.onended, handler);
  handler.call(first);
  assert.equal(source.node, second);
  second.onended();
  assert.equal(source.node, null);
  assert.equal(second.onended, null);
  assert.equal(second._isaacSource, null);
  assert.equal(second.detached, true);
  const broken = ctx.createBufferSource();
  broken.start = () => { throw new Error('context closed'); };
  ctx.createBufferSource = () => broken;
  start();
  assert.equal(broken.detached, true);
  assert.equal(broken._isaacSource, null);
  assert.equal(source.node, null);
});
