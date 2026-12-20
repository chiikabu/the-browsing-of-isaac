/* host_audio_web.c -- the WEB build's audio backend: WebAudio.
 *
 * host_audio.c owns the OpenAL object model and its timing; this file is the
 * part that makes it audible, and it compiles only with -DISAAC_WEB=1
 * (build_boot.py --web), exactly like host_gl_webgl.c. The node profile links
 * host_audio.c's weak no-op hooks instead and runs silent, which is what a
 * headless run wants.
 *
 * The mapping. An AL buffer becomes an AudioBuffer: the guest hands over
 * interleaved PCM (8- or 16-bit, mono or stereo) and it is de-interleaved into
 * the float channels WebAudio wants. An AL source becomes one GainNode that
 * lives as long as the source and feeds the master GainNode (-> destination;
 * the page taps the master for its level meter). What plays through that gain
 * depends on the source's kind:
 *
 *   static     one AudioBufferSourceNode per play (a BufferSource is
 *              single-use): loop, playbackRate, start(0, offset).
 *   streaming  the queue, as a CHAIN of AudioBufferSourceNodes each started at
 *              the exact AudioContext time the previous one ends. Round 36:
 *              the old backend made one node for the buffer current at
 *              alSourcePlay and nothing else, and the engine starts its music
 *              stream with an EMPTY queue (play first, then four 64 KB chunks,
 *              then one per processed chunk), so the music never had a node
 *              at all. Now every alSourceQueueBuffers appends an entry; a play
 *              schedules the entries from the head the model names; a chunk
 *              queued while the stream plays is scheduled at the chain's end;
 *              an unqueue drops bookkeeping only (the node plays out); a stop
 *              cancels the chain and a later play re-schedules from the head.
 *
 * Two browser realities this has to respect:
 *   - An AudioContext starts suspended until a user gesture. resume() is
 *     asked for on every play; while the context is not running, stream
 *     chunks are left pending (the model has already retired them on the
 *     wall clock, so the game unqueues them and moves on) and the
 *     statechange handler schedules whatever is still pending when the
 *     context resumes -- the music picks up at the game's CURRENT position
 *     instead of replaying a backlog. A chain that has drifted more than
 *     ISAAC_AUDIO_MAX_LEAD seconds ahead of the context clock is trimmed for
 *     the same reason.
 *   - Nothing here may throw into the guest. Every entry point swallows its
 *     own errors: silence is a bad outcome, a trap in the middle of a lifted
 *     call is a worse one.
 *
 * ISAAC_AUDIO_TRACE=1 (the same switch as the model's trace) logs the
 * context, every scheduled node with its start time and duration on the
 * AudioContext clock, every stop/trim, and the resume replays. The lines go
 * through err(), which is the page's printErr: they land in the PAGE log
 * (web-run.log's page section, drive_audio.mjs's page.log), while the
 * model's isaac_log lines are console.warn (the console section); the two
 * carry their own clocks (model ms, AudioContext seconds).
 *
 * The bodies below are plain JS inside EM_JS; tests/recomp-audio.test.js
 * extracts them from this file and runs them in node against a fake
 * AudioContext, so keep each body self-contained (helpers hang off the
 * Module.isaacAudio object built in isaac_audio_js_init).
 */

#ifdef ISAAC_WEB
#include "isaac_host.h"

#include <emscripten.h>
#include <stdint.h>
#include <stdlib.h>

int isaac_audio_trace_on(void);

