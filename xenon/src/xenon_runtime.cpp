#include <algorithm>
#include <cstring>
// What main.cpp gives the rest of the runtime on the PC and nsmbw_runtime_shims.cpp doesn't, for the Xbox 360. The
// product's own main (product/nsmbw_product.cpp) is the entry point.
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <new>
#include <string>
#include <string_view>

#include <SDL3/SDL.h>
#include <aurora/aurora.h>

#include "abi_bridge.h"
#include "guest_interrupt_context.h"
#include "memory.h"

extern "C" {
#include <xsdk/thread.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>
}

extern "C" void xsdk_log_write(const char* fmt, ...);
extern "C" unsigned XenonGxFrame();
extern "C" unsigned XenonGxDraws();
extern "C" unsigned XenonGxTexMB();
extern "C" unsigned XenonFreeKB();
extern "C" unsigned GuestFiberStackPeakKB();
extern "C" void XenonGpuPoll();
void XenonLogStart();   // xenon_log.cpp
void XenonLogStop();

extern "C" volatile unsigned g_gameFrameStartTb;
#if defined(XN_FNSAMPLE)
extern "C" void XnSampleTick(bool);
#endif   // xenon_gx.cpp: when the game's current frame began
namespace {
// A sampling profiler for the log: another hardware thread reads, 1000 times a second, the newest guest call
// DiagRecentCalls (abi_bridge.h) holds, and every 10000 samples logs the 16 most frequent callees with their most
// frequent caller (ctx->lr). It names the last function called, not the one running, so short leaf calls weigh more;
// enough to see where the frame time goes. Addresses resolve with nsmbw-xenon/where.sh.
struct ProfSlot { uint32_t addr, count, lr, lrCount; };
constexpr uint32_t kProfSlots = 4096;
ProfSlot g_prof[kProfSlots];

void ProfAdd(uint32_t addr, uint32_t lr) {
    for (uint32_t i = (addr >> 2) * 2654435761u % kProfSlots, n = 0; n < kProfSlots; ++n, i = (i + 1) % kProfSlots) {
        ProfSlot& p = g_prof[i];
        if (p.count == 0) { p = ProfSlot{addr, 1, lr, 1}; return; }
        if (p.addr != addr) continue;
        ++p.count;
        if (p.lr == lr) ++p.lrCount;
        else if (p.lrCount-- == 0) { p.lr = lr; p.lrCount = 1; }   // the majority caller, roughly
        return;
    }
}

// The same, only for samples taken while the game's frame has run 40 ms or more: what the hitches (scene changes,
// loads) spend their time in. Logged every 2000 such samples. zhprof0.txt: off.
ProfSlot g_hprof[kProfSlots];
void HProfAdd(uint32_t addr, uint32_t lr) {
    for (uint32_t i = (addr >> 2) * 2654435761u % kProfSlots, n = 0; n < kProfSlots; ++n, i = (i + 1) % kProfSlots) {
        ProfSlot& p = g_hprof[i];
        if (p.count == 0) { p = ProfSlot{addr, 1, lr, 1}; return; }
        if (p.addr != addr) continue;
        ++p.count;
        if (p.lr == lr) ++p.lrCount;
        else if (p.lrCount-- == 0) { p.lr = lr; p.lrCount = 1; }
        return;
    }
}
uint32_t ProfThread(void*) {
    uint32_t samples = 0, idle = 0, lastNext = 0;
    for (;;) {
        xsdk_thread_sleep(1);
        const uint32_t next = DiagRecentCalls::g_next.load(std::memory_order_relaxed);
        if (next == lastNext) { ++idle; }    // no call since the last sample: one function ran the whole time
        lastNext = next;
        const uint32_t slot = (next - 1) % static_cast<uint32_t>(DiagRecentCalls::kCapacity);
        ProfAdd(DiagRecentCalls::g_addrs[slot], DiagRecentCalls::g_lrs[slot]);
#if defined(XN_FNSAMPLE)
        { uint32_t tb0; asm volatile("mftb %0" : "=r"(tb0)); const uint32_t st0 = g_gameFrameStartTb; XnSampleTick(st0 && tb0 - st0 >= 49875u * 20u); }
#endif
        {
            static const bool hon = [] { FILE* f = std::fopen("game:/zhprof0.txt", "rb"); if (f) std::fclose(f); return f == nullptr; }();
            static uint32_t hsamples = 0, hidle = 0, hlastNext = 0;
            uint32_t tb; asm volatile("mftb %0" : "=r"(tb));
            const uint32_t start = g_gameFrameStartTb;
            if (hon && start && tb - start >= 49875u * 20u) {   // 20 ms of the 49.875 MHz time base
                if (next == hlastNext) ++hidle;
                HProfAdd(DiagRecentCalls::g_addrs[slot], DiagRecentCalls::g_lrs[slot]);
                if (++hsamples >= 2000) {
                    ProfSlot top[24] = {};
                    for (const ProfSlot& p : g_hprof)
                        for (int k = 0; k < 24; ++k)
                            if (p.count > top[k].count) { for (int m = 23; m > k; --m) top[m] = top[m - 1]; top[k] = p; break; }
                    xsdk_log_write("nsmbw360: hprof: %u samples in frames past 20 ms, %u with no new call", hsamples, hidle);
                    for (const ProfSlot& p : top)
                        if (p.count) xsdk_log_write("nsmbw360: hprof: %5.1f%% %08X from %08X", 100.0 * p.count / hsamples, p.addr, p.lr);
                    for (ProfSlot& p : g_hprof) p = ProfSlot{};
                    hsamples = hidle = 0;
                }
            }
            hlastNext = next;
        }
        XenonGpuPoll();
        {   // A heartbeat every 2 s in nsmbw360-live.log, flushed to the disk each time: the main log loses its tail when
            // the console stops the title, this one shows when the game stopped and what it was doing.
            static FILE* live = std::fopen("game:\\nsmbw360-live.log", "wb");
            static Uint64 lastBeat = 0;
            static unsigned lastFrame = 0, lastCalls = 0;
            const Uint64 now = SDL_GetTicks();
            if (live && now - lastBeat >= 10000) {
                const unsigned frame = XenonGxFrame();
                MM_QUERY_STATISTICS_RESULT mm = {};
                mm.size = sizeof mm;
                const unsigned freeMB = MmQueryStatistics(&mm) >= 0 ? mm.title.available_pages / 256u : 0u;
                std::fprintf(live, "t=%u.%03u frame=%u (+%u) draws=%u tex=%uMB free=%uMB stk=%uKB calls=+%u last=%08X from %08X\n", (unsigned)(now / 1000), (unsigned)(now % 1000),
                             frame, frame - lastFrame, XenonGxDraws(), XenonGxTexMB(), freeMB, GuestFiberStackPeakKB(), next - lastCalls, DiagRecentCalls::g_addrs[slot], DiagRecentCalls::g_lrs[slot]);
                // The frame count stuck for 6 s: the guest calls the game was making, once per stall.
                static unsigned stuckBeats = 0, dumpedAt = ~0u;
                stuckBeats = frame == lastFrame ? stuckBeats + 1 : 0;
                if (stuckBeats >= 1 && dumpedAt != frame) {
                    dumpedAt = frame;
                    std::fprintf(live, "stalled at frame %u, last guest calls (newest first):\n", frame);
                    for (unsigned k = 1; k <= 24; ++k) {
                        const uint32_t sl = (next - k) % static_cast<uint32_t>(DiagRecentCalls::kCapacity);
                        std::fprintf(live, "  %08X from %08X\n", DiagRecentCalls::g_addrs[sl], DiagRecentCalls::g_lrs[sl]);
                    }
                }
                std::fflush(live);
                lastBeat = now; lastFrame = frame; lastCalls = next;
            }
        }
        if (++samples < 10000) continue;
        ProfSlot top[16] = {};
        for (const ProfSlot& p : g_prof)
            for (int k = 0; k < 16; ++k)
                if (p.count > top[k].count) { for (int m = 15; m > k; --m) top[m] = top[m - 1]; top[k] = p; break; }
        xsdk_log_write("nsmbw360: prof: %u samples, %u with no new call", samples, idle);
        for (const ProfSlot& p : top)
            if (p.count) xsdk_log_write("nsmbw360: prof: %5.1f%% %08X from %08X", 100.0 * p.count / samples, p.addr, p.lr);
#if defined(NSMBW_TBPROF)
        {   // by timebase ticks (abi_bridge.h Push): each callee gets the time up to the next call
            struct Top { uint32_t addr, ticks; } best[24] = {};
            uint64_t total = 0;
            for (size_t i = 0; i < DiagRecentCalls::kTbSlots; ++i) {
                const uint32_t tk = DiagRecentCalls::g_tbAcc[i];
                if (!tk) continue;
                total += tk;
                for (int k = 0; k < 24; ++k)
                    if (tk > best[k].ticks) { for (int m = 23; m > k; --m) best[m] = best[m - 1]; best[k] = Top{DiagRecentCalls::g_tbAddr[i], tk}; break; }
                DiagRecentCalls::g_tbAcc[i] = 0;
            }
            xsdk_log_write("nsmbw360: tbprof: total %.2f s", total / 49875000.0);
            for (const Top& b : best)
                if (b.ticks) xsdk_log_write("nsmbw360: tbprof: %5.1f%% %08X", 100.0 * b.ticks / (double)(total ? total : 1), b.addr);
        }
        {   // the same, only for time inside the audio poll
            struct Top { uint32_t addr, ticks; } best[16] = {};
            uint64_t total = 0;
            for (size_t i = 0; i < DiagRecentCalls::kTbSlots; ++i) {
                const uint32_t tk = DiagRecentCalls::g_tbAudio[i];
                if (!tk) continue;
                total += tk;
                for (int k = 0; k < 16; ++k)
                    if (tk > best[k].ticks) { for (int m = 15; m > k; --m) best[m] = best[m - 1]; best[k] = Top{DiagRecentCalls::g_tbAddr[i], tk}; break; }
                DiagRecentCalls::g_tbAudio[i] = 0;
            }
            xsdk_log_write("nsmbw360: tbaudio: total %.2f s", total / 49875000.0);
            for (const Top& b : best)
                if (b.ticks) xsdk_log_write("nsmbw360: tbaudio: %5.1f%% %08X", 100.0 * b.ticks / (double)(total ? total : 1), b.addr);
        }
#endif
        for (ProfSlot& p : g_prof) p = ProfSlot{};
        samples = idle = 0;
    }
    return 0;
}

// A CPU fault: what it was and where, into nsmbw360-crash.log (the main log loses its tail when the title ends).
volatile uint32_t g_inFault = 0;
int32_t FaultHandler(uint32_t first, uint32_t, uint32_t, uint32_t) {
    if (__atomic_exchange_n(&g_inFault, 1u, __ATOMIC_ACQUIRE)) return 0;   // a fault in here: pass it on
    const uint32_t* ptrs = reinterpret_cast<const uint32_t*>(first);
    const uint32_t* rec = reinterpret_cast<const uint32_t*>(ptrs[0]);
    const uint8_t* ctx = reinterpret_cast<const uint8_t*>(ptrs[1]);
    auto r32 = [&](uint32_t off) { uint32_t v; __builtin_memcpy(&v, ctx + off, 4); return v; };
    auto gpr = [&](int n) { return r32(0x18 + 8 * n + 4); };
    if (FILE* f = std::fopen("game:\\nsmbw360-crash.log", "wb")) {
        std::fprintf(f, "fault %08X at IAR %08X, LR %08X, r1 %08X, address %08X (%s), frame %u, hardware thread %u\n", rec[0], r32(0x08), r32(0x0C),
                     gpr(1), rec[6], rec[5] ? "write" : "read", XenonGxFrame(), xsdk_thread_hardware_thread());
        std::fprintf(f, "r3 %08X r4 %08X r5 %08X r6 %08X r30 %08X r31 %08X\n", gpr(3), gpr(4), gpr(5), gpr(6), gpr(30), gpr(31));
        std::fprintf(f, "host return addresses up the stack:\n");
        uint32_t sp = gpr(1);
        for (int k = 0; k < 24 && sp && !(sp & 7); ++k) {
            const uint32_t next = *reinterpret_cast<const uint32_t*>(sp);
            if (next <= sp || next - sp > 0x100000) break;
            std::fprintf(f, "  %08X\n", *reinterpret_cast<const uint32_t*>(next + 4));
            sp = next;
        }
        const uint32_t nx = DiagRecentCalls::g_next.load(std::memory_order_relaxed);
        std::fprintf(f, "last guest calls (newest first):\n");
        for (unsigned k = 1; k <= 24; ++k) {
            const uint32_t sl = (nx - k) % static_cast<uint32_t>(DiagRecentCalls::kCapacity);
            std::fprintf(f, "  %08X from %08X\n", DiagRecentCalls::g_addrs[sl], DiagRecentCalls::g_lrs[sl]);
        }
        std::fclose(f);
    }
    xsdk_log_write("nsmbw360: CPU fault %08X at %08X (nsmbw360-crash.log)", rec[0], r32(0x08));
    return 0;   // continue the search: the title ends as it did
}

void SetFaultHandler() {
    HANDLE kernel = 0;
    void* set = nullptr;
    if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || XexGetProcedureAddress(kernel, 0x36D, &set) < 0 || !set) {
        xsdk_log_write("nsmbw360: no fault handler (RtlSetVectoredExceptionHandler not found)");
        return;
    }
    const uint32_t h = reinterpret_cast<uint32_t>(&FaultHandler);
    const uint32_t r = reinterpret_cast<uint32_t (*)(uint32_t, uint32_t)>(set)(h, h);
    xsdk_log_write("nsmbw360: fault handler set (%08X)", r);
}

