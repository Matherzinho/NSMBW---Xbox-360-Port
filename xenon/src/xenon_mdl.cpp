// an earlier build. The models' joints on another core. nw4r's ScnMdlSimple, asked for its world matrices (8025A660), walks the
// model's tree (80250FB0: animation curves, blending, one matrix a joint; 80251580: the weighted ones): a sixth of a
// heavy map's frame. The walk reads the model's resources and animation and writes the model's own two arrays, which only
// nw4r itself reads (view matrices 8025A900, a joint asked by number 8025B560). So the game hands the walk over and goes
// on with the next actor; whoever touches that model or its animation first (abi_opt.py, MDL_TOUCH) waits for it, and
// everything is done before the next frame's drawing. Models with the game's own joint callbacks stay on its thread.
// zmdl0.txt: as before. zmdlhw.txt: another hardware thread.
#include "xenon/xenon_fx.h"
#include <xsdk/log.h>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

extern "C" long xsdk_thread_move(unsigned int hardware_thread);
extern "C" { XN_FX(fx_80250FB0); XN_FX(fx_80251580); XN_FX(fx_80257B40); XN_FX(fx_800D37D0); XN_FX(fx_800CA4E0); volatile uint32_t g_mdlBusy = 0; CpuContext* g_mdlCtxPtr = nullptr; }

