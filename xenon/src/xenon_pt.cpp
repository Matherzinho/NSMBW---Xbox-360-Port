// an earlier build. The particles' drawing on another core. nw4r::ef's billboards (8029D480) set colours, textures and texture
// matrices particle by particle (8029BBF0: 8029C1C0, 8029C960) and draw a quad each: 325 of them, 4.3 ms a frame on the
// W8 map with four players. The game's thread now draws an emitter's first particle as before, which leaves the vertex
// format and everything the emitter sets in place, and hands the rest over: this thread works out each one's registers,
// matrices and corners, and the GX worker applies them in their place in the queue (XnPtPost, xenon_gx.cpp).
// Nothing here touches the game's GX shadow: what the particles set there, the next user of a texture map sets again.
// zpt0.txt: as before. zpthw.txt: another hardware thread. -DXN_PTCHECK: draws as before and compares every particle.
#include "xenon/xenon_fx.h"
#include <xsdk/log.h>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

extern "C" long xsdk_thread_move(unsigned int hardware_thread);
extern "C" { uint32_t g_ptRawSeq = 0, g_ptRawCount = 0, g_ptRawBytes = 0, g_ptRawPrim = 0, g_ptRawFmt = 0; const uint8_t* g_ptRawAt = nullptr; }
extern "C" bool GxThreadedC();
struct XnPtOut { std::atomic<uint32_t> done; const uint32_t* at; uint32_t count, prim, fmt, vtxBytes; };
void XnPtPost(XnPtOut* out);