// the title ending with no CPU fault ("o jogo fechou sozinho", earlier builds: no nsmbw360-crash.log) is an uncaught
// C++ exception (std::terminate, then abort) or an exit(). Either way, what and from where into nsmbw360-crash.log,
// and the log as it is (xenon_log.cpp: xsdk_log_close also writes what the async log still holds).
void HostStack(FILE* f) {
    uint32_t sp = reinterpret_cast<uint32_t>(__builtin_frame_address(0));
    for (int k = 0; k < 24 && sp && !(sp & 7); ++k) {
        const uint32_t next = *reinterpret_cast<const uint32_t*>(sp);
        if (next <= sp || next - sp > 0x100000) break;
        std::fprintf(f, "  %08X\n", *reinterpret_cast<const uint32_t*>(next + 4));
        sp = next;
    }
}
void EndReport(const char* what) {
    if (__atomic_exchange_n(&g_inFault, 1u, __ATOMIC_ACQUIRE)) return;
    xsdk_log_write("nsmbw360: the title ends: %s, frame %u, hardware thread %u (nsmbw360-crash.log)", what, XenonGxFrame(), xsdk_thread_hardware_thread());
    if (FILE* f = std::fopen("game:\\nsmbw360-crash.log", "wb")) {
        std::fprintf(f, "%s, frame %u, hardware thread %u\nhost return addresses up the stack:\n", what, XenonGxFrame(), xsdk_thread_hardware_thread());
        HostStack(f);
        std::fclose(f);
    }
}
void OnTerminate() {
    char what[200] = "std::terminate (no exception)";
    if (std::exception_ptr e = std::current_exception()) {
        try { std::rethrow_exception(e); }
        catch (const std::exception& x) { std::snprintf(what, sizeof what, "std::terminate: uncaught %s", x.what()); }
        catch (...) { std::snprintf(what, sizeof what, "std::terminate: uncaught exception of an unknown type"); }
    }
    EndReport(what);
    std::abort();
}
void OnExit() { EndReport("exit() called"); }

