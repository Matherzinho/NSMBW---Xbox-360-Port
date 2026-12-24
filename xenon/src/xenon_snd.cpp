// an earlier build. The game's sound engine (nw4r::snd and AX, all guest code) on another core. On the Wii it is an interrupt (the
// AX frame, 801A1CE0, every 3 ms) and a thread it wakes (SoundThread, 8027BC30). Here both ran on the game's thread, all
// the frame's blocks in one go as the game fell asleep: a fifth to a quarter of a heavy frame, the waits for the mixer
// included. Now what is owed runs while the game draws: XnSndLaunch, at the frame's start (800E47D0), starts the AI tick
// on a thread of its own, with a copy of the game's context and a guest stack of its own, and the sound thread's step
// follows each AX frame right there. Drawing plays no sounds; whatever else the game calls of the engine (abi_opt.py,
// SND_SYNC) waits for it, and so does the scheduler, so no guest thread ever runs beside it. What the engine asks of the
// OS on the way (waking a thread, sending a message) is kept and done by the game's thread.
// zsnd0.txt: as before. zsndhw.txt: another hardware thread.
#include "xenon/xenon_fx.h"
#include <xsdk/log.h>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

extern "C" long xsdk_thread_move(unsigned int hardware_thread);
extern "C" {
XN_FX(fx_8027BC30); XN_FX(fx_801B2530); XN_FX(fx_801B5EC0);
volatile uint32_t g_sndBusy = 0; CpuContext* g_sndCtxPtr = nullptr;
void OS_HLE_BeginDeferredGuestCallbacks(); void OS_HLE_EndDeferredGuestCallbacks();
}
void Audio_HLE_TickOwed(CpuContext* ctx);   // audio.cpp