/* The backend state and its helpers. Built once, before the first buffer. */
EM_JS(void, isaac_audio_js_init, (int trace, double max_lead), {
  try {
    var A = Module.isaacAudio;
    if (A && A.ensureContext) { A.trace = !!trace; return; }
    /* the shipping page (play.mjs) makes Module.isaacAudio = { ctx, buffers,
     * sources } inside its Play click, so the context is born in a user
     * gesture; adopt whatever is there and add the rest */
    if (!A) A = Module.isaacAudio = {};
    A.ctx = A.ctx || null;
    A.master = A.master || null;
    A.buffers = A.buffers || new Map();
    A.sources = A.sources || new Map();
    A.streaming = new Set();
    /* A.buffers owns just the current immutable upload per AL id. Compare
     * content only on same-shape SFX reuploads, never on stream refills.
     * The scratch pointer is reused and is not a buffer version. */
    A.staticCandidate = function (id, channels, frames, freq) {
      var ab = A.buffers.get(id);
      return ab && !A.streaming.has(id) && ab.numberOfChannels === channels &&
        ab.length === frames && ab.sampleRate === freq ? ab : null;
    };
    A.sameChannel = function (ab, c, samples) {
      var old = ab.getChannelData(c);
      for (var i = 0; i < old.length; i++)
        if (!Object.is(old[i], samples[i])) return false;
      return true;
    };
    A.trace = !!trace;
    A.maxLead = max_lead > 0 ? max_lead : 3.0;
    A.played = 0; A.scheduled = 0; A.trimmed = 0; A.deferred = 0; A.resumed = 0;
    A.log = function (msg) { if (A.trace) err("[isaac][audio-web] t=" + (A.ctx ? A.ctx.currentTime.toFixed(3) : "-") + " " + msg); };
    A.ensureContext = function () {
      if (A.master) return true;
      if (!A.ctx) {
        var C = window.AudioContext || window.webkitAudioContext;
        if (!C) return false;
        A.ctx = new C();
      }
      A.master = A.ctx.createGain();
      A.master.connect(A.ctx.destination);
      A.ctx.addEventListener("statechange", function () {
        if (A.trace) A.log("context " + A.ctx.state);
        if (A.ctx.state === "running") A.resumeAll();
      });
      if (A.trace) A.log("context ready: " + A.ctx.sampleRate + " Hz, " + A.ctx.state);
      if (typeof Module.isaacAudioReady === "function") { try { Module.isaacAudioReady(A); } catch (e) {} }
      return true;
    };
    A.resume = function () { try { if (A.ctx && A.ctx.state === "suspended") A.ctx.resume(); } catch (e) {} };
    /* the per-source record: its gain node, the static node, the queue */
    A.source = function (src) {
      var s = A.sources.get(src);
      if (!s) {
        s = { id: src, gain: A.ctx.createGain(), node: null, entries: [], next: 0, playing: false, rate: 1, kind: "static" };
        s.gain.connect(A.master);
        A.sources.set(src, s);
      }
      return s;
    };
    A.staticEnded = function () {
      var s = this._isaacSource;
      this._isaacSource = null;
      this.onended = null;
      try { this.disconnect(); } catch (x) {}
      if (s && s.node === this) s.node = null;
    };
    /* schedule one queue entry at the chain's end (or now, whichever is later) */
    A.schedule = function (s, e, offset) {
      if (!e.ab) { e.pendingOffset = 0; e.done = true; return; }
      /* The guest can unqueue the old head or replay from a different head
       * while suspended. Keep the requested position on this entry only. */
      e.pendingOffset = offset > 0 && offset < e.ab.duration ? offset : 0;
      if (A.ctx.state !== "running") { A.deferred++; return; }     /* pending until the context runs */
      /* If the context just transitioned to running before statechange fired
       * resumeAll(), drain any earlier deferred chunks in strict FIFO order. */
      for (var pi = 0; pi < s.entries.length; pi++) {
        var pe = s.entries[pi];
        if (pe === e) break;
        if (!pe.node && !pe.done) A.schedule(s, pe, pe.pendingOffset);
      }
      var now = A.ctx.currentTime;
      var at = s.next > now ? s.next : now;
      if (at - now > A.maxLead) { A.trim(s, now); at = s.next > now ? s.next : now; }
      var node = A.ctx.createBufferSource();
      node.buffer = e.ab;
      node.playbackRate.value = s.rate;
      node.connect(s.gain);
      node.onended = function () {
        node.onended = null;
        try { node.disconnect(); } catch (x) {}
        if (e.node === node) { e.node = null; e.done = true; }
      };
      var off = e.pendingOffset;
      try { node.start(at, off); }
      catch (x) { node.onended = null; try { node.disconnect(); } catch (y) {} return; }
      e.pendingOffset = 0;
      e.node = node; e.at = at; e.dur = (e.ab.duration - off) / s.rate;
      s.next = at + e.dur;
      A.scheduled++;
      if (A.trace) A.log("src " + s.id + " buffer " + e.id + " scheduled at " + at.toFixed(3) + " for " + e.dur.toFixed(3) + " s (chain end " + s.next.toFixed(3) + ", " + s.entries.length + " entries)");
    };
    /* drop every scheduled node that has not started yet: the chain re-anchors
     * at the end of the chunk playing right now (or at `now` if none is) */
    A.trim = function (s, now) {
      var n = 0, end = now;
      for (var i = 0; i < s.entries.length; i++) {
        var e = s.entries[i];
        if (!e.node) continue;
        if (e.at > now) {
          var tn = e.node;
          e.node = null; e.done = true; e.pendingOffset = 0; n++;
          tn.onended = null;
          try { tn.stop(); } catch (x) {}
          try { tn.disconnect(); } catch (x) {}
        } else if (e.at + e.dur > end) end = e.at + e.dur;
      }
      s.next = end;
      A.trimmed += n;
      if (A.trace) A.log("src " + s.id + " chain " + n + " node(s) ahead of the clock trimmed, re-anchored at " + end.toFixed(3));
    };
    /* silence a source: every live node, the chain's clock */
    A.silence = function (s) {
      var n = 0;
      if (s.node) {
        var sn = s.node; s.node = null; n++;
        sn.onended = null;
        sn._isaacSource = null;
        try { sn.stop(); } catch (x) {}
        try { sn.disconnect(); } catch (x) {}
      }
      for (var i = 0; i < s.entries.length; i++) {
        var e = s.entries[i];
        e.pendingOffset = 0;
        if (e.node) {
          var en = e.node; e.node = null; n++;
          en.onended = null;
          try { en.stop(); } catch (x) {}
          try { en.disconnect(); } catch (x) {}
        }
      }
      s.playing = false;
      s.next = 0;
      return n;
    };
    /* the context came back: whatever a playing stream still has pending goes on now */
    A.resumeAll = function () {
      A.sources.forEach(function (s) {
        if (!s.playing) return;
        var n = 0;
        for (var i = 0; i < s.entries.length; i++) {
          var e = s.entries[i];
          if (!e.node && !e.done) { A.schedule(s, e, e.pendingOffset); n++; }
        }
        A.resumed += n;
        if (A.trace && n) A.log("src " + s.id + " resumed: " + n + " pending chunk(s) scheduled");
      });
    };
  } catch (e) { /* audio must never trap into the guest */ }
});