namespace {
constexpr uint32_t kSda2 = 0x80433360u, kJobs = 256, kArena = 384u << 10, kArenas = 3, kMaxVtx = 160;
constexpr uint32_t kMaxRec = 4 + 4 * 24 + 3 * (4 + 48) + kMaxVtx;
struct Job {
    XnPtOut out;
    uint32_t mgr, first, draw, link;
    float m[12], view[12], px, py, f21, f20, f22, f23;
    uint32_t map[3];
    uint8_t flags[8], work[16];
    uint8_t vtx[kMaxVtx]; uint32_t stride;
};
struct Layer { uint32_t tex, ws, wt; float v[9]; };
struct State { int alphaRef; uint8_t work[16]; uint32_t tev[3], k[4]; Layer layer[3]; };
Job g_jobs[kJobs];
alignas(128) std::atomic<uint32_t> g_put{0};
alignas(128) std::atomic<uint32_t> g_got{0};
alignas(128) std::atomic<uint32_t> g_awake{0};
std::mutex g_mutex; std::condition_variable g_wake;
uint8_t* g_arena = nullptr; uint32_t g_arenaAt = 0, g_frame = 0;
std::atomic<uint32_t> g_frameStart{0};
int g_state = 0;
uint32_t g_frames = 0, g_deferred = 0, g_parts = 0, g_kept[8] = {}, g_full = 0; uint64_t g_work = 0, g_wait = 0;
float g_eps, g_rotByte, g_rotIdx;

inline uint32_t Tb() { uint32_t t; __asm__ volatile("mftb %0" : "=r"(t)); return t; }
inline void Pause() { __asm__ volatile("or 31,31,31"); }
inline const uint8_t* H(uint32_t a) { return reinterpret_cast<const uint8_t*>(MKW_FLAT_HOST(a)); }
inline uint32_t U32(const uint8_t* p) { return *reinterpret_cast<const uint32_t __attribute__((may_alias))*>(p); }
inline uint32_t U16(const uint8_t* p) { return *reinterpret_cast<const uint16_t __attribute__((may_alias))*>(p); }
inline float F(const uint8_t* p) { return *reinterpret_cast<const float __attribute__((may_alias))*>(p); }
inline uint32_t Mul8(uint32_t a, uint32_t b) { return (a * b + 128u) >> 8; }

// The particle after this one that is alive, as 8029D0C0 (link 0) and 8029D080 (link 4) go.
uint32_t Next(const uint8_t* mgr, uint32_t p, uint32_t link) {
    const uint32_t off = U16(mgr + 66) + link;
    do p = U32(H(p) + off); while (p && U32(H(p) + 12) != 1u);
    return p;
}
inline uint32_t Rgb(uint32_t sel, const uint8_t* w) {
    auto One = [&](uint32_t i) { return static_cast<uint32_t>(w[i]) << 24 | static_cast<uint32_t>(w[i + 1]) << 16 | static_cast<uint32_t>(w[i + 2]) << 8; };
    auto Two = [&](uint32_t i) { return (Mul8(w[i], w[i + 4]) & 255u) << 24 | (Mul8(w[i + 1], w[i + 5]) & 255u) << 16 | (Mul8(w[i + 2], w[i + 6]) & 255u) << 8; };
    switch (sel) { case 1: return One(0); case 2: return One(4); case 3: return One(8); case 4: return One(12); case 5: return Two(0); case 6: return Two(8); }
    return 0;
}
inline uint32_t Alpha(uint32_t sel, const uint8_t* w) {
    switch (sel) { case 1: return w[3]; case 2: return w[7]; case 3: return w[11]; case 4: return w[15]; case 5: return Mul8(w[3], w[7]) & 255u; case 6: return Mul8(w[11], w[15]) & 255u; }
    return 0;
}
// One particle: {registers | matrices << 8, the registers, {XF head, words} a matrix, the corners}. Null: not drawn.
uint32_t* Emit(const Job& j, State& st, uint32_t part, uint32_t* out, bool force) {
    const uint8_t* const p = H(part); const uint8_t* const prm = H(U32(p + 200)); const uint8_t* const draw = H(j.draw);
    const float sx0 = F(p + 48), sx1 = F(p + 56), w = sx0 * sx1 * F(prm + 88);
    if (w < g_eps) return nullptr;
    const uint32_t shape = U16(H(U32(prm + 36)) + 156) & 0x6000u;
    const float h = (shape == 0x4000u ? F(p + 52) * sx1 : shape == 0x2000u ? sx0 * F(p + 60) : shape == 0x6000u ? sx0 * sx1 : F(p + 52) * F(p + 60)) * F(prm + 92);
    if (h < g_eps) return nullptr;
    uint32_t* const head = out++;
    uint32_t bp = 0, mtx = 0;
    if (force || st.alphaRef != p[151]) {
        st.alphaRef = p[151];
        out[bp++] = 0xF3000000u | p[151] | static_cast<uint32_t>(p[152]) << 8 | (draw[2] & 7u) << 16 | (draw[3] & 7u) << 19 | (draw[4] & 3u) << 22;
    }
    uint8_t* const c = st.work;
    for (uint32_t i = 0; i < 4; ++i) {
        if (j.flags[i]) { c[4 * i] = p[32 + 4 * i]; c[4 * i + 1] = p[33 + 4 * i]; c[4 * i + 2] = p[34 + 4 * i]; }
        if (j.flags[4 + i]) c[4 * i + 3] = p[35 + 4 * i];
    }
    if (prm[108]) for (uint32_t g = 0; g < 2; ++g)
        if (j.flags[2 * g] || j.flags[2 * g + 1] || j.flags[4 + 2 * g] || j.flags[5 + 2 * g])
            for (uint32_t i = 0; i < 8; ++i) c[8 * g + i] = static_cast<uint8_t>(Mul8(c[8 * g + i], prm[109 + (i & 3)]));
    for (uint32_t i = 0; i < 7; ++i) {                  // three TEV registers (1 to 3), four constants
        const uint32_t a = draw[97 + i], b = draw[105 + i];
        if (!a && !b) continue;
        const uint32_t v = Rgb(a, c) | Alpha(b, c);
        uint32_t& was = i < 3 ? st.tev[i] : st.k[i - 3];
        if (!force && was == v) continue;
        was = v;
        const uint32_t reg = i < 3 ? 0xE0u + 2 * (i + 1) : 0xE0u + 2 * (i - 3), kind = i < 3 ? 0u : 0x800000u;
        out[bp++] = reg << 24 | kind | (v & 255u) << 12 | v >> 24;
        out[bp++] = (reg + 1) << 24 | kind | (v >> 16 & 255u) << 12 | (v >> 8 & 255u);
    }
    struct M { uint32_t head, n; float v[12]; } ms[3];
    const uint32_t wraps = U16(p + 148), flips = p[150];
    for (uint32_t i = 0; i < 3; ++i) {
        const uint32_t tex = U32(p + 136 + 4 * i), map = j.map[i];
        if (static_cast<int32_t>(map) < 0 || !tex) continue;
        Layer& l = st.layer[i];
        const uint32_t ws = wraps >> (4 * i) & 3u, wt = wraps >> (4 * i + 2) & 3u;
        if (force || l.tex != tex || l.ws != ws || l.wt != wt) {
            l.tex = tex; l.ws = ws; l.wt = wt;
            const uint8_t* const t = H(tex);
            static const uint8_t kMin[8] = {0, 4, 1, 5, 2, 6, 0, 0};
            float bias = F(t + 24);
            bias = bias < -4.0f ? -4.0f : bias >= 4.0f ? 3.99f : bias;
            const uint32_t id = map < 4 ? 0x80u + map : 0xA0u + map - 4;
            out[bp++] = id << 24 | ws | wt << 2 | (t[22] == 1 ? 16u : 0u) | static_cast<uint32_t>(kMin[t[21] & 7]) << 5 | 0x100u
                      | (static_cast<uint32_t>(static_cast<int32_t>(bias * 32.0f)) & 255u) << 9;
            out[bp++] = (id + 8) << 24 | ((U16(t + 4) - 1) & 0x3FFu) | ((U16(t + 6) - 1) & 0x3FFu) << 10 | (t[12] & 15u) << 20;
            out[bp++] = (id + 20) << 24 | (U32(t + 28) >> 5 & 0xFFFFFFu);
        }
        const uint32_t flip = flips >> (2 * i) & 3u;
        const bool fs = flip == 1 || flip == 3, ft = flip >= 2;
        float n[9] = {ws == 2 ? 2.0f : 1.0f, wt == 2 ? 2.0f : 1.0f, fs ? (ws == 2 ? 2.0f : 1.0f) : 0.0f, ft ? (wt == 2 ? 2.0f : 1.0f) : 0.0f,
                      F(p + 76 + 8 * i), F(p + 80 + 8 * i), F(p + 100 + 4 * i), F(p + 112 + 8 * i), F(p + 116 + 8 * i)};
        if (fs) n[0] = -n[0];
        if (ft) n[1] = -n[1];
        if (!force && std::memcmp(n, l.v, sizeof n) == 0) continue;
        std::memcpy(l.v, n, sizeof n);
        float m00 = 1, m01 = 0, m10 = 0, m11 = 1, tu = n[7], tv = n[8];
        if (n[6] != 0.0f) {
            const double r = static_cast<float>(n[6] * g_rotIdx);
            const float s = static_cast<float>(XnSinIdx(r)), co = static_cast<float>(XnCosIdx(r)), u = tu - 0.5f, v = tv - 0.5f;
            m00 = co; m01 = -s; m10 = s; m11 = co;
            tu = 0.5f + co * u - s * v; tv = 0.5f + s * u + co * v;
        }
        if (n[0] != 1.0f || n[1] != 1.0f || n[4] != 1.0f || n[5] != 1.0f || n[2] != 0.0f || n[3] != 0.0f) {
            const float a = n[0] * n[4], b = n[1] * n[5];
            tu = n[2] + n[0] * (0.5f + (tu - 0.5f) * n[4]); tv = n[3] + n[1] * (0.5f + (tv - 0.5f) * n[5]);
            m00 *= a; m01 *= a; m10 *= b; m11 *= b;
        }
        M& o = ms[mtx++];
        if (!(U16(draw) >> (i + 7) & 1u)) {
            o.head = 7u << 16 | (30u + 3 * map) * 4; o.n = 8;
            const float v[8] = {m00, m01, 0, tu, m10, m11, 0, tv};
            std::memcpy(o.v, v, sizeof v);
        } else {                                        // projected: after the view's own, as a post matrix
            o.head = 11u << 16 | (0x500u + 12 * map); o.n = 12;
            for (uint32_t r = 0; r < 3; ++r) {
                const float* const g = j.view + 4 * r;
                o.v[4 * r] = g[0] * m00 + g[1] * m10; o.v[4 * r + 1] = g[0] * m01 + g[1] * m11;
                o.v[4 * r + 2] = g[2]; o.v[4 * r + 3] = g[0] * tu + g[1] * tv + g[3];
            }
        }
    }
    out += bp;
    for (uint32_t i = 0; i < mtx; ++i) { *out++ = ms[i].head; std::memcpy(out, ms[i].v, ms[i].n * 4); out += ms[i].n; }
    *head = bp | mtx << 8;
    // The corners: the particle's place seen from the camera, its pivot, its turn.
    float rz = F(p + 72); if (p[156]) rz += g_rotByte * static_cast<float>(p[156]);
    rz += F(prm + 104);
    float sn = 0, cs = 1;
    if (rz != 0.0f) { const double r = static_cast<float>(-rz * g_rotIdx); sn = static_cast<float>(XnSinIdx(r)); cs = static_cast<float>(XnCosIdx(r)); }
    const float x = F(p + 172), y = F(p + 176), z = F(p + 180);
    const float wc = cs * w, ws = sn * w, hc = cs * h, hs = sn * h;
    const float qx = j.px - wc * j.px - hs * j.py, qy = j.py + ws * j.px - hc * j.py;
    const float ax = j.f21 * j.f22, ay = j.f21 * j.f23, bx = j.f20 * j.f23, by = j.f20 * j.f22;
    const float cx = j.m[0] * x + j.m[1] * y + j.m[2] * z + j.m[3] + ax * qx + bx * qy;
    const float cy = j.m[4] * x + j.m[5] * y + j.m[6] * z + j.m[7] + ay * qx - by * qy;
    const float cz = j.m[8] * x + j.m[9] * y + j.m[10] * z + j.m[11];
    const float d1x = ax * wc - ax * hs - bx * ws - bx * hc, d1y = ay * wc - ay * hs + by * ws + by * hc;
    const float d2x = ax * wc + ax * hs - bx * ws + bx * hc, d2y = ay * wc + ay * hs + by * ws - by * hc;
    std::memcpy(out, j.vtx, j.out.vtxBytes);
    const float at[4][3] = {{cx - d1x, cy - d1y, cz}, {cx - d2x, cy - d2y, cz}, {cx + d1x, cy + d1y, cz}, {cx + d2x, cy + d2y, cz}};
    for (uint32_t v = 0; v < 4; ++v) std::memcpy(reinterpret_cast<uint8_t*>(out) + v * j.stride, at[v], 12);   // not always word aligned
    return out + j.out.vtxBytes / 4;
}
void Start(const Job& j, State& st) { std::memset(&st, 0, sizeof st); std::memcpy(st.work, j.work, 16); }
void Run(Job& j) {
    static uint32_t frame = 0;                          // a third of the memory a frame: the worker is at most two behind
    const uint32_t f = g_frameStart.load(std::memory_order_relaxed);
    if (f != frame) { frame = f; g_arenaAt = 0; }
    uint8_t* const base = g_arena + (f % kArenas) * kArena;
    State st; Start(j, st);
    uint32_t scratch[kMaxRec / 4];
    Emit(j, st, j.first, scratch, true);                // what the game's thread drew: the state the rest start from
    const uint8_t* const mgr = H(j.mgr);
    uint32_t* out = reinterpret_cast<uint32_t*>(base + g_arenaAt); uint32_t n = 0;
    j.out.at = out;
    for (uint32_t p = Next(mgr, j.first, j.link); p;) {
        if (reinterpret_cast<uint8_t*>(out) + kMaxRec > base + kArena) { ++g_full; break; }
        const uint32_t next = Next(mgr, p, j.link);
        if (next) { const uint8_t* const q = H(next); __builtin_prefetch(q); __builtin_prefetch(q + 128); }
        if (uint32_t* const end = Emit(j, st, p, out, false)) { out = end; ++n; }
        p = next;
    }
    g_arenaAt = reinterpret_cast<uint8_t*>(out) - base;
    j.out.count = n; g_parts += n;
}
void Main() {
    unsigned hw = 4;
    if (FILE* f = std::fopen("game:/zpthw.txt", "rb")) { if (std::fscanf(f, "%u", &hw) != 1 || hw > 5) hw = 4; std::fclose(f); }
    xsdk_thread_move(hw);
    uint32_t n = 0;
    for (;;) {
        for (int i = 0; i < 20000 && g_put.load(std::memory_order_acquire) == n; ++i) Pause();
        if (g_put.load(std::memory_order_acquire) == n) {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_awake.store(0, std::memory_order_seq_cst);
            g_wake.wait(lock, [n] { return g_put.load(std::memory_order_seq_cst) != n; });
            g_awake.store(1, std::memory_order_seq_cst);
        }
        const uint32_t t0 = Tb();
        Job& j = g_jobs[n % kJobs];
        Run(j);
        j.out.done.store(1, std::memory_order_release);
        g_work += Tb() - t0;
        g_got.store(++n, std::memory_order_release);
    }
}
bool Keep(uint32_t why) { ++g_kept[why]; return false; }
bool Fill(Job& j, uint32_t r1, uint32_t self, uint32_t info, uint32_t mgr, uint32_t cur, uint32_t next, uint32_t draw, double f21, double f20, double f22, double f23) {
    if (next != 0x8029D0C0u && next != 0x8029D080u) return Keep(0);
    if (g_ptRawCount != 4 || !g_ptRawAt || g_ptRawBytes > kMaxVtx || (g_ptRawBytes & 3u) || g_ptRawBytes < 48) {
        static uint32_t said = 0; if (said++ < 4) xsdk_log_write("nsmbw360: particles: a layout not handed over: %u corners, %u bytes", g_ptRawCount, g_ptRawBytes);
        return Keep(1);
    }
    const uint8_t* const p = H(cur); const uint8_t* const prm = H(U32(p + 200)); const uint8_t* const d = H(draw); const uint8_t* const s = H(self);
    if (prm[108] > 1) return Keep(2);                   // lit by distance
    std::memcpy(j.flags, s + 184, 8); std::memcpy(j.work, s + 192, 16);
    if (d[113] && (j.flags[4] | j.flags[5] | j.flags[6] | j.flags[7]) && H(U32(prm + 36))[269]) return Keep(3);   // flickering
    // 8029BD10, between particles that differ only in texture: eight corners at nought, for the Hollywood only. Left out.
    for (uint32_t i = 0; i < 3; ++i) {
        j.map[i] = U32(s + 212 + 4 * i);
        const uint32_t tex = U32(p + 136 + 4 * i);
        if (static_cast<int32_t>(j.map[i]) >= 0 && tex && H(tex)[12] >= 8 && H(tex)[12] <= 10) return Keep(5);  // a palette
    }
    j.mgr = mgr; j.first = cur; j.draw = draw; j.link = next == 0x8029D0C0u ? 0 : 4;
    std::memcpy(j.m, H(r1 + 224), 48); std::memcpy(j.view, H(info + 48), 48);
    j.px = F(H(r1 + 16)); j.py = F(H(r1 + 20));
    j.f21 = static_cast<float>(f21); j.f20 = static_cast<float>(f20); j.f22 = static_cast<float>(f22); j.f23 = static_cast<float>(f23);
    j.out.prim = g_ptRawPrim; j.out.fmt = g_ptRawFmt; j.out.vtxBytes = g_ptRawBytes; j.stride = g_ptRawBytes / 4;
    std::memcpy(j.vtx, g_ptRawAt, g_ptRawBytes);
    return true;
}
bool Init() {
    if (g_state) return g_state > 0;
    g_state = -1;
    if (FILE* f = std::fopen("game:/zpt0.txt", "rb")) { std::fclose(f); xsdk_log_write("nsmbw360: particles: drawn on the game's thread (zpt0.txt)"); return false; }
    if (!GxThreadedC()) return false;
    g_eps = F(H(kSda2 - 16684u)); g_rotByte = F(H(kSda2 - 16680u)); g_rotIdx = F(H(kSda2 - 17288u));
#ifndef XN_PTCHECK
    g_arena = static_cast<uint8_t*>(std::malloc(kArena * kArenas + 128));
    if (!g_arena) return false;
    g_arena = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(g_arena) + 127) & ~uintptr_t(127));
    try { std::thread([] { Main(); }).detach(); } catch (...) { return false; }