namespace {
constexpr uint32_t kStack = 0x93FF7000u;            // in the 128 KB kept for the IOS: the effects' stack is above, the polls' below
constexpr uint32_t kThread = 0x80412EF0u;           // the nw4r::snd::detail::SoundThread
constexpr uint32_t kQueue = kThread + 800u, kMutex = kThread + 852u;
struct Call { uint32_t fn, r3, r4, r5; };
Call g_calls[64]; uint32_t g_nCalls = 0;
alignas(16) CpuContext g_ctx;
std::atomic<uint32_t> g_go{0}, g_done{0};
std::mutex g_mutex; std::condition_variable g_wake;
int g_state = 0;                                    // 0 not started, 1 running, -1 off
bool g_frameDue = false;                            // the AX callback's message to the sound thread
uint32_t g_frames = 0, g_waits = 0, g_steps = 0, g_skips = 0, g_sent = 0, g_lost = 0; uint64_t g_workTicks = 0, g_waitTicks = 0;
inline uint32_t Tb() { uint32_t t; __asm__ volatile("mftb %0" : "=r"(t)); return t; }
bool g_hold = false; uint32_t g_holdAt = 0; const uint32_t g_holdMax = (uint32_t)(KeQueryPerformanceFrequency() / 40);
struct Who { const void* at; uint32_t ticks, n; } g_who[8];   // who waited (the last: the others)
inline void Pause() { __asm__ volatile("or 31,31,31"); }

void Main() {
    unsigned hw = 3;   // was 4, the game's own core: 0.6 ms a frame of the W8 map
    if (FILE* f = std::fopen("game:/zsndhw.txt", "rb")) { if (std::fscanf(f, "%u", &hw) != 1 || hw > 5) hw = 3; std::fclose(f); }
    xsdk_thread_move(hw);
    uint32_t seen = 0;
    for (;;) {
        for (int i = 0; i < 500 && g_go.load(std::memory_order_acquire) == seen; ++i) Pause();
        if (g_go.load(std::memory_order_acquire) == seen) {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_wake.wait(lock, [seen] { return g_go.load(std::memory_order_acquire) != seen; });
        }
        seen = g_go.load(std::memory_order_acquire);
        const uint32_t t0 = Tb();
        try { Audio_HLE_TickOwed(&g_ctx); }
        catch (...) { static int said = 0; if (said++ < 4) xsdk_log_write("nsmbw360: sound: the engine on its own thread threw; back on the game's"); g_state = -1; }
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
    g_sndBusy = 0;
}
}

extern "C" {
void XnSndSyncSlow(CpuContext* ctx) {
    if (ctx == &g_ctx || !g_sndBusy) return;
    const uint32_t w = (uint32_t)g_waitTicks;
    const void* const from = __builtin_return_address(0);
    Wait();
    const uint32_t d = (uint32_t)g_waitTicks - w;
    if (!d) return;
    int i = 0; while (i < 7 && g_who[i].at && g_who[i].at != from) ++i;
    g_who[i].at = from; g_who[i].ticks += d; ++g_who[i].n;
}
// The frame's start (800E47D0) sleeps until the picture is out: the blocks owed wait there for the drawing that follows
// (80164E90), where they cost nothing. Not past 25 ms, whatever happens.
void XnSndHold() { if (g_state == 1) { g_holdAt = Tb(); g_hold = true; } }
uint32_t XnSndHeld() { if (g_hold && Tb() - g_holdAt > g_holdMax) g_hold = false; return g_hold; }
// The OS calls the engine makes: on its own thread they are kept (1: taken). 801B2530 OSSendMessage, 801B5EC0 OSWakeupThread.
uint32_t XnSndKeep(CpuContext* ctx, uint32_t fn, uint32_t r3, uint32_t r4, uint32_t r5) {
    if (ctx != &g_ctx) return 0;
    if (fn == 0x801B2530u && r3 == kQueue && r4 == 1) { g_frameDue = true; return 1; }
    if (g_nCalls < 64) { g_calls[g_nCalls++] = Call{fn, r3, r4, r5}; ++g_sent; } else ++g_lost;
    return 1;
}
// After the AX callback, on the engine's thread (audio.cpp): the sound thread's step, when the callback asked for it.
void XnSndAfterCallback(CpuContext* ctx) {
    if (ctx != &g_ctx || !g_frameDue) return;
    g_frameDue = false; ++g_steps;
    fx_8027BC30(ctx, kStack, kThread, 0, 0, 0, 0, 0, 0.0, 0.0, 0.0, 0.0);
}
// On the game's thread, the engine at rest: what it asked of the OS. Nobody is switched to here, only made ready.
void XnSndFlush(CpuContext* ctx, uint32_t r1) {
    if (g_sndBusy) Wait();
    if (!g_nCalls) return;
    OS_HLE_BeginDeferredGuestCallbacks();
    for (uint32_t i = 0; i < g_nCalls; ++i) {
        const Call c = g_calls[i];
        (c.fn == 0x801B2530u ? fx_801B2530 : fx_801B5EC0)(ctx, r1 - 0x40u, c.r3, c.r4, c.r5, 0, 0, 0, 0.0, 0.0, 0.0, 0.0);
    }
    g_nCalls = 0;
    OS_HLE_EndDeferredGuestCallbacks();
}
void XnSndLaunch(CpuContext* ctx, uint32_t r1) {
    if (g_state < 0 || ctx == &g_ctx) return;
    if (g_state == 0) {
        g_state = -1;
        if (FILE* f = std::fopen("game:/zsnd0.txt", "rb")) { std::fclose(f); return; }
        if (!Memory::Contains(kStack - 0x7000u, 0x7800u)) return;
        try { std::thread([] { Main(); }).detach(); } catch (...) { return; }
        g_sndCtxPtr = &g_ctx; g_state = 1;
        xsdk_log_write("nsmbw360: sound: the engine runs on its own thread");
    }
    g_hold = false;
    XnSndFlush(ctx, r1);
    // The sound thread up and asleep on its empty queue, its mutex free (no sleeping guest thread holds the engine).
    if (MemoryInline::FlatRead32(kQueue + 0x14u) == 0 || MemoryInline::FlatRead32(kQueue + 0x1Cu) != 0 ||
        MemoryInline::FlatRead32(kMutex + 8u) != 0) {
        // (Not the MSR's interrupt bit: it is never set in the game thread's context, as nothing here boots it on.)
        if (++g_skips % 600 == 0) xsdk_log_write("nsmbw360: sound: %u frames skipped: queue %08X, %u in it, mutex owner %08X", g_skips, MemoryInline::FlatRead32(kQueue + 0x14u), MemoryInline::FlatRead32(kQueue + 0x1Cu), MemoryInline::FlatRead32(kMutex + 8u));
        return;
    }
    g_ctx = *ctx;
    g_ctx.gpr[1] = kStack;
    g_sndBusy = 1;
    { std::lock_guard<std::mutex> lock(g_mutex); g_go.store(g_go.load(std::memory_order_relaxed) + 1, std::memory_order_release); }
    g_wake.notify_one();
    if (++g_frames % 600 == 0) {
        const double ms = 1000.0 / (double)KeQueryPerformanceFrequency();
        xsdk_log_write("nsmbw360: sound: %.2f ms a frame on its own thread in %.1f steps, the game waited %.2f ms (%u times in 600); %u OS calls kept, %u lost, %u frames skipped",
                       g_workTicks * ms / 600, g_steps / 600.0, g_waitTicks * ms / 600, g_waits, g_sent, g_lost, g_skips);
        for (const Who& w : g_who) if (w.ticks * ms / 600 > 0.02) xsdk_log_write("nsmbw360: sound: waited %.2f ms a frame at %p (%u)", w.ticks * ms / 600, w.at, w.n);
        for (Who& w : g_who) w = Who{};
        g_workTicks = g_waitTicks = 0; g_waits = g_steps = g_sent = g_skips = 0;
    }
}
}