EM_JS(void, isaac_audio_js_buffer, (uint32_t id, const uint8_t *pcm, uint32_t bytes,
                                    int channels, int bits, int freq), {
  try {
    var A = Module.isaacAudio;
    if (!A || !A.ensureContext()) return;
    var frame = channels * (bits >> 3);
    var frames = frame ? Math.floor(bytes / frame) : 0;
    if (!frames || !freq) return;
    var prior = A.staticCandidate(id, channels, frames, freq);
    if (prior) {
      var same = true;
      for (var c = 0; same && c < channels; c++) {
        var old = prior.getChannelData(c);
        for (var i = 0; i < frames; i++) {
          var p = pcm + (i * channels + c) * (bits >> 3);
          var sample = bits === 16 ? ((HEAPU8[p] | (HEAPU8[p + 1] << 8)) << 16 >> 16) / 32768
                                   : (HEAPU8[p] - 128) / 128;
          if (!Object.is(old[i], sample)) { same = false; break; }
        }
      }
      if (same) return;
    }
    var ab = A.ctx.createBuffer(channels, frames, freq);
    for (var c = 0; c < channels; c++) {
      var out = ab.getChannelData(c);
      if (bits === 16 && !(pcm & 1)) {
        /* Reuse the current Emscripten heap view: no per-upload view or PCM copy.
         * The signed load and power-of-two scaling are exact for every int16. */
        var sample = (pcm >>> 1) + c;
        for (var i = 0; i < frames; i++, sample += channels) out[i] = HEAP16[sample] / 32768;
      } else if (bits === 16) {
        /* Guest PCM may be unaligned; keep the little-endian byte loads. */
        for (var i = 0; i < frames; i++) {
          var o = pcm + (i * channels + c) * 2;
          var v = HEAPU8[o] | (HEAPU8[o + 1] << 8);
          if (v & 0x8000) v -= 0x10000;
          out[i] = v / 32768;
        }
      } else {
        for (var j = 0; j < frames; j++) out[j] = (HEAPU8[pcm + j * channels + c] - 128) / 128;
      }
    }
    A.buffers.set(id, ab);
  } catch (e) { /* audio must never trap into the guest */ }
});

/* Bulk float32 upload: C deinterleaves + scales guest PCM with Wasm SIMD128
 * into planar float32 scratch channels so JS avoids per-sample loops and
 * hands AudioBuffer.copyToChannel() (or getChannelData().set()) direct views. */