namespace {
// In the 128 KB kept for the IOS, under the audio polls': the walk's scratch (abi_opt.py) at 93FE0800 and 93FE6800.
constexpr uint32_t kStack = 0x93FE6700u;
constexpr uint32_t kMdlCallback = 0x803299A0u;      // m3d::mdl_c::mdlCallback_c's table: blending; +44 the game's own callback
constexpr uint32_t kJobs = 256;
// `whole`: a player's models all at once (800D37D0 or 800CA4E0: body, head, tail...), `scn` the player's object then.
struct Job { uint32_t whole, own[3]; uint32_t scn, world, attr, code, mtx, anm, cb, cbFlag, flags, weighted, isSame; };
Job g_jobs[kJobs];
alignas(128) std::atomic<uint32_t> g_put{0};
alignas(128) std::atomic<uint32_t> g_got{0};
alignas(128) std::atomic<uint32_t> g_awake{0};
std::mutex g_mutex; std::condition_variable g_wake;
alignas(16) CpuContext g_ctx;
int g_state = 0;
uint32_t g_frames = 0, g_deferred = 0, g_kept = 0, g_waits = 0; uint64_t g_workTicks = 0, g_waitTicks = 0;
struct Kept { uint32_t why, cb, user, nodes, n; } g_why[24];
void Keep(uint32_t why, uint32_t scn);
struct Who { const void* at; uint32_t ticks, n; } g_who[8];
inline uint32_t Tb() { uint32_t t; __asm__ volatile("mftb %0" : "=r"(t)); return t; }
inline void Pause() { __asm__ volatile("or 31,31,31"); }
inline uint32_t R(uint32_t a) { return MemoryInline::FlatRead32(a); }
inline bool Ram(uint32_t a) { return (a >= 0x80000000u && a < 0x81800000u) || (a >= 0x90000000u && a < 0x94000000u); }

// a model whose matrix, animation (its frame, speed, resource), blending and flags are the ones of its last walk
// comes out the same: kept as it is. World 8's map, 161 joints still for as long as the map is up, was walked each
// frame, and the game waited for it. zmdlsame0.txt: walked each time.
constexpr uint32_t kMdlNode = 0x8034E920u, kMdlRes = 0x8034E8C8u;   // an animation made of others; one resource's
struct Memo { uint32_t scn, seen; uint64_t key; } g_memo[256];
bool g_noMemo = false; uint32_t g_same_n = 0;
#ifdef XN_STAGE
uint32_t g_notWhy[4];
#define XN_NOT(k) ++g_notWhy[k]
#else
#define XN_NOT(k)
#endif
bool Unchanged(uint32_t scn, uint32_t cb, uint32_t flags) {
    const uint32_t anm = R(scn + 292u);
    uint32_t h1 = 2166136261u, h2 = 0x9E3779B9u;
    auto Add = [&](uint32_t v) { h1 = (h1 ^ v) * 16777619u; h1 ^= h1 >> 15; h2 = (h2 + v) * 2246822519u; h2 ^= h2 >> 13; };
    auto Words = [&](uint32_t a, uint32_t n) { for (uint32_t i = 0; i < n; ++i) Add(R(a + 4u * i)); };
    Words(scn + 60u, 12u);
    Words(scn + 232u, 3u); Words(scn + 264u, 2u); Add(R(scn + 288u)); Add(flags); Add(anm); Add(cb);
    if (cb) Words(cb, 16u);
    if (anm) Words(anm, 20u);
    if (anm && R(anm) == kMdlNode) {                 // its parts, each with its own frame, and their weights
        const uint32_t parts = R(anm + 24u), at = R(anm + 28u), weights = R(anm + 32u);
        if (parts > 64u || !Ram(at)) { XN_NOT(0); return false; }
        for (uint32_t p = 0; p < parts; ++p) {
            const uint32_t o = R(at + 4u * p);
            Add(o); if (Ram(weights)) Add(R(weights + 4u * p));
            if (!o) continue;
            if (!Ram(o) || R(o) != kMdlRes) { XN_NOT(1); return false; }
            Words(o, 20u);
        }
    } else if (anm && R(anm) != kMdlRes) { XN_NOT(2); return false; }
    const uint32_t at = (scn >> 4) * 2654435761u >> 24; Memo* m = nullptr;
    for (uint32_t k = 0; k < 8u; ++k) { Memo& c = g_memo[(at + k) & 255u]; if (c.scn == scn) { m = &c; break; } if (!m || c.seen < m->seen) m = &c; }
    const uint64_t key = (uint64_t)h1 << 32 | h2;
    const bool same = m->scn == scn && m->seen + 1u == g_frames && m->key == key;   // walked or found the same in the frame before this one
    *m = Memo{scn, g_frames, key};
    return same;
}
bool g_noPlayers = true; uint32_t g_players = 0;   // the players' stay: handed over, each head went by the last player's body. zmdlpl1.txt: handed over
void Go(uint32_t put) {
    g_mdlBusy = 1; ++g_deferred;
    g_put.store(put + 1u, std::memory_order_seq_cst);
    if (!g_awake.load(std::memory_order_seq_cst)) { { std::lock_guard<std::mutex> lock(g_mutex); } g_wake.notify_one(); }
}
void Keep(uint32_t why, uint32_t scn) {
    ++g_kept;
    const uint32_t cb = R(scn + 284u), v = cb ? R(cb) : 0, u = v == kMdlCallback && R(cb + 44u) ? R(R(cb + 44u)) : 0, info = R(scn + 232u) + 76u, nodes = R(info + R(info + 36u));
    for (Kept& k : g_why) { if (!k.n) k = Kept{why, v, u, nodes, 0}; if (k.why == why && k.cb == v && k.user == u && k.nodes == nodes) { ++k.n; return; } }
}
void Run(const Job& j) {
    if (j.whole) { (j.whole == 0x800D37D0u ? fx_800D37D0 : fx_800CA4E0)(&g_ctx, kStack, j.scn, 0, 0, 0, 0, 0, 0.0, 0.0, 0.0, 0.0); return; }
    constexpr uint32_t res = kStack + 8u, fn = kStack + 16u;
    MemoryInline::FlatWrite32(res, R(j.scn + 232u));
    uint32_t func = 0;
    if (j.cb) {
        MemoryInline::FlatWrite32(fn, j.cb);
        MemoryInline::FlatWrite32(fn + 4u, j.cbFlag);
        func = fn;
    }
    g_ctx.gpr[9] = func; g_ctx.gpr[10] = j.flags;
    fx_80250FB0(&g_ctx, kStack, j.world, j.attr, j.code, j.mtx, res, j.anm, 0.0, 0.0, 0.0, 0.0);
    if (j.weighted) {
        MemoryInline::FlatWrite32(res, R(j.scn + 232u));
        fx_80251580(&g_ctx, kStack, j.world, j.attr, res, j.weighted, 0, 0, 0.0, 0.0, 0.0, 0.0);
    }
}
#ifdef XN_STAGE                                   // does a model come out the same as the frame before?
struct Same { uint32_t scn, nodes, anm, cb, n, out, in, said, bad; uint64_t hOut, hIn, ticks; } g_same[32];
void Seen(const Job& j, uint32_t dt) {
    if (j.whole) return;
    auto H = [](uint32_t a, uint32_t bytes) { uint64_t h = 14695981039346656037ull; for (uint32_t i = 0; i < bytes; i += 4) h = (h ^ R(a + i)) * 1099511628211ull; return h; };
    const uint32_t info = R(j.scn + 232u) + 76u, nodes = R(info + R(info + 36u));
    for (Same& s : g_same) {
        if (!s.scn) s.scn = j.scn;
        if (s.scn != j.scn) continue;
        s.nodes = nodes; s.anm = j.anm; s.cb = j.cb;
        const uint64_t o = H(j.world, nodes * 48u) ^ H(j.attr, nodes * 4u) * 3u, i = H(j.mtx, 48u);
        ++s.n; s.out += o == s.hOut; if (j.isSame) { ++s.said; s.bad += o != s.hOut; } s.in += i == s.hIn; s.hOut = o; s.hIn = i; s.ticks += dt;
        if (s.n % 600 == 0) { xsdk_log_write("nsmbw360: same: %08X %u joints anm %08X (%08X) cb %08X: out same %u, matrix same %u of 600, called same %u, WRONG %u, %.3f ms", s.scn, nodes, s.anm, s.anm ? R(s.anm) : 0, s.cb, s.out, s.in, s.said, s.bad, s.ticks / 49875.0 / 600); s.said = s.bad = 0; s.out = s.in = 0; s.ticks = 0; }
        return;
    }
}
#endif
void Main() {
    unsigned hw = 4;
    if (FILE* f = std::fopen("game:/zmdlhw.txt", "rb")) { if (std::fscanf(f, "%u", &hw) != 1 || hw > 5) hw = 4; std::fclose(f); }
    xsdk_thread_move(hw);
    MkwApplyHostNiMode(g_ctx.fpscr);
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
        try { Run(g_jobs[n % kJobs]); }
        catch (...) { static int said = 0; if (said++ < 4) xsdk_log_write("nsmbw360: models: a job threw; back on the game's thread"); g_state = -1; }
        g_workTicks += Tb() - t0;
#ifdef XN_STAGE
        Seen(g_jobs[n % kJobs], Tb() - t0);
#endif
        g_got.store(++n, std::memory_order_release);
    }
}
void WaitFor(uint32_t n, const void* from) {        // until the jobs before the n-th are done
    if ((int32_t)(g_got.load(std::memory_order_acquire) - n) < 0) {
        const uint32_t t0 = Tb();
        while ((int32_t)(g_got.load(std::memory_order_acquire) - n) < 0) Pause();
        const uint32_t d = Tb() - t0;
        g_waitTicks += d; ++g_waits;
        int i = 0; while (i < 7 && g_who[i].at && g_who[i].at != from) ++i;
        g_who[i].at = from; g_who[i].ticks += d; ++g_who[i].n;
    }
    if (n == g_put.load(std::memory_order_relaxed)) g_mdlBusy = 0;
}
}