#endif
    g_state = 1;
    xsdk_log_write("nsmbw360: particles: drawn from their own thread");
    return true;
}
}

#ifdef XN_PTCHECK
extern "C" { uint32_t g_ptBp[256], g_ptXf[0x600]; }
extern "C" void XnPtSeeTex(uint32_t map, const void* data, uint32_t w, uint32_t h, uint32_t fmt, uint32_t ws, uint32_t wt, uint32_t nearest) {
    const uint32_t id = map < 4 ? 0x80u + map : 0xA0u + map - 4;
    g_ptBp[id] = ws | wt << 2 | (nearest ? 0u : 16u);
    g_ptBp[id + 8] = (w - 1) | (h - 1) << 10 | fmt << 20;
    g_ptBp[id + 20] = static_cast<uint32_t>(static_cast<const uint8_t*>(data) - H(0x90000000u) < 0x4000000 && static_cast<const uint8_t*>(data) >= H(0x90000000u) ? static_cast<const uint8_t*>(data) - H(0x90000000u) + 0x10000000 : static_cast<const uint8_t*>(data) - H(0x80000000u)) >> 5;
}
static void Compare(const Job& j, uint32_t cur) {
    static uint32_t bad = 0, seen = 0, off[4] = {};
    State st; Start(j, st); uint32_t rec[kMaxRec / 4];
    if (!Emit(j, st, cur, rec, true)) return;
    ++seen;
    const uint32_t* r = rec; const uint32_t bp = *r & 255u, mtx = *r >> 8; ++r;
    for (uint32_t i = 0; i < bp; ++i, ++r) if (const uint32_t only = (*r >> 24 & 0xDFu) < 0x84u && (*r >> 24) < 0xA4u && (*r >> 24) >= 0x80u ? 0x1Fu : 0xFFFFFFu; true) if (const uint32_t at = (*r >> 24) + ((*r >> 24) >= 0xE0u && (*r >> 24) < 0xE8u && (*r & 0x800000u) ? 0x20u : 0u); (g_ptBp[at & 255u] & only) != (*r & only)) { ++off[0]; if (bad++ < 60) xsdk_log_write("nsmbw360: ptcheck: register %02X is %06X, not %06X", *r >> 24, g_ptBp[at & 255u], *r & 0xFFFFFFu); }
    auto Far = [](float a, float b) { const float d = std::fabs(a - b); return !(d <= 0.002f || d <= 1e-4f * std::fabs(a)); };
    for (uint32_t i = 0; i < mtx; ++i) {
        const uint32_t at = *r & 0xFFFFu, n = (*r >> 16) + 1; ++r;
        for (uint32_t k = 0; k < n; ++k, ++r) { float a, b; std::memcpy(&a, &g_ptXf[at + k], 4); std::memcpy(&b, r, 4); if (Far(a, b)) { ++off[1]; if (bad++ < 60) xsdk_log_write("nsmbw360: ptcheck: matrix %X word %u is %f, not %f", at, k, a, b); } }
    }
    for (uint32_t v = 0; v < 4; ++v) for (uint32_t k = 0; k < 3; ++k) {
        float a, b; std::memcpy(&a, g_ptRawAt + v * j.stride + k * 4, 4); std::memcpy(&b, reinterpret_cast<const uint8_t*>(r) + v * j.stride + k * 4, 4);
        if (Far(a, b)) { ++off[2]; if (bad++ < 60) xsdk_log_write("nsmbw360: ptcheck: corner %u.%u is %f, not %f", v, k, a, b); }
    }
    if (seen % 100000 == 0) xsdk_log_write("nsmbw360: ptcheck: %u particles compared; registers off %u, matrices %u, corners %u", seen, off[0], off[1], off[2]);
}
#endif