EM_JS(void, isaac_audio_js_buffer_f32, (uint32_t id, const float *ch0, const float *ch1,
                                        uint32_t frames, int channels, int freq), {
  try {
    var A = Module.isaacAudio;
    if (!A || !A.ensureContext() || !frames || !freq) return;
    /* C normally reuses the same planar scratch. Invalidate both channel
     * views on memory growth, even when the offsets have not changed. */
    if (!A.f32 || A.f32.buffer !== HEAPU8.buffer || A.f32.length !== (HEAPU8.byteLength >>> 2)) {
      A.f32 = typeof HEAPF32 !== "undefined" && HEAPF32.buffer === HEAPU8.buffer
        ? HEAPF32 : new Float32Array(HEAPU8.buffer, 0, HEAPU8.byteLength >>> 2);
      A.ch0 = A.ch1 = null;
    }
    if (!A.ch0 || A.ch0.byteOffset !== ch0 || A.ch0.length !== frames)
      A.ch0 = A.f32.subarray(ch0 >>> 2, (ch0 >>> 2) + frames);
    if (channels > 1 && ch1 && (!A.ch1 || A.ch1.byteOffset !== ch1 || A.ch1.length !== frames))
      A.ch1 = A.f32.subarray(ch1 >>> 2, (ch1 >>> 2) + frames);
    var s0 = A.ch0, s1 = channels > 1 && ch1 ? A.ch1 : null;
    var prior = A.staticCandidate(id, channels, frames, freq);
    if (prior && A.sameChannel(prior, 0, s0) &&
        (channels === 1 || (s1 && A.sameChannel(prior, 1, s1)))) return;
    var ab = A.ctx.createBuffer(channels, frames, freq);
    if (ab.copyToChannel) ab.copyToChannel(s0, 0);
    else ab.getChannelData(0).set(s0);
    if (s1) {
      if (ab.copyToChannel) ab.copyToChannel(s1, 1);
      else ab.getChannelData(1).set(s1);
    }
    A.buffers.set(id, ab);
  } catch (e) { /* audio must never trap into the guest */ }
});

/* alSourceQueueBuffers, one buffer at a time, in queue order */
EM_JS(void, isaac_audio_js_queue, (uint32_t src, uint32_t buffer), {
  try {
    var A = Module.isaacAudio;
    if (!A || !A.ctx) return;
    var s = A.source(src);
    s.kind = "stream";
    A.streaming.add(buffer);
    var e = { id: buffer, ab: A.buffers.get(buffer) || null, node: null, at: 0, dur: 0, pendingOffset: 0, done: false };
    s.entries.push(e);
    if (s.playing) A.schedule(s, e, 0);
  } catch (e) {}
});

/* alSourceUnqueueBuffers: the n oldest entries left the queue. Bookkeeping
 * only -- a node still scheduled keeps playing its data. */
EM_JS(void, isaac_audio_js_unqueue, (uint32_t src, uint32_t n), {
  try {
    var A = Module.isaacAudio;
    var s = A && A.sources.get(src);
    if (!s) return;
    for (var i = 0; i < n && i < s.entries.length; i++) s.entries[i].pendingOffset = 0;
    s.entries.splice(0, n);
  } catch (e) {}
});

/* alSourcePlay. static: `buffer` from offset_sec; stream: the queue from entry
 * `head`, the first one from offset_sec (both 0 on a restart). */
EM_JS(void, isaac_audio_js_play, (uint32_t src, uint32_t buffer, float gain, float pitch,
                                  int looping, int streaming, uint32_t head, float offset_sec), {
  try {
    var A = Module.isaacAudio;
    if (!A || !A.ctx) return;
    A.resume();
    var s = A.source(src);
    s.gain.gain.value = gain;
    s.rate = pitch > 0.01 ? pitch : 1;
    A.silence(s);
    if (streaming) {
      s.kind = "stream";
      s.playing = true;
      s.next = A.ctx.currentTime;
      var n = 0;
      for (var i = 0; i < s.entries.length; i++) {
        var e = s.entries[i];
        e.node = null;
        e.done = i < head;
        if (i >= head) { A.schedule(s, e, i === head ? offset_sec : 0); n++; }
      }
      A.played++;
      if (A.trace) A.log("src " + src + " play stream from entry " + head + " of " + s.entries.length + " (" + n + " scheduled, gain " + gain.toFixed(3) + ", rate " + s.rate + ", " + A.ctx.state + ")");
      return;
    }
    s.kind = "static";
    var ab = A.buffers.get(buffer);
    if (!ab) return;
    var node = A.ctx.createBufferSource();
    node.buffer = ab;
    node.loop = !!looping;
    node.playbackRate.value = s.rate;
    node.connect(s.gain);
    node._isaacSource = s;
    node.onended = A.staticEnded;
    try { node.start(0, offset_sec > 0 ? offset_sec : 0); }
    catch (x) { A.staticEnded.call(node); return; }
    s.node = node;
    A.played++;
    if (A.trace) A.log("src " + src + " play static buffer " + buffer + " (" + ab.duration.toFixed(3) + " s, gain " + gain.toFixed(3) + (looping ? ", looping" : "") + ", " + A.ctx.state + ")");
  } catch (e) {}
});