extern "C" {
void XnMdlJoinSlow(CpuContext* ctx) { if (ctx != &g_ctx) WaitFor(g_put.load(std::memory_order_relaxed), __builtin_return_address(0)); }
// r3: a model, an animation (or one blended into it: up its parents) or the m3d object that holds either.
void XnMdlTouchSlow(CpuContext* ctx, uint32_t r3) {
    if (ctx == &g_ctx) return;
    const uint32_t put = g_put.load(std::memory_order_relaxed), got = g_got.load(std::memory_order_acquire);
    if (got == put) { g_mdlBusy = 0; return; }
    uint32_t up[4]; int n = 0;
    for (uint32_t p = r3; n < 4 && Ram(p) && !(p & 3u); p = R(p + 4u)) up[n++] = p;
    for (uint32_t i = put; i != got; --i) {         // the last job about it
        const Job& j = g_jobs[(i - 1u) % kJobs];
        bool hit = j.whole ? r3 - j.scn < 0x900u : j.cb && j.cb - r3 < 0x100u;
        for (int k = 0; k < n && !hit; ++k) hit = j.whole ? up[k] - j.scn < 0x900u || up[k] == j.own[0] || up[k] == j.own[1] || up[k] == j.own[2] : up[k] == j.scn || up[k] == j.anm;
#ifdef XN_STAGE
        static uint32_t said = 0;
        if (hit && g_frames > 5000 && said < 12) { ++said; xsdk_log_write("nsmbw360: same: waits for %08X, lr %08X r1 chain %08X %08X %08X", j.scn, ctx->lr, R(R(ctx->gpr[1]) + 4u), R(R(R(ctx->gpr[1])) + 4u), R(R(R(R(ctx->gpr[1]))) + 4u)); }
#endif
        if (hit) { WaitFor(i, __builtin_return_address(0)); return; }
    }
}
// 8025A660(model, r4, r5) whole, when it can be handed over.
uint32_t XnMdlDefer(CpuContext* ctx, uint32_t r1, uint32_t scn, uint32_t r4, uint32_t r5) {
    if (g_state <= 0 || ctx != TryGetCpuContext()) return 0;
    if (R(scn + 212u) != 0 && (R(scn + 216u) & 1u) != 0 && (R(scn + 216u) & 0x03000000u) != 0) { Keep(1, scn); return 0; }
    const uint32_t info = R(scn + 232u) + 76u, nodes = R(info + R(info + 36u));
    if (nodes < 4u || nodes > 512u) return 0;       // not worth the trip
    const uint32_t cb = R(scn + 284u);
    if ((cb != 0 && (R(cb) != kMdlCallback || R(cb + 44u) != 0)) || R(scn + 264u) == 0) { Keep(cb ? 2 : 3, scn); return 0; }
    const uint32_t put = g_put.load(std::memory_order_relaxed);
    if (put - g_got.load(std::memory_order_acquire) >= kJobs - 1u) return 0;
    const uint32_t sp = r1 - 64u;
    MemoryInline::FlatWrite32(sp, r1);
    MemoryInline::FlatWrite32(sp + 8u, r4);
    auto Virtual = [&](uint32_t slot, uint32_t a, uint32_t b) {
        const uint32_t to = R(R(scn) + slot);
        ctx->gpr[12] = to; ctx->ctr = to; ctx->lr = 0x8025A6E4u;
        XnFind(to)(ctx, sp, scn, a, b, 0, 0, 0, 0.0, 0.0, 0.0, 0.0);
    };
    Virtual(48u, r5, sp + 8u);
    MemoryInline::FlatWrite32(scn + 260u, R(scn + 260u) & ~1u);   // straight to memory, not through the locked cache
    const uint32_t scale = XN_R3(fx_80257B40(ctx, sp, scn, 0, 0, 0, 0, 0, 0.0, 0.0, 0.0, 0.0));
    Virtual(36u, 0x20001u, sp + 24u);
    uint32_t flags = scale == 1u ? 0x30000000u : scale == 2u ? 0u : 0xF0000000u;
    if (R(sp + 24u) != 0) flags |= 0x08000000u;
    const bool same = !g_noMemo && Unchanged(scn, cb, flags);
    if (same) ++g_same_n;
#ifdef XN_STAGE
    g_jobs[put % kJobs].isSame = same;
    const uint32_t keep = g_jobs[put % kJobs].isSame;
#else
    if (same) return 1;
#endif
    g_jobs[put % kJobs] = Job{0, {0, 0, 0}, scn, R(scn + 236u), R(scn + 240u), R(scn + 264u), scn + 60u, R(scn + 292u), cb, R(scn + 288u), flags, R(scn + 268u)};
#ifdef XN_STAGE
    g_jobs[put % kJobs].isSame = keep;
#endif
    Go(put);
    return 1;
}
uint32_t XnMdlPlayer(CpuContext* ctx, uint32_t r1, uint32_t fn, uint32_t pl) {
    if (g_state <= 0 || g_noPlayers || ctx != TryGetCpuContext()) return 0;
    const uint32_t put = g_put.load(std::memory_order_relaxed), to = R(R(pl) + 40u);
    if (put - g_got.load(std::memory_order_acquire) >= kJobs - 1u) return 0;
    ctx->gpr[12] = to; ctx->ctr = to; ctx->lr = 0x800D3804u;
    const uint32_t body = XN_R3(XnFind(to)(ctx, r1 - 64u, pl, 0, 0, 0, 0, 0, 0.0, 0.0, 0.0, 0.0));
    Job j{};
    j.whole = fn; j.scn = pl;
    j.own[0] = R(body + 4u); j.own[1] = R(pl + 1192u + R(pl + 1904u) * 128u + 4u);
    if (fn == 0x800CA4E0u) j.own[2] = R(pl + 2088u + R(pl + 2160u) * 12u + 4u);
    g_jobs[put % kJobs] = j; ++g_players;
    Go(put);
    return 1;
}
// The frame's start (800E47D0).
void XnMdlFrame(CpuContext* ctx) {
    if (g_state < 0 || ctx == &g_ctx) return;
    if (g_state == 0) {
        g_state = -1;
        if (FILE* f = std::fopen("game:/zmdl0.txt", "rb")) { std::fclose(f); return; }
        if (FILE* f = std::fopen("game:/zmdlpl1.txt", "rb")) { std::fclose(f); g_noPlayers = false; }
        if (FILE* f = std::fopen("game:/zmdlsame0.txt", "rb")) { std::fclose(f); g_noMemo = true; }
        if (!Memory::Contains(kStack - 0x6000u, 0x6800u)) return;
        g_ctx = *ctx; g_ctx.gpr[1] = kStack; g_mdlCtxPtr = &g_ctx;
        try { std::thread([] { Main(); }).detach(); } catch (...) { return; }
        g_state = 1;
        xsdk_log_write("nsmbw360: models: the joints run on their own thread");
    }
    if (g_mdlBusy) WaitFor(g_put.load(std::memory_order_relaxed), __builtin_return_address(0));
    if (++g_frames % 600 == 0) {
        const double ms = 1000.0 / (double)KeQueryPerformanceFrequency();
#ifdef XN_STAGE
        xsdk_log_write("nsmbw360: not: parts %u, part's kind %u, kind %u", g_notWhy[0], g_notWhy[1], g_notWhy[2]);
        for (Same& s : g_same) if (s.scn && s.nodes > 100 && Ram(s.anm)) xsdk_log_write("nsmbw360: not: %08X anm %08X: %08X, %u parts at %08X: %08X %08X, weights %08X", s.scn, s.anm, R(s.anm), R(s.anm + 24u), R(s.anm + 28u), Ram(R(s.anm + 28u)) ? R(R(s.anm + 28u)) : 0, Ram(R(s.anm + 28u)) && Ram(R(R(s.anm + 28u))) ? R(R(R(s.anm + 28u))) : 0, R(s.anm + 32u));
#endif
        xsdk_log_write("nsmbw360: models: %.1f a frame on their own thread (%.1f players, %.1f not, %.1f the same), %.2f ms; the game waited %.2f ms (%u times in 600)",
                       g_deferred / 600.0, g_players / 600.0, g_kept / 600.0, g_same_n / 600.0, g_workTicks * ms / 600, g_waitTicks * ms / 600, g_waits);
        for (Who& w : g_who) { if (w.ticks * ms / 600 > 0.02) xsdk_log_write("nsmbw360: models: waited %.2f ms a frame at %p (%u)", w.ticks * ms / 600, w.at, w.n); w = Who{}; }
        for (Kept& k : g_why) { if (k.n > 60) xsdk_log_write("nsmbw360: models: kept (%u) callback %08X own %08X, %u joints: %.1f a frame", k.why, k.cb, k.user, k.nodes, k.n / 600.0); k = Kept{}; }
        g_workTicks = g_waitTicks = 0; g_same_n = g_players = g_deferred = g_kept = g_waits = 0;
    }
}
}
