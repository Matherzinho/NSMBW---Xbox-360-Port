// an earlier build. The particles' step (nw4r::ef::EffectSystem::Calc, 80286CB0) on another core. The game calls it once a frame
// near the end of its logic and only looks at the result when it draws the effects, well into the next frame's
// drawing: 80286CB0 is noted (XnEfDefer), starts when the logic is over (XnEfLaunch, at 800E47D0) on hardware thread 4
// with a CPU context and a guest stack of its own, and every effect function the game itself calls waits for it
// (XnEfSync / XnEfJoin: abi_opt.py, EF_SYNC and EF_FULL). What it reaches is arithmetic, its own lists and nothing
// of the OS or GX. zef0.txt: on the game thread, as before. zefhw.txt: another hardware thread.
#include "xenon/xenon_fx.h"
#include <xsdk/log.h>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

extern "C" unsigned g_idleT[8], g_audT[8];
extern "C" long xsdk_thread_move(unsigned int hardware_thread);
extern "C" { XN_FX(fx_80286CB0); volatile uint32_t g_efBusy = 0; CpuContext* g_efCtxPtr = nullptr; }

namespace {
constexpr uint32_t kStack = 0x93FFF000u;   // the 128 KB kept for the IOS at MEM2's end, which nothing here uses
constexpr uint32_t kGate = 0x8042F980u - 18128u;   // the game's effect manager: 0 once it is gone
struct Job { uint32_t r3, r4, r5; };
Job g_jobs[16];
uint32_t g_count = 0;       // noted, not started
uint32_t g_run = 0;         // started
alignas(16) CpuContext g_ctx;
std::atomic<uint32_t> g_go{0}, g_done{0};
std::mutex g_mutex;
std::condition_variable g_wake;
int g_state = 0;            // 0 not started, 1 running, -1 off
volatile uint32_t g_abHw = 1;
bool g_inline = false;       // zef1.txt: at the same point, but on the game thread (diagnosis)
uint64_t g_workTicks = 0, g_waitTicks = 0; uint32_t g_frames = 0, g_waits = 0;
inline uint32_t Tb() { uint32_t t; __asm__ volatile("mftb %0" : "=r"(t)); return t; }
inline void Pause() { __asm__ volatile("or 31,31,31"); }

void Run(CpuContext* ctx, uint32_t r1, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) fx_80286CB0(ctx, r1, g_jobs[i].r3, g_jobs[i].r4, g_jobs[i].r5, 0, 0, 0, 0.0, 0.0, 0.0, 0.0);
}
void Main() {
    unsigned hw = 1;
    if (FILE* f = std::fopen("game:/zefhw.txt", "rb")) { if (std::fscanf(f, "%u", &hw) != 1 || hw > 5) hw = 1; std::fclose(f); }
    xsdk_thread_move(hw);
    uint32_t seen = 0;
    for (;;) {
        for (int i = 0; i < 2000 && g_go.load(std::memory_order_acquire) == seen; ++i) Pause();
        if (g_go.load(std::memory_order_acquire) == seen) {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_wake.wait(lock, [seen] { return g_go.load(std::memory_order_acquire) != seen; });
        }
        seen = g_go.load(std::memory_order_acquire);
#if defined(XN_EFAB)
        { static uint32_t at = 1; if (g_abHw != at) { at = g_abHw; xsdk_thread_move(at); } }
#endif
        const uint32_t t0 = Tb();
        try { Run(&g_ctx, kStack, g_run); }
        catch (...) { static int said = 0; if (said++ < 4) xsdk_log_write("nsmbw360: effects: the step on its own thread threw"); g_state = -1; }
        g_workTicks += Tb() - t0;
        g_done.store(seen, std::memory_order_release);
    }
}
void Wait() {
    const uint32_t ticket = g_go.load(std::memory_order_relaxed);
    if (g_done.load(std::memory_order_acquire) != ticket) {
        const uint32_t t0 = Tb();
        while (g_done.load(std::memory_order_acquire) != ticket) Pause();
        g_waitTicks += Tb() - t0; ++g_waits;
    }
    g_efBusy = 0;
}
}