EM_JS(void, isaac_audio_js_stop, (uint32_t src), {
  try {
    var A = Module.isaacAudio;
    var s = A && A.sources.get(src);
    if (!s) return;
    var n = A.silence(s);
    if (A.trace && n) A.log("src " + src + " stop: " + n + " node(s) stopped");
  } catch (e) {}
});

/* AL_BUFFER 0 or the source deleted: nothing of its queue is coming back */
EM_JS(void, isaac_audio_js_clear, (uint32_t src), {
  try {
    var A = Module.isaacAudio;
    var s = A && A.sources.get(src);
    if (!s) return;
    var n = A.silence(s);
    s.entries = [];
    s.kind = "static";
    if (A.trace && n) A.log("src " + src + " cleared: " + n + " node(s) stopped");
  } catch (e) {}
});

/* alDeleteSources: the engine deletes a stream source with its queue still
 * on it (Close -> alDeleteSources, alDeleteBuffers); silence it and free
 * its gain node. */
EM_JS(void, isaac_audio_js_delete, (uint32_t src), {
  try {
    var A = Module.isaacAudio;
    var s = A && A.sources.get(src);
    if (!s) return;
    var n = A.silence(s);
    s.entries = [];
    try { s.gain.disconnect(); } catch (e) {}
    A.sources.delete(src);
    if (A.trace && n) A.log("src " + src + " deleted: " + n + " node(s) stopped");
  } catch (e) {}
});

EM_JS(void, isaac_audio_js_gain, (uint32_t src, float gain), {
  try {
    var A = Module.isaacAudio;
    if (!A || !A.ctx) return;
    A.source(src).gain.gain.value = gain;
  } catch (e) {}
});

/* A pitch change applies to the static node at once and to the chunks a
 * stream schedules from here on; already scheduled chunks keep their slot. */
EM_JS(void, isaac_audio_js_pitch, (uint32_t src, float pitch), {
  try {
    var A = Module.isaacAudio;
    if (!A || !A.ctx) return;
    var s = A.source(src);
    s.rate = pitch > 0.01 ? pitch : 1;
    if (s.node) s.node.playbackRate.value = s.rate;
  } catch (e) {}
});

EM_JS(void, isaac_audio_js_drop, (uint32_t id), {
  try {
    var A = Module.isaacAudio;
    if (A) { A.buffers.delete(id); A.streaming.delete(id); }
  } catch (e) {}
});

EM_JS(int, isaac_audio_js_state, (void), {
  try {
    var A = Module.isaacAudio;
    if (!A || !A.ctx) return 0;
    return (A.ctx.state === "running" ? 1 : 2);
  } catch (e) { return 0; }
});

EM_JS(int, isaac_audio_js_stat, (int which), {
  try {
    var A = Module.isaacAudio;
    if (!A) return 0;
    return which === 0 ? A.scheduled : which === 1 ? A.trimmed : which === 2 ? A.deferred : which === 3 ? A.resumed : A.played;
  } catch (e) { return 0; }
});

/* ---- the hooks host_audio.c calls (strong here, weak there) ------------- */

static int g_inited;
static void web_init(void) {
    if (g_inited) return;
    g_inited = 1;
    double lead = 3.0;
    const char *e = getenv("ISAAC_AUDIO_MAX_LEAD");
    if (e && *e) lead = atof(e);
    isaac_audio_js_init(isaac_audio_trace_on(), lead);
}

/* Reusable planar float32 scratch capped at 512 KiB (covers 64/128 KiB music
 * stream chunks with zero malloc churn without pinning memory for huge SFX). */
#define ISAAC_AUDIO_F32_REUSE_FLOATS 131072u
static float *g_pcm_f32;
static uint32_t g_pcm_f32_cap;

