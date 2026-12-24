// The log, written by a thread of its own. xsdk writes each line to the file on the thread that logs it, and on a USB
// stick the game's and the GX worker's threads waited for that: a block of lines every 300 frames, more at each scene.
// The link's --wrap sends every xsdk_log_write and xsdk_log_write_bytes here (link.sh); once XenonLogStart has run they
// only go to memory, written every 2 s. zlogsync.txt beside the .xex: as xsdk does it.
#if defined(__PPC__)
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <atomic>
#include <mutex>

#include <SDL3/SDL_timer.h>
#include "xsdk/kernel.h"
#include "xsdk/thread.h"

extern "C" void __real_xsdk_log_write_bytes(const char* bytes, size_t length);

namespace {
constexpr size_t kBytes = 128 * 1024;
char g_buffers[2][kBytes];
size_t g_used[2];
int g_fill = 0;                     // the one lines go to
std::mutex g_mutex;                 // those
std::mutex g_writing;               // the other one, while it is written
std::atomic<bool> g_async{false};
bool g_all = false;                 // zlogall.txt. Looked up in XenonLogStart: a missing file is itself logged (earlier builds hung on that)

// What is in memory, in order.
void Drain() {
    std::lock_guard<std::mutex> writing(g_writing);
    int full;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        full = g_fill;
        g_fill ^= 1;                // the other is empty: g_writing is held until it has been written
    }
    if (g_used[full]) __real_xsdk_log_write_bytes(g_buffers[full], g_used[full]);
    g_used[full] = 0;
}

uint32_t Writer(void*) {
    for (;;) {
        xsdk_thread_sleep(2000);
        Drain();
    }
    return 0;
}

void Put(const char* bytes, size_t length) {
    while (g_async.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (length <= kBytes - g_used[g_fill]) {
                std::memcpy(g_buffers[g_fill] + g_used[g_fill], bytes, length);
                g_used[g_fill] += length;
                return;
            }
        }
        if (length > kBytes) break;
        Drain();
    }
    __real_xsdk_log_write_bytes(bytes, length);
}
} // namespace

extern "C" void __wrap_xsdk_log_write_bytes(const char* bytes, size_t length) { Put(bytes, length); }
extern "C" void __wrap_xsdk_log_write(const char* format, ...) {
    // the statistics (a block every 5 s) are ~6 MB an hour. After the first 15 minutes they come for 10 s in every
    // 2 minutes; everything else (hitches, errors, scenes) always does. zlogall.txt: all of them, always.
    if (g_async.load(std::memory_order_relaxed)) {
        static const char* const kStats[] = {"nsmbw360: gx: ", "nsmbw360: natives: ", "nsmbw360: io: ", "nsmbw360: prof: ", "nsmbw360: hprof: "};
        const uint32_t s = (uint32_t)(SDL_GetTicks() / 1000);
        if (!g_all && s >= 900 && s % 120 >= 10)
            for (const char* k : kStats)
                if (std::strncmp(format, k, std::strlen(k)) == 0 && !std::strstr(format, "slow read") && !std::strstr(format, "failed")) return;
    }
    char line[512];                 // as long as xsdk's
    va_list args;
    va_start(args, format);
    int n = std::vsnprintf(line, sizeof line - 1, format, args);
    va_end(args);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n] = '\n';
    Put(line, (size_t)n + 1);
}

void XenonLogStart() {
    if (FILE* f = std::fopen("game:/zlogall.txt", "rb")) { std::fclose(f); g_all = true; }
    if (FILE* f = std::fopen("game:/zlogsync.txt", "rb")) { std::fclose(f); return; }
    // on hardware thread 1 (the game's pair, idle), not 5: there each write took the GX worker's core, and the
    // game waited ~10 ms for the worker a few frames after the statistics (a 25 ms frame every minute or so).
    // zloghw.txt = another hardware thread.
    int hw = 1;
    if (FILE* f = std::fopen("game:/zloghw.txt", "rb")) { int v; if (std::fscanf(f, "%d", &v) == 1 && v >= 0 && v < 6) hw = v; std::fclose(f); }
    HANDLE thread = 0;
    if (xsdk_thread_create_on(&thread, 64 * 1024, Writer, nullptr, hw) >= 0) g_async.store(true, std::memory_order_release);
}
// A fatal error: what is in memory now, and each line as it comes from here on. Never waits for a thread that may have
// died with the lock (what it was writing is lost then).
void XenonLogStop() {
    if (!g_async.exchange(false)) return;
    for (int i = 0; i < 200; ++i) {
        if (g_writing.try_lock()) {
            if (g_mutex.try_lock()) {
                const int k = g_fill;
                if (g_used[k]) __real_xsdk_log_write_bytes(g_buffers[k], g_used[k]);
                g_used[k] = 0;
                g_mutex.unlock();
                g_writing.unlock();
                return;
            }
            g_writing.unlock();
        }
        xsdk_thread_sleep(1);
    }
}
#endif

extern "C" void XnLogStop() { XenonLogStop(); }   // xenon_gx.cpp, before starting the .xex again
// the title's end (_exit: "exit: status N", then xsdk_log_close) writes what is still in memory first: the last
// ~2 s used to be lost exactly when they mattered.
extern "C" void __real_xsdk_log_close(void);
extern "C" void __wrap_xsdk_log_close(void) { XenonLogStop(); __real_xsdk_log_close(); }