extern "C" {
uint32_t XnEfDefer(CpuContext* ctx, uint32_t r3, uint32_t r4, uint32_t r5) {
    if (g_state < 0 || ctx == &g_ctx || g_count >= 16) return 0;
    if (g_state == 0) {
        g_state = -1;
        if (FILE* f = std::fopen("game:/zef0.txt", "rb")) { std::fclose(f); return 0; }
        if (!Memory::Contains(kStack - 0x10000u, 0x10800u)) return 0;
        try { std::thread([] { Main(); }).detach(); } catch (...) { return 0; }
        g_efCtxPtr = &g_ctx;
        g_state = 1;
        if (FILE* f = std::fopen("game:/zef1.txt", "rb")) { std::fclose(f); g_inline = true; }
        xsdk_log_write("nsmbw360: effects: their step runs on its own thread");
    }
    if (g_efBusy) Wait();
    g_jobs[g_count++] = {r3, r4, r5};
    return 1;
}
#if defined(XN_EFAB)
static void Ab() {   // the same scene three ways, 600 frames each: on the game thread, on hardware thread 4, on 1
    static uint32_t n = 0, mode = 0, t0 = 0, worst = 0, last = 0;
    const uint32_t t = Tb();
    if (n) { const uint32_t d = t - last; if (d > worst) worst = d; }
    last = t;
    if (n == 0) t0 = t;
    if (++n == 601) {
        const double ms = 1000.0 / (double)KeQueryPerformanceFrequency();
        xsdk_log_write("nsmbw360: AB mode %u (0 game thread, 1 hw4, 2 hw1): frame %.2f ms, worst %.1f, step %.2f", mode, (t - t0) * ms / 600, worst * ms, g_workTicks * ms / 600);
        static unsigned was[8]; double v[8];
        for (int i = 0; i < 8; ++i) { v[i] = (g_idleT[i] - was[i]) / 600.0; was[i] = g_idleT[i]; }
        xsdk_log_write("nsmbw360: IDLE a frame: timers %.2f audio %.2f dvd %.2f retrace %.2f alarms %.2f sleep %.2f ms, %.1f turns", v[0] * ms, v[1] * ms, v[2] * ms, v[3] * ms, v[4] * ms, v[5] * ms, v[7]);
        static unsigned aw[8]; double q[8];
        for (int i = 0; i < 8; ++i) { q[i] = (g_audT[i] - aw[i]) / 600.0; aw[i] = g_audT[i]; }
        xsdk_log_write("nsmbw360: AUD a frame: %.2f blocks (%.2f with the mixer busy, %.2f ms waited, %.2f owed after each), %.1f polls, %.2f gaps over 5 ms of %.1f ms", q[0], q[1], q[2] * ms, q[3] / (q[0] > 0 ? q[0] : 1) / 100, q[4], q[5], q[6] * ms / (q[5] > 0 ? q[5] : 1));
        g_workTicks = 0; n = 1; t0 = t; worst = 0; mode = (mode + 1) % 3; g_inline = mode == 0; g_abHw = mode == 2 ? 1 : 4;
    }
}
#endif
void XnAudioMid();
void XnEfLaunch(CpuContext* ctx) {
#if defined(XN_EFAB)
    if (g_state == 1 && ctx != &g_ctx) { static bool first = true; if (first) { first = false; g_inline = true; } Ab(); }
#endif
    if (g_count == 0 || ctx == &g_ctx) return;
    if (g_efBusy) Wait();
    g_run = g_count; g_count = 0;
    if (MemoryInline::FlatRead32(kGate) == 0) return;
    if (g_state != 1 || g_inline) { Run(ctx, ctx->gpr[1] - 0x40u, g_run); return; }
    g_ctx = *ctx;
    g_efBusy = 1;
    { std::lock_guard<std::mutex> lock(g_mutex); g_go.store(g_go.load(std::memory_order_relaxed) + 1, std::memory_order_release); }
    g_wake.notify_one();
    if (++g_frames % 600 == 0) {
        const double ms = 1000.0 / (double)KeQueryPerformanceFrequency();
        xsdk_log_write("nsmbw360: effects: step %.2f ms a frame on its own thread, the game waited %.2f ms (%u times in 600)", g_workTicks * ms / 600, g_waitTicks * ms / 600, g_waits);
        g_workTicks = g_waitTicks = 0; g_waits = 0;
    }
}
// The parent particle of an emission (80299650, +248 of its parameters) that isn't one: said, and done without.
void XnEfCheck(CpuContext* ctx, uint32_t r1, uint32_t prm) {
    const uint32_t p = MemoryInline::FlatRead32(prm + 248u);
    if (p == 0 || (p >= 0x80000000u && p < 0x81800000u) || (p >= 0x90000000u && p < 0x94000000u)) return;
    static int said = 0;
    if (said++ < 6) {
        xsdk_log_write("nsmbw360: effects: BAD parent %08X of emission %08X (stack %08X, %s)", p, prm, r1, ctx == &g_ctx ? "own thread" : "game thread");
        for (uint32_t o = 0; o < 304; o += 32)
            xsdk_log_write("nsmbw360: effects:  +%3u %08X %08X %08X %08X %08X %08X %08X %08X", o, MemoryInline::FlatRead32(prm + o), MemoryInline::FlatRead32(prm + o + 4), MemoryInline::FlatRead32(prm + o + 8), MemoryInline::FlatRead32(prm + o + 12),
                           MemoryInline::FlatRead32(prm + o + 16), MemoryInline::FlatRead32(prm + o + 20), MemoryInline::FlatRead32(prm + o + 24), MemoryInline::FlatRead32(prm + o + 28));
    }
    MemoryInline::FlatWrite32(prm + 248u, 0);
}
void XnEfSyncSlow(CpuContext* ctx) { if (ctx != &g_ctx && g_efBusy) Wait(); }
void XnEfJoin(CpuContext* ctx, uint32_t r1) {
    if (ctx == &g_ctx) return;
    if (g_efBusy) Wait();
    if (g_count) { const uint32_t n = g_count; g_count = 0; if (MemoryInline::FlatRead32(kGate) != 0) Run(ctx, r1 - 0x40u, n); }
}
}