// any C++ allocation that fails (the GX worker's vertex and texture lists, not only what TextureLook catches)
// first gives back a block kept aside for it and tries again; the texture cache then makes room by itself (it keeps
// 20 MB of the console's memory free). Only when both blocks are gone does std::bad_alloc come out as before.
void* g_spare[2] = {};
extern "C" uint32_t XnIoShed(uint32_t want);   // xenon_io.cpp
void OnNoMemory() {
    if (XnIoShed(8u << 20)) return;   // an earlier build
    for (void*& p : g_spare)
        if (void* b = __atomic_exchange_n(&p, nullptr, __ATOMIC_ACQ_REL)) {
            std::free(b);
            xsdk_log_write("nsmbw360: out of memory: a spare block given back (frame %u, free %u KB, textures %u MB)", XenonGxFrame(), XenonFreeKB(), XenonGxTexMB());
            return;
        }
    std::set_new_handler(nullptr);
}

void StartProfiler() {
    SetFaultHandler();
    std::set_terminate(OnTerminate);
    for (void*& p : g_spare) p = std::malloc(2u << 20);
    std::set_new_handler(OnNoMemory);
    std::atexit(OnExit);
    XenonLogStart();
    HANDLE thread = 0;
    // on hardware thread 1, not 5: 5 is the GX worker's, and every 10 s (600 frames) this thread wrote
    // nsmbw360-live.log to the disk there (the W8 map's 26-36 ms frame every 600 frames, the game waiting for the
    // worker; an earlier build found the same with the log writer). zprofhw.txt = another hardware thread.
    unsigned profHw = 1;
    if (FILE* f = std::fopen("game:/zprofhw.txt", "rb")) { int v; if (std::fscanf(f, "%d", &v) == 1 && v >= 0 && v < 6) profHw = (unsigned)v; std::fclose(f); }
    const NTSTATUS st = xsdk_thread_create_on(&thread, 64 * 1024, ProfThread, nullptr, profHw);
    xsdk_log_write("nsmbw360: profiler %s (main thread on hardware thread %u)", st >= 0 ? "started" : "didn't start",
                   xsdk_thread_hardware_thread());
}
} // namespace