extern "C" {
// In 8029D480's loop, once a particle has been drawn: true if the rest are taken care of.
uint32_t XnPtDefer(uint32_t r1, uint32_t self, uint32_t info, uint32_t mgr, uint32_t cur, uint32_t next, uint32_t draw, double f21, double f20, double f22, double f23) {
    if (!Init()) return 0;
#ifdef XN_PTCHECK
    static uint32_t seq = 0; static Job j;
    if (seq == g_ptRawSeq) return 0;
    seq = g_ptRawSeq;
    if (Fill(j, r1, self, info, mgr, cur, next, draw, f21, f20, f22, f23)) Compare(j, cur);
    return 0;
#else
    static uint32_t seq = 0;                            // a quad of this very particle's
    if (seq == g_ptRawSeq) return 0;
    seq = g_ptRawSeq;
    if (!Next(H(mgr), cur, next == 0x8029D080u ? 4 : 0)) return next == 0x8029D0C0u || next == 0x8029D080u;
    const uint32_t put = g_put.load(std::memory_order_relaxed);
    static uint32_t drawn = 0;                          // the worker's place: a slot is free once it has been drawn
    while (drawn != put && g_jobs[drawn % kJobs].out.done.load(std::memory_order_acquire) == 2u) ++drawn;
    if (put - drawn >= kJobs - 1u) { Keep(6); return 0; }
    Job& j = g_jobs[put % kJobs];
    if (!Fill(j, r1, self, info, mgr, cur, next, draw, f21, f20, f22, f23)) return 0;
    j.out.done.store(0, std::memory_order_relaxed);
    ++g_deferred;
    g_put.store(put + 1u, std::memory_order_seq_cst);
    if (!g_awake.load(std::memory_order_seq_cst)) { { std::lock_guard<std::mutex> lock(g_mutex); } g_wake.notify_one(); }
    XnPtPost(&j.out);
    return 1;
#endif
}
// The frame's end (GXCopyDisp): the particles stay as they are until the last one is read.
void XnPtFrame() {
    if (g_state <= 0) return;
    const uint32_t put = g_put.load(std::memory_order_relaxed);
    if (static_cast<int32_t>(g_got.load(std::memory_order_acquire) - put) < 0) {
        const uint32_t t0 = Tb();
        while (static_cast<int32_t>(g_got.load(std::memory_order_acquire) - put) < 0) Pause();
        g_wait += Tb() - t0;
    }
    g_frameStart.store(++g_frame, std::memory_order_relaxed);
    if (++g_frames % 600 == 0) {
        const double ms = 1000.0 / (double)KeQueryPerformanceFrequency();
        xsdk_log_write("nsmbw360: particles: %.1f emitters and %.1f particles a frame on their own thread, %.2f ms; the game waited %.2f ms; full %u; kept %u %u %u %u %u %u %u",
                       g_deferred / 600.0, g_parts / 600.0, g_work * ms / 600, g_wait * ms / 600, g_full, g_kept[0], g_kept[1], g_kept[2], g_kept[3], g_kept[4], g_kept[5], g_kept[6]);
        g_deferred = g_parts = 0; g_work = g_wait = 0; std::memset(g_kept, 0, sizeof g_kept);
    }
}
}