void isaac_audio_backend_buffer(uint32_t id, const void *pcm, uint32_t bytes,
                                int channels, int bits, int freq) {
    web_init();
    if (!pcm || !bytes || freq <= 0 || (channels != 1 && channels != 2) || (bits != 8 && bits != 16)) {
        isaac_audio_js_buffer(id, (const uint8_t *)pcm, bytes, channels, bits, freq);
        return;
    }
    uint32_t frame_bytes = (uint32_t)channels * (uint32_t)(bits >> 3);
    uint32_t frames = bytes / frame_bytes;
    if (!frames) return;
    uint64_t need64 = (uint64_t)frames * (uint64_t)(uint32_t)channels;
    if (need64 > 0x08000000ull) {
        isaac_audio_js_buffer(id, (const uint8_t *)pcm, bytes, channels, bits, freq);
        return;
    }
    uint32_t need = (uint32_t)need64;
    float *buf = NULL;
    int temp_alloc = 0;
    if (need <= ISAAC_AUDIO_F32_REUSE_FLOATS) {
        if (need > g_pcm_f32_cap) {
            uint32_t nc = g_pcm_f32_cap ? g_pcm_f32_cap : 32768u;
            while (nc < need && nc < ISAAC_AUDIO_F32_REUSE_FLOATS) nc <<= 1;
            if (nc > ISAAC_AUDIO_F32_REUSE_FLOATS) nc = ISAAC_AUDIO_F32_REUSE_FLOATS;
            if (nc < need) nc = need;
            float *p = (float *)realloc(g_pcm_f32, (size_t)nc * sizeof(float));
            if (p) { g_pcm_f32 = p; g_pcm_f32_cap = nc; }
        }
        buf = (need <= g_pcm_f32_cap) ? g_pcm_f32 : NULL;
    } else {
        buf = (float *)malloc((size_t)need * sizeof(float));
        temp_alloc = (buf != NULL);
    }
    if (!buf) {
        isaac_audio_js_buffer(id, (const uint8_t *)pcm, bytes, channels, bits, freq);
        return;
    }
    float *ch0 = buf;
    float *ch1 = (channels == 2) ? (buf + frames) : NULL;
    isaac_audio_pcm_to_f32((const uint8_t *)pcm, frames, channels, bits, ch0, ch1);
    isaac_audio_js_buffer_f32(id, ch0, ch1, frames, channels, freq);
    if (temp_alloc) free(buf);
}

void isaac_audio_backend_play(uint32_t src, uint32_t buffer, float gain, float pitch,
                              int looping, int streaming, uint32_t head, float offset_sec) {
    web_init();
    isaac_audio_js_play(src, buffer, gain, pitch, looping, streaming, head, offset_sec);
}

void isaac_audio_backend_queue(uint32_t src, uint32_t buffer) { web_init(); isaac_audio_js_queue(src, buffer); }
void isaac_audio_backend_unqueue(uint32_t src, uint32_t n) { isaac_audio_js_unqueue(src, n); }
void isaac_audio_backend_clear(uint32_t src) { isaac_audio_js_clear(src); }
void isaac_audio_backend_delete(uint32_t src) { isaac_audio_js_delete(src); }
void isaac_audio_backend_stop(uint32_t src) { isaac_audio_js_stop(src); }
void isaac_audio_backend_pause(uint32_t src) { isaac_audio_js_stop(src); }
void isaac_audio_backend_gain(uint32_t src, float gain) { web_init(); isaac_audio_js_gain(src, gain); }
void isaac_audio_backend_pitch(uint32_t src, float pitch) { web_init(); isaac_audio_js_pitch(src, pitch); }
void isaac_audio_backend_drop_buffer(uint32_t id) { isaac_audio_js_drop(id); }

/* Reported with the stub report so a run says whether the page ever got an
 * AudioContext out of suspension -- silence with a suspended context is an
 * autoplay-policy problem, not a pipeline one -- and how the streams fared. */
void isaac_audio_web_report(void) {
    int st = isaac_audio_js_state();
    isaac_log("[isaac][audio] WebAudio context: %s",
              st == 1 ? "running" : st == 2 ? "suspended (autoplay policy)" : "never created");
    if (st)
        isaac_log("[isaac][audio] WebAudio backend: %d node(s) played, %d stream chunk(s) scheduled, "
                  "%d trimmed (chain ahead of the clock), %d deferred (context not running), %d scheduled on resume",
                  isaac_audio_js_stat(4), isaac_audio_js_stat(0), isaac_audio_js_stat(1),
                  isaac_audio_js_stat(2), isaac_audio_js_stat(3));
}
#endif /* ISAAC_WEB */