void WriteFatalLog(std::string_view reason) {
    std::fflush(nullptr);
    XenonLogStop();
    const std::string text(reason.data(), reason.size());
    xsdk_log_write("nsmbw360: fatal: %s", text.c_str());
}

std::string FormatHostStackTrace(unsigned) { return {}; }

// No window on the console: Aurora's part here is only SDL (SDL-xenon), for the controllers and the sound the
// runtime reads through it. The picture is xenon_gx.cpp's.
extern bool g_skip8026C350;
AuroraInfo aurora_initialize(int, char*[], const AuroraConfig*) {
    SDL_SetHint(SDL_HINT_AUDIO_XSDK_HARDWARE_THREAD, "3");
    if (!SDL_InitSubSystem(SDL_INIT_EVENTS | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO))
        xsdk_log_write("nsmbw360: SDL_InitSubSystem failed: %s", SDL_GetError());
    else
        xsdk_log_write("nsmbw360: SDL up (controllers and sound)");
    if (FILE* f = std::fopen("game:\\fx.txt", "rb")) { std::fclose(f); g_skip8026C350 = false; }
    xsdk_log_write("nsmbw360: audio reverb %s", g_skip8026C350 ? "skipped (fx.txt turns it on)" : "on (fx.txt)");
    StartProfiler();
    return AuroraInfo{};
}

// The options menu (runtime/src/product/nsmbw_options_menu.cpp) is ImGui and is not built for the Xbox: xenon_menu.cpp
// is its Xbox side (the language menu). TakeSound must say -1 when there is none: a 0 made PlayOptionsMenuSounds in
// the KPAD override loop forever, which hung the game thread in mPad::beginPad.



// func_8026C350 -> func_801A39C0 is the game's audio effect (reverb) run on the CPU for every audio frame: 50-60 ms of
// every 100 on the Xbox 360. Skipped by default (the sound plays without the reverb tail); fx.txt beside the .xex
// turns it back on.
bool g_skip8026C350 = true;   // cleared in aurora_initialize when fx.txt is there (files aren't readable at static-init time)

// The execute (+36) and draw (+56) lists of fManager_c (0x80377D10): nodes {prev, next, owner}, fBase_c's profile at +8.
extern "C" void XenonActorCensus(unsigned frame) {
    static const unsigned lists[2] = {0x80377D10u + 36u, 0x80377D10u + 56u};
    for (int k = 0; k < 2; ++k) {
        static unsigned short count[1024];
        for (unsigned i = 0; i < 1024; ++i) count[i] = 0;
        unsigned total = 0;
        for (unsigned n = MemoryInline::FlatRead32(lists[k]); n >= 0x80000000u && total < 4000; n = MemoryInline::FlatRead32(n + 4)) {
            const unsigned o = MemoryInline::FlatRead32(n + 8);
            if (o >= 0x80000000u) ++count[MemoryInline::FlatRead16(o + 8) & 1023];
            ++total;
        }
        char line[900]; int at = 0;
        for (unsigned i = 0; i < 1024 && at < 860; ++i)
            if (count[i]) at += std::snprintf(line + at, sizeof line - at, " %u:%u", i, count[i]);
        xsdk_log_write("nsmbw360: census frame %u %s list: %u:%s", frame, k ? "draw" : "execute", total, at ? line : "");
    }
}


// The game thread, at each frame's end.
extern "C" void XenonHideBushes(unsigned frame) {
    static const bool off = [] { FILE* f = std::fopen("game:/zbush0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (off) return;
    const unsigned bg = MemoryInline::FlatRead32(0x8042A0E0u);     // dBgParameter_c: the screen's x, y, width, height
    if (bg < 0x80000000u || bg >= 0x94000000u) return;
    const bool loops = MemoryInline::FlatRead32(0x8042A4E8u) != 0;
    const double x = MemoryInline::FlatReadFloat32(bg + 56), y = MemoryInline::FlatReadFloat32(bg + 60);
    const double w = MemoryInline::FlatReadFloat32(bg + 64), h = MemoryInline::FlatReadFloat32(bg + 68);
    const bool sane = w > 100.0 && w < 4000.0 && h > 50.0 && h < 4000.0;
    constexpr double m = 400.0;
    unsigned k = 0, all = 0, hidden = 0, odd = 0;
    for (unsigned n = MemoryInline::FlatRead32(0x80377D10u + 56u); n >= 0x80000000u && ++k < 4000; n = MemoryInline::FlatRead32(n + 4)) {
        const unsigned o = MemoryInline::FlatRead32(n + 8);
        if (o < 0x80000000u || MemoryInline::FlatRead16(o + 8) != 561) continue;
        ++all;
        const double ox = MemoryInline::FlatReadFloat32(o + 172), oy = MemoryInline::FlatReadFloat32(o + 176);
        const bool away = sane && !loops && (ox < x - m || ox > x + w + m || oy > y + m || oy < y - h - m);
        const unsigned now = MemoryInline::FlatRead8(o + 292);
        if (now > 1) { ++odd; continue; }                            // not the flag this takes it for: left alone
        if (now != (away ? 0u : 1u)) MemoryInline::FlatWriteRam8(o + 292, away ? 0 : 1);
        hidden += away;
    }
    static unsigned said;
    if (all && frame % 300 == 0 && said++ < 40)
        xsdk_log_write("nsmbw360: bushes: %u, %u hidden, %u odd; screen x %.0f y %.0f w %.0f h %.0f, loop %d", all, hidden, odd, x, y, w, h, (int)loops);
}

unsigned g_texpatSelf[64]; unsigned g_texpatN;
// zlogtexpat.txt (diagnosis build with diag_texpat.py): m3d::anmTexPat_c::setFrame's calls with a frame other than 0
extern "C" void XenonDiagTexpat(unsigned self, unsigned idx, double frame, unsigned lr) {
    static const bool on = [] { FILE* f = std::fopen("game:/zlogtexpat.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    static unsigned n = 0;
    if (!on) return;
    extern unsigned g_texpatSelf[64]; extern unsigned g_texpatN;
    bool have = false;
    for (unsigned i = 0; i < g_texpatN; ++i) if (g_texpatSelf[i] == self) have = true;
    if (!have) { if (g_texpatN < 64) g_texpatSelf[g_texpatN++] = self; else g_texpatSelf[n % 64] = self; }
    if (n >= 3000) return;
    ++n;
    xsdk_log_write("nsmbw360: texpat setFrame %08X idx %u frame %.2f lr %08X", self, idx, frame, lr);
}

// diag_hit.py (diagnosis build): a translated function's entry, tag = its address
extern "C" void XenonDiagHit(unsigned tag, unsigned a, unsigned b, unsigned c) {
    static unsigned n = 0;
    if (tag == 0x80064610u && a != 221) return;
    static unsigned lt, lb; if (tag == lt && b == lb) return; lt = tag; lb = b;
    if (n++ < 400) xsdk_log_write("nsmbw360: hit %08X r3 %08X r4 %08X r5 %08X", tag, a, b, c);
}

// Free title memory in KB (the texture cache keeps clear of running the console out: xenon_gx.cpp's EvictTextures).
extern "C" unsigned XenonFreeKB() {
    MM_QUERY_STATISTICS_RESULT mm = {};
    mm.size = sizeof mm;
    return MmQueryStatistics(&mm) >= 0 ? mm.title.available_pages * 4u : ~0u;
}

#if defined(XN_FNPROF) && !defined(XN_FNSAMPLE)
// Function-time profiler (profiling build only, fnprof.sh): the translated shards are compiled with
// -finstrument-functions; each translated function's exclusive and inclusive time on the game thread, by the time
// base, logged every 600 frames. Fibers (libco) each keep their own call stack: co_switch is renamed to
// XnProfCoSwitch in this build.
#undef co_switch
extern "C" void co_switch(void*);
namespace xnprof {
struct Ent { uint32_t fn, calls; uint64_t excl, incl; uint32_t caller, callerVotes; };
constexpr uint32_t kSlots = 1u << 15;
Ent g_ent[kSlots];
struct Frame { uint32_t slot, t0; };
struct Shadow { void* handle; uint32_t depth, cur; Frame st[1024]; };
Shadow g_shadows[48];
uint32_t g_nShadows = 1;
Shadow* g_sh = &g_shadows[0];
uint32_t g_last = 0;
uint32_t g_gameR13 = 0;
uint64_t g_total = 0;
uint32_t g_calls = 0;
inline uint32_t Tb() { uint32_t t; asm volatile("mftb %0" : "=r"(t)); return t; }
inline uint32_t R13() { uint32_t r; asm volatile("mr %0,13" : "=r"(r)); return r; }
inline uint32_t SlotFor(uint32_t fn) {
    for (uint32_t i = (fn >> 2) * 2654435761u >> 17, n = 0; n < kSlots; ++n, i = (i + 1) & (kSlots - 1)) {
        Ent& e = g_ent[i];
        if (e.fn == fn) return i;
        if (e.fn == 0) { e.fn = fn; return i; }
    }
    return 0;
}
Shadow* ShadowFor(void* h) {
    for (uint32_t i = 0; i < g_nShadows; ++i) if (g_shadows[i].handle == h) return &g_shadows[i];
    if (g_nShadows < 48) { g_shadows[g_nShadows].handle = h; return &g_shadows[g_nShadows++]; }
    return &g_shadows[47];
}
}  // namespace xnprof
extern "C" {
__attribute__((no_instrument_function)) void __cyg_profile_func_enter(void* fn, void*) {
    using namespace xnprof;
    if (R13() != g_gameR13) return;
    const uint32_t t = Tb();
    Shadow* s = g_sh;
    g_ent[s->cur].excl += t - g_last;
    const uint32_t slot = SlotFor(reinterpret_cast<uint32_t>(fn));
    Ent& e = g_ent[slot];
    ++e.calls;
    ++g_calls;
    if (e.caller == s->cur) ++e.callerVotes;
    else if (e.callerVotes == 0) { e.caller = s->cur; e.callerVotes = 1; }
    else --e.callerVotes;
    if (s->depth < 1024) s->st[s->depth] = Frame{s->cur, t};
    ++s->depth;
    s->cur = slot;
    g_last = t;
}
__attribute__((no_instrument_function)) void __cyg_profile_func_exit(void*, void*) {
    using namespace xnprof;
    if (R13() != g_gameR13) return;
    const uint32_t t = Tb();
    Shadow* s = g_sh;
    g_ent[s->cur].excl += t - g_last;
    if (s->depth) {
        --s->depth;
        if (s->depth < 1024) { g_ent[s->cur].incl += t - s->st[s->depth].t0; s->cur = s->st[s->depth].slot; }
    } else s->cur = 0;
    g_last = t;
}
__attribute__((no_instrument_function)) void XnProfCoSwitch(void* to) {
    using namespace xnprof;
    const bool game = R13() == g_gameR13;
    Shadow* mine = g_sh;
    if (game) { const uint32_t t = Tb(); g_ent[mine->cur].excl += t - g_last; g_last = t; g_sh = ShadowFor(to); }
    co_switch(to);
    if (game) { g_sh = mine; }
}
// Once a game frame (GXCopyDisp, the game thread).
__attribute__((no_instrument_function)) void XnProfFrame() {
    using namespace xnprof;
    static uint32_t frames = 0, start = 0;
    if (!g_gameR13) { g_gameR13 = R13(); g_last = Tb(); start = g_last; xsdk_log_write("nsmbw360: fnprof on"); return; }
    if (++frames < 600) return;
    const uint32_t t = Tb();
    g_ent[g_sh->cur].excl += t - g_last; g_last = t;
    const double span = (double)(t - start);
    const double msPer = 1000.0 / 49875000.0 / frames;
    struct Top { uint32_t i; uint64_t v; };
    Top ex[90] = {}, in[90] = {};
    for (uint32_t i = 0; i < kSlots; ++i) {
        const Ent& e = g_ent[i];
        if (!e.calls && !e.excl) continue;
        for (int k = 0; k < 90; ++k) if (e.excl > ex[k].v) { for (int m = 89; m > k; --m) ex[m] = ex[m - 1]; ex[k] = Top{i, e.excl}; break; }
        for (int k = 0; k < 90; ++k) if (e.incl > in[k].v) { for (int m = 89; m > k; --m) in[m] = in[m - 1]; in[k] = Top{i, e.incl}; break; }
    }
    xsdk_log_write("nsmbw360: fnprof: %u frames, %.2f ms a frame on the game thread's clock, %.0f calls a frame", frames, span * msPer, g_calls / (double)frames);
    g_calls = 0;
    for (const Top& x : ex) if (x.v) xsdk_log_write("nsmbw360: fnprof excl %6.3f ms %5.1f%% %8.1f calls %08X %08X", x.v * msPer, 100.0 * x.v / span, g_ent[x.i].calls / (double)frames, g_ent[x.i].fn, g_ent[g_ent[x.i].caller].fn);
    for (const Top& x : in) if (x.v) xsdk_log_write("nsmbw360: fnprof incl %6.3f ms %5.1f%% %8.1f calls %08X %08X", x.v * msPer, 100.0 * x.v / span, g_ent[x.i].calls / (double)frames, g_ent[x.i].fn, g_ent[g_ent[x.i].caller].fn);
    for (uint32_t i = 0; i < kSlots; ++i) { g_ent[i].calls = 0; g_ent[i].excl = 0; g_ent[i].incl = 0; g_ent[i].callerVotes = 0; }
    frames = 0; start = t;
}
}  // extern "C"
#endif
#if defined(XN_FNSAMPLE)
// Sampling profiler (fnsample build, fnsample.sh): -finstrument-functions hooks only push/pop the guest function on a
// per-fiber shadow stack (a store each way, no clock); ProfThread reads the top 1000 times a second, so what is
// counted is the function actually running, with its caller. Logged every 3000 samples, slow frames (game frame
// past 20 ms) on their own.
#undef co_switch
extern "C" void co_switch(void*);
namespace xnsamp {
struct Shadow { void* handle; volatile uint32_t depth; uint32_t st[2048]; };
Shadow g_shadows[48];
uint32_t g_nShadows = 1;
Shadow* volatile g_sh = &g_shadows[0];
uint32_t g_gameR13 = 0;
inline uint32_t R13() { uint32_t r; asm volatile("mr %0,13" : "=r"(r)); return r; }
Shadow* ShadowFor(void* h) {
    for (uint32_t i = 0; i < g_nShadows; ++i) if (g_shadows[i].handle == h) return &g_shadows[i];
    if (g_nShadows < 48) { g_shadows[g_nShadows].handle = h; return &g_shadows[g_nShadows++]; }
    return &g_shadows[47];
}
struct Slot { uint32_t fn, parent, count; };
constexpr uint32_t kSlots = 65536;
struct Table { Slot s[kSlots]; uint32_t samples; };
Table g_all, g_slow;
void Add(Table& tb, uint32_t fn, uint32_t parent) {
    ++tb.samples;
    for (uint32_t i = ((fn >> 2) * 2654435761u ^ parent * 40503u) % kSlots, n = 0; n < kSlots; ++n, i = (i + 1) % kSlots) {
        Slot& p = tb.s[i];
        if (p.count == 0) { p = Slot{fn, parent, 1}; return; }
        if (p.fn == fn && p.parent == parent) { ++p.count; return; }
    }
}
void Dump(Table& tb, const char* what) {
    constexpr int N = 220;
    static Slot top[N]; for (Slot& p : top) p = Slot{};
    for (const Slot& p : tb.s)
        for (int k = 0; k < N; ++k)
            if (p.count > top[k].count) { for (int m = N - 1; m > k; --m) top[m] = top[m - 1]; top[k] = p; break; }
    xsdk_log_write("nsmbw360: fnsample %s: %u samples", what, tb.samples);
    for (const Slot& p : top)
        if (p.count) xsdk_log_write("nsmbw360: fnsample %s %5.1f%% %08X in %08X", what, 100.0 * p.count / tb.samples, p.fn, p.parent);
    for (Slot& p : tb.s) p = Slot{};
    tb.samples = 0;
}
}  // namespace xnsamp
extern "C" {
__attribute__((no_instrument_function)) void __cyg_profile_func_enter(void* fn, void*) {
    using namespace xnsamp;
    if (R13() != g_gameR13) return;
    Shadow* s = g_sh;
    const uint32_t d = s->depth;
    if (d < 2048) s->st[d] = reinterpret_cast<uint32_t>(fn);
    s->depth = d + 1;
}
__attribute__((no_instrument_function)) void __cyg_profile_func_exit(void*, void*) {
    using namespace xnsamp;
    if (R13() != g_gameR13) return;
    Shadow* s = g_sh;
    if (s->depth) s->depth = s->depth - 1;
}
__attribute__((no_instrument_function)) void XnProfCoSwitch(void* to) {
    using namespace xnsamp;
    const bool game = R13() == g_gameR13;
    Shadow* mine = g_sh;
    if (game) g_sh = ShadowFor(to);
    co_switch(to);
    if (game) g_sh = mine;
}
__attribute__((no_instrument_function)) void XnProfFrame() {
    using namespace xnsamp;
    if (!g_gameR13) { g_gameR13 = R13(); xsdk_log_write("nsmbw360: fnsample on"); }
}
// ProfThread, 1000 times a second.
__attribute__((no_instrument_function)) void XnSampleTick(bool slow) {
    using namespace xnsamp;
    if (!g_gameR13) return;
    Shadow* s = g_sh;
    const uint32_t d = s->depth;
    const uint32_t fn = d >= 1 && d <= 2048 ? s->st[d - 1] : 0;
    const uint32_t parent = d >= 2 && d <= 2048 ? s->st[d - 2] : 0;
    Add(g_all, fn, parent);
    if (slow) {   // inclusive: every function on the stack (g_slow.samples counts ticks)
        const uint32_t n = g_slow.samples;
        for (uint32_t i = 0; i < d && i < 200; ++i) Add(g_slow, s->st[i], i ? s->st[i - 1] : 0);
        g_slow.samples = n + 1;
    }
    if (g_all.samples >= 3000) Dump(g_all, "all");
    if (g_slow.samples >= 3000) Dump(g_slow, "slow");
}
}  // extern "C"
#endif
