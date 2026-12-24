// Disc reads from the host's files (dvd.cpp), for a slow drive such as a USB stick. The game's reads stay synchronous:
// what changes is that files stay open, bytes go straight to their destination, and once a file is seen being read in
// order (music, a piece at a time during play) a thread reads the rest of it into memory ahead of the game. Files:
// zioahead0.txt beside the .xex turns that off.
#if defined(__PPC__)
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <unordered_set>

extern "C" void xsdk_log_write(const char* format, ...);
extern "C" long xsdk_thread_move(unsigned int hardware_thread);

namespace {

constexpr uint32_t kWhole = 8u << 20;      // the music being played, whole (the biggest file is 7.2 MB)
constexpr uint32_t kPiece = 32u << 10;     // read at a time, so that the game never waits for more than one

using Clock = std::chrono::steady_clock;
uint64_t Us(Clock::time_point a) { return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - a).count(); }

struct Handle { std::string path; FILE* f = nullptr; uint32_t used = 0; };
Handle g_handles[16];
uint32_t g_handleClock = 0;
std::mutex g_drive;                         // g_handles and the drive
std::atomic<int> g_gameWaits{0};            // the game wants the drive: the reader lets it go first

// The file read ahead. The reader adds to its end; g_aheadHave says how far, from g_aheadFrom.
std::mutex g_mutex;                         // what follows, but not the bytes below g_aheadHave
std::condition_variable g_wake;
std::string g_aheadPath;
uint8_t* g_ahead = nullptr;
bool g_noAhead = false, g_started = false;
uint32_t g_aheadSize = 0, g_aheadFrom = 0, g_aheadHave = 0, g_gen = 0;
bool g_aheadFailed = false;
Clock::time_point g_lastHit;              // game thread only

// The last files read and where each read ended, to notice one read in order.
struct Trail { std::string path; uint32_t end = 0, inOrder = 0, used = 0; };
Trail g_trails[6];
uint32_t g_trailClock = 0;

// For the log, 300 frames at a time.
std::atomic<uint32_t> g_reads{0}, g_bytes{0}, g_hits{0}, g_opens{0}, g_worstUs{0}, g_slow{0};
std::atomic<uint64_t> g_us{0};
std::string g_worstPath;
uint32_t g_worstBytes = 0;

// Whole small files, read once (the game's thread only).
// going from the map into a course read preGame.arc (1.3 MB), CS_W2.arc (1.4 MB), roy.arc... from the drive
// every time, 300-650 ms of reads; so files up to 2 MB, 14 MB in all (music: still 256 KB, the reader has it).
constexpr uint32_t kSmallFile = 2u << 20, kSmallAll = 14u << 20, kSmallMusic = 256u << 10;
struct Small { std::string path; uint8_t* data = nullptr; uint32_t size = 0, used = 0; bool pinned = false; };
Small g_small[256];

// Short streams (fanfares, the star music) read whole in the background once: opening them took ~70 ms each.
struct Jingle { const char* name; std::string path; uint8_t* data = nullptr; uint32_t size = 0; std::atomic<bool> ready{false}; };
Jingle g_jingles[] = {
    {"down_lr.n.32.brstm"}, {"down_multi_lr.n.32.brstm"}, {"couse_clear_lr.n.32.brstm"}, {"couse_clear_zoro_lr.n.32.brstm"},
    {"multi_fail_lr.n.32.brstm"}, {"game_over_lr.n.32.brstm"}, {"all_bubble_lr.n.32.brstm"}, {"cheepfanfare_lr.ry.32.brstm"},
    {"5stars_cmplt_lr.n.32.brstm"}, {"BGM_STARCOIN_CMP1.32.brstm"}, {"BGM_STARCOIN_CMP_ALL.32.brstm"},
    {"BGM_TORIDE_CLEAR.32.brstm"}, {"BGM_SIRO_CLEAR.32.brstm"}, {"BGM_HIKOUSEN_CLEAR.32.brstm"}, {"switch_lr.n.32.brstm"},
    {"STRM_BGM_STAR.brstm"}, {"STRM_BGM_STAR_FAST.brstm"},
};
std::atomic<uint32_t> g_jingleHits{0}, g_jingleBytes{0};
Jingle* FindJingle(const std::string& path) {
    for (Jingle& j : g_jingles) if (j.ready.load(std::memory_order_acquire) && j.path == path) return &j;
    return nullptr;
}
uint32_t g_smallBytes = 0, g_smallClock = 0;
std::atomic<uint32_t> g_smallHits{0};
bool SmallOff() {
    static const bool off = [] { FILE* f = std::fopen("game:/zsmallcache0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    return off;
}
Small* FindSmall(const std::string& path) {
    for (Small& s : g_small) if (s.data != nullptr && s.path == path) { s.used = ++g_smallClock; return &s; }
    return nullptr;
}
bool ReadDrive(const std::string& path, uint32_t offset, uint32_t bytes, uint8_t* dest);
// With g_drive held: the whole file into a place, the least used one's if need be.
Small* LoadSmall(const std::string& path, uint32_t size) {
    if (SmallOff() || size == 0 || size > kSmallFile) return nullptr;
    Small* place = nullptr;
    for (Small& s : g_small) if (s.data == nullptr) { place = &s; break; }
    while (place == nullptr || g_smallBytes + size > kSmallAll) {
        Small* oldest = nullptr;
        for (Small& s : g_small) if (s.data != nullptr && !s.pinned && (oldest == nullptr || s.used < oldest->used)) oldest = &s;
        if (oldest == nullptr) return nullptr;
        std::free(oldest->data);
        g_smallBytes -= oldest->size;
        *oldest = Small{};
        if (place == nullptr) place = oldest;
    }
    uint8_t* const data = static_cast<uint8_t*>(std::malloc(size));
    if (data == nullptr) return nullptr;
    if (!ReadDrive(path, 0, size, data)) { std::free(data); return nullptr; }
    *place = Small{path, data, size, ++g_smallClock};
    g_smallBytes += size;
    return place;
}

// the layouts the port makes at boot (nsmbw_layout_patch.cpp: generated/*.arc) are files of their own, not in
// nsmbw.pak: opening one took ~57 ms at the title and at the map. Read into memory as they are made, kept there.
extern "C" void XnIoPreload(const char* path, uint32_t size) {
    if (size == 0 || size > kSmallFile) return;
    std::lock_guard<std::mutex> drive(g_drive);
    Small* s = FindSmall(path);
    if (s == nullptr) s = LoadSmall(path, size);
    if (s != nullptr) s->pinned = true;
    xsdk_log_write("nsmbw360: io: %s in memory (%u bytes)%s", path, size, s ? "" : ": failed");
}
// With g_drive held.
FILE* Open(const std::string& path) {
    Handle* oldest = &g_handles[0];
    for (Handle& h : g_handles) {
        if (h.f != nullptr && h.path == path) { h.used = ++g_handleClock; return h.f; }
        if (h.used < oldest->used) oldest = &h;
    }
    FILE* const f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) return nullptr;
    std::setvbuf(f, nullptr, _IONBF, 0);
    if (oldest->f != nullptr) std::fclose(oldest->f);
    *oldest = Handle{path, f, ++g_handleClock};
    g_opens.fetch_add(1, std::memory_order_relaxed);
    return f;
}
// game:\nsmbw.pak (tools/make_pak.py), every disc file in one, opened once: no lookup on the stick per file.
// zpak0.txt: off. With g_drive held.
struct PakEntry { uint32_t at, size; };
struct Pak { FILE* f = nullptr; std::unordered_map<std::string, PakEntry> index; bool tried = false; };
Pak g_pak;
std::atomic<uint32_t> g_pakReads{0};
std::string PakKey(const std::string& path) {
    std::string k = path;
    for (char& c : k) { if (c == '\\') c = '/'; else if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a'); }
    const size_t at = k.rfind("/files/");
    return at == std::string::npos ? std::string() : k.substr(at + 7);
}
uint32_t Be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
const PakEntry* PakFind(const std::string& path) {
    if (!g_pak.tried) {
        g_pak.tried = true;
        FILE* off = std::fopen("game:/zpak0.txt", "rb");
        if (off) { std::fclose(off); return nullptr; }
        FILE* const f = std::fopen("game:/nsmbw.pak", "rb");
        if (f == nullptr) { xsdk_log_write("nsmbw360: io: no nsmbw.pak, files one by one"); return nullptr; }
        uint8_t h[16];
        if (std::fread(h, 1, 16, f) != 16 || std::memcmp(h, "NPAK", 4) != 0 || Be32(h + 4) != 1) { std::fclose(f); xsdk_log_write("nsmbw360: io: nsmbw.pak is not a pak"); return nullptr; }
        const uint32_t count = Be32(h + 8), start = Be32(h + 12);
        std::vector<uint8_t> t(start > 16 ? start - 16 : 0);
        if (t.empty() || std::fread(t.data(), 1, t.size(), f) != t.size()) { std::fclose(f); xsdk_log_write("nsmbw360: io: nsmbw.pak index unreadable"); return nullptr; }
        size_t at = 0;
        for (uint32_t i = 0; i < count && at + 10 <= t.size(); ++i) {
            const uint32_t off2 = Be32(&t[at]), size = Be32(&t[at + 4]), n = (uint32_t)t[at + 8] << 8 | t[at + 9];
            if (at + 10 + n > t.size()) break;
            g_pak.index.emplace(std::string(reinterpret_cast<const char*>(&t[at + 10]), n), PakEntry{off2, size});
            at += 10 + n;
        }
        std::setvbuf(f, nullptr, _IONBF, 0);
        g_pak.f = f;
        xsdk_log_write("nsmbw360: io: nsmbw.pak: %u files", (unsigned)g_pak.index.size());
    }
    if (g_pak.f == nullptr) return nullptr;
    const auto it = g_pak.index.find(PakKey(path));
    return it == g_pak.index.end() ? nullptr : &it->second;
}
bool ReadDrive(const std::string& path, uint32_t offset, uint32_t bytes, uint8_t* dest) {
    if (const PakEntry* e = PakFind(path); e != nullptr && offset <= e->size && bytes <= e->size - offset) {
        g_pakReads.fetch_add(1, std::memory_order_relaxed);
        return std::fseek(g_pak.f, (long)(e->at + offset), SEEK_SET) == 0 && std::fread(dest, 1, bytes, g_pak.f) == bytes;
    }
    FILE* const f = Open(path);
    return f != nullptr && std::fseek(f, (long)offset, SEEK_SET) == 0 && std::fread(dest, 1, bytes, f) == bytes;
}

// files the scene changes read, from nsmbw.pak into memory in the background after the boot, in the pak's
// order (one long read), giving way whenever the game wants the drive. Folders below; the budget leaves room free:
// a probe allocates budget + kKeepFree in 8 MB blocks and frees them. zpre0.txt: off; zpremb.txt: budget in MB.
constexpr uint32_t kKeepFree = 96u << 20;
struct PreFile { uint8_t* data; uint32_t size; };
std::mutex g_preMutex;
std::atomic<bool> g_preInsert{false};   // a file is being added: its node may be what ran out of memory (XnIoShed)
std::atomic<bool> g_preStop{false};     // memory ran short once: nothing more is read ahead
std::unordered_map<std::string, PreFile> g_pre;
std::atomic<uint32_t> g_preHits{0}, g_preBytes{0}, g_preFiles{0};
bool PreWanted(const std::string& k) {
    static const char* const dirs[] = {"worldmap/", "layout/", "stage/", "env/", "effect/", "object/"};
    for (const char* d : dirs) if (k.compare(0, std::strlen(d), d) == 0) return true;
    return false;
}
uint32_t PreRank(const std::string& k) { return k.compare(0, 7, "object/") == 0 ? 1u : 0u; }   // objects last
void Prefetch() {
    xsdk_thread_move(5);
    std::this_thread::sleep_for(std::chrono::seconds(25));
    uint32_t budget = 160u << 20;
    if (FILE* f = std::fopen("game:/zpremb.txt", "rb")) { unsigned mb = 0; if (std::fscanf(f, "%u", &mb) == 1) budget = mb << 20; std::fclose(f); }
    {   // room: budget + kKeepFree, in blocks, then all freed
        std::vector<void*> blocks;
        uint32_t got = 0;
        while (got < budget + kKeepFree) { void* b = std::malloc(8u << 20); if (b == nullptr) break; blocks.push_back(b); got += 8u << 20; }
        for (void* b : blocks) std::free(b);
        xsdk_log_write("nsmbw360: io: prefetch: %u MB could be had (asked %u + %u kept free)", got >> 20, budget >> 20, kKeepFree >> 20);
        budget = got > kKeepFree ? std::min(budget, got - kKeepFree) : 0;
    }
    std::vector<std::pair<std::string, PakEntry>> todo;
    for (const auto& e : g_pak.index) if (PreWanted(e.first)) todo.push_back(e);
    std::sort(todo.begin(), todo.end(), [](const auto& a, const auto& b) { const uint32_t ra = PreRank(a.first), rb = PreRank(b.first); return ra != rb ? ra < rb : a.second.at < b.second.at; });
    uint32_t used = 0, files = 0;
    const auto t0 = Clock::now();
    for (const auto& [key, e] : todo) {
        if (g_preStop.load(std::memory_order_relaxed)) break;
        if (e.size == 0 || used + e.size > budget) continue;
        uint8_t* const data = static_cast<uint8_t*>(std::malloc(e.size));
        if (data == nullptr) break;
        bool ok = true;
        for (uint32_t at = 0; ok && at < e.size;) {
            while (g_gameWaits.load(std::memory_order_acquire) != 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            const uint32_t n = std::min<uint32_t>(e.size - at, 256u << 10);
            {
                std::lock_guard<std::mutex> drive(g_drive);
                ok = std::fseek(g_pak.f, (long)(e.at + at), SEEK_SET) == 0 && std::fread(data + at, 1, n, g_pak.f) == n;
            }
            at += n;
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        if (!ok) { std::free(data); continue; }
        {
            std::lock_guard<std::mutex> lock(g_preMutex);
            g_preInsert.store(true); g_pre.emplace(key, PreFile{data, e.size}); g_preInsert.store(false);
        }
        used += e.size; ++files;
        g_preBytes.store(used, std::memory_order_relaxed); g_preFiles.store(files, std::memory_order_relaxed);
    }
    xsdk_log_write("nsmbw360: io: prefetch done: %u files, %u MB in %.1f s", files, used >> 20, Us(t0) / 1e6);
}
bool PreCopy(const std::string& path, uint32_t offset, uint32_t bytes, void* dest) {
    if (g_preFiles.load(std::memory_order_relaxed) == 0) return false;
    const std::string k = PakKey(path);
    std::lock_guard<std::mutex> lock(g_preMutex);      // held for the copy: XnIoShed frees them
    const auto it = g_pre.find(k);
    if (it == g_pre.end() || offset > it->second.size || bytes > it->second.size - offset) return false;
    std::memcpy(dest, it->second.data + offset, bytes);
    return true;
}
} // namespace
// memory ran short: files read ahead are given back, at least `want` bytes of them if there are (objects first, then
// the biggest). Any thread; 0 when there are none or another thread has them. They are read from the drive again.
extern "C" uint32_t XnIoShed(uint32_t want) {
    if (g_preFiles.load(std::memory_order_relaxed) == 0 || g_preInsert.load()) return 0;
    std::unique_lock<std::mutex> lock(g_preMutex, std::try_to_lock);
    if (!lock.owns_lock()) return 0;
    g_preStop.store(true, std::memory_order_relaxed);
    uint32_t got = 0, n = 0;
    while (got < want && !g_pre.empty()) {
        auto pick = g_pre.begin();
        for (auto it = g_pre.begin(); it != g_pre.end(); ++it) {
            const uint32_t a = PreRank(it->first), b = PreRank(pick->first);
            if (a > b || (a == b && it->second.size > pick->second.size)) pick = it;
        }
        got += pick->second.size; ++n;
        std::free(pick->second.data);
        g_pre.erase(pick);
    }
    g_preFiles.store((uint32_t)g_pre.size(), std::memory_order_relaxed);
    if (n) xsdk_log_write("nsmbw360: io: memory short: %u files read ahead given back, %u KB (%u left)", n, got >> 10, (unsigned)g_pre.size());
    return got;
}
namespace {
void PreStart() {
    static bool started = false;
    if (started || g_pak.f == nullptr) return;
    started = true;
    if (FILE* f = std::fopen("game:/zpre0.txt", "rb")) { std::fclose(f); return; }
    std::thread(Prefetch).detach();
}

void Reader() {
    xsdk_thread_move(5);
    for (;;) {
        std::string path;
        uint32_t at, n, gen;
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_wake.wait(lock, [] { return !g_aheadFailed && !g_aheadPath.empty() && g_aheadFrom + g_aheadHave < g_aheadSize; });
            path = g_aheadPath;
            gen = g_gen;
            at = g_aheadFrom + g_aheadHave;
            n = g_aheadSize - at < kPiece ? g_aheadSize - at : kPiece;
        }
        if (g_gameWaits.load(std::memory_order_acquire) != 0) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
        bool ok;
        {
            // Into place: the game reads only below g_aheadHave, and a new file waits for g_drive (Start).
            std::lock_guard<std::mutex> drive(g_drive);
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (gen != g_gen) continue;
            }
            ok = ReadDrive(path, at, n, g_ahead + (at - g_aheadFrom));
        }
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (gen == g_gen) { if (ok) g_aheadHave += n; else g_aheadFailed = true; }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

void Jingles(std::string dir) {
    xsdk_thread_move(5);
    std::this_thread::sleep_for(std::chrono::seconds(3));
    uint32_t done = 0;
    for (Jingle& j : g_jingles) {
        const std::string path = dir + j.name;
        FILE* const f = std::fopen(path.c_str(), "rb");
        if (f == nullptr) continue;
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        uint8_t* const data = size > 0 && size <= (1 << 20) ? static_cast<uint8_t*>(std::malloc(size)) : nullptr;
        bool ok = data != nullptr;
        // In pieces, standing aside while the game waits for the drive.
        for (long at = 0; ok && at < size;) {
            while (g_gameWaits.load(std::memory_order_acquire) != 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            const long n = size - at < (long)kPiece ? size - at : (long)kPiece;
            {
                std::lock_guard<std::mutex> drive(g_drive);
                ok = std::fseek(f, at, SEEK_SET) == 0 && std::fread(data + at, 1, n, f) == (size_t)n;
            }
            at += n;
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        std::fclose(f);
        if (!ok) { std::free(data); continue; }
        j.path = path;
        j.data = data;
        j.size = (uint32_t)size;
        j.ready.store(true, std::memory_order_release);
        g_jingleBytes.fetch_add((uint32_t)size, std::memory_order_relaxed);
        ++done;
    }
    xsdk_log_write("nsmbw360: io: %u short streams in memory, %u KB", (unsigned)done, (unsigned)(g_jingleBytes.load() >> 10));
}

// The first path under Sound/ gives the stream folder.
void StartJingles(const std::string& path) {
    static bool started = false;
    if (started) return;
    static const bool off = [] { FILE* f = std::fopen("game:/zjingles0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (off) { started = true; return; }
    size_t at = path.find("Sound/");
    char sep = '/';
    if (at == std::string::npos) { at = path.find("Sound\\"); sep = '\\'; }
    if (at == std::string::npos) return;
    started = true;
    std::thread(Jingles, path.substr(0, at) + "Sound" + sep + "stream" + sep).detach();
}

// Reads `path` ahead, from its start. With g_drive held (so the reader isn't writing) and without g_mutex.
void Start(const std::string& path, uint32_t size) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_noAhead || size > kWhole || path == g_aheadPath) return;
    if (g_ahead == nullptr) {
        g_ahead = static_cast<uint8_t*>(std::malloc(kWhole));
        if (g_ahead == nullptr) { g_noAhead = true; xsdk_log_write("nsmbw360: io: no memory to read ahead"); return; }
    }
    if (!g_started) {
        g_started = true;
        std::thread(Reader).detach();
    }
    g_aheadPath = path;
    g_aheadSize = size;
    g_aheadFrom = 0;
    g_aheadHave = 0;
    g_aheadFailed = false;
    g_lastHit = Clock::now();
    ++g_gen;
    g_wake.notify_one();
}

// In UTF-16, big endian like the console.
void RenameRemote(const std::string& path, uint8_t* data, uint32_t bytes) {
    static const bool off = [] { FILE* f = std::fopen("game:/zwiiicons.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (off || path.size() < 12 || path.compare(path.size() - 11, 11, "Message.arc") != 0) return;
    static const char from[] = "Wii Remote", to[] = "Controller";
    static_assert(sizeof from == sizeof to);
    constexpr uint32_t n = sizeof from - 1;
    uint32_t found = 0;
    for (uint32_t i = 0; i + 2 * n <= bytes; i += 2) {
        uint32_t k = 0;
        while (k < n && data[i + 2 * k] == 0 && data[i + 2 * k + 1] == (uint8_t)from[k]) ++k;
        if (k != n) continue;
        for (k = 0; k < n; ++k) data[i + 2 * k + 1] = (uint8_t)to[k];
        ++found;
    }
    xsdk_log_write("nsmbw360: io: \"%s\" is \"%s\" %u times", from, to, (unsigned)found);
}

} // namespace

// for the hitch lines, all the time the game spent in reads (never reset).
std::atomic<uint64_t> g_ioUsAll{0};
extern "C" uint64_t XenonIoUsAll() { return g_ioUsAll.load(std::memory_order_relaxed); }
// On the game thread only.
bool XenonIoRead(const std::string& path, uint32_t fileSize, uint32_t offset, uint32_t bytes, uint8_t* dest) {
    static const bool init = [] {
        if (FILE* f = std::fopen("game:/zioahead0.txt", "rb")) { std::fclose(f); g_noAhead = true; }
        return true;
    }();
    (void)init;
    const auto t0 = Clock::now();
    bool hit = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        hit = path == g_aheadPath && offset >= g_aheadFrom && bytes <= g_aheadHave && offset - g_aheadFrom <= g_aheadHave - bytes;
    }
    // Only this thread starts another file, so the bytes stay while it copies them.
    bool ok = true;
    if (hit) { std::memcpy(dest, g_ahead + (offset - g_aheadFrom), bytes); g_lastHit = t0; }
    StartJingles(path);
    if (!hit) {
        if (Jingle* j = FindJingle(path); j != nullptr && offset <= j->size && bytes <= j->size - offset) {
            std::memcpy(dest, j->data + offset, bytes);
            g_jingleHits.fetch_add(1, std::memory_order_relaxed);
            g_reads.fetch_add(1, std::memory_order_relaxed);
            g_bytes.fetch_add(bytes, std::memory_order_relaxed);
            g_hits.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    Trail* t = nullptr;
    Trail* oldest = &g_trails[0];
    for (Trail& x : g_trails) {
        if (x.path == path) t = &x;
        if (x.used < oldest->used) oldest = &x;
    }
    if (t == nullptr) { *oldest = Trail{path, 0, 0, 0}; t = oldest; }
    t->used = ++g_trailClock;
    t->inOrder = offset == t->end && offset != 0 ? t->inOrder + 1 : 0;
    t->end = offset + bytes;
    const bool stream = path.size() > 6 && path.compare(path.size() - 6, 6, ".brstm") == 0 && t->inOrder >= 2;
    if (!hit || stream) {
        g_gameWaits.fetch_add(1, std::memory_order_acq_rel);
        {
            // A hit that only checks for a new stream doesn't wait for the drive.
            std::unique_lock<std::mutex> drive(g_drive, std::defer_lock);
            if (!hit) drive.lock();
            if (!hit) {
                PakFind(path); PreStart();
                {   // the order files are first asked for, for the pak's order
                    static std::unordered_set<std::string> seen;
                    const std::string k = PakKey(path);
                    if (!k.empty() && seen.insert(k).second) xsdk_log_write("nsmbw360: io: first %s", k.c_str());
                }
                if (PreCopy(path, offset, bytes, dest)) {
                    g_preHits.fetch_add(1, std::memory_order_relaxed);
                } else {
                    Small* s = FindSmall(path);
                    if (s == nullptr && fileSize <= (path.size() > 6 && path.compare(path.size() - 6, 6, ".brstm") == 0 ? kSmallMusic : kSmallFile))
                        s = LoadSmall(path, fileSize);
                    if (s != nullptr && offset <= s->size && bytes <= s->size - offset) {
                        std::memcpy(dest, s->data + offset, bytes);
                        g_smallHits.fetch_add(1, std::memory_order_relaxed);
                    } else ok = ReadDrive(path, offset, bytes, dest);
                }
            }
            // Two streams at once (music and a jingle) mustn't take the place from each other by turns.
            if (!hit && ok && stream && t0 - g_lastHit > std::chrono::seconds(2)) Start(path, fileSize);
        }
        g_gameWaits.fetch_sub(1, std::memory_order_acq_rel);
    }
    if (ok) RenameRemote(path, dest, bytes);
    const uint32_t us = (uint32_t)Us(t0);
    g_reads.fetch_add(1, std::memory_order_relaxed);
    g_bytes.fetch_add(bytes, std::memory_order_relaxed);
    if (hit) g_hits.fetch_add(1, std::memory_order_relaxed);
    g_us.fetch_add(us, std::memory_order_relaxed);
    g_ioUsAll.fetch_add(us, std::memory_order_relaxed);
    if (us > 4000) g_slow.fetch_add(1, std::memory_order_relaxed);
    { static std::atomic<uint32_t> told{0}; if (us > 8000 && told.fetch_add(1) < 400) xsdk_log_write("nsmbw360: io: slow read %.1f ms: %u bytes at %u of %s (%s)", us / 1000.0, bytes, offset, path.c_str(), hit ? "memory" : "drive"); }   // an earlier build
    if (us > g_worstUs.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_worstUs.store(us, std::memory_order_relaxed);
        g_worstPath = path;
        g_worstBytes = bytes;
    }
    return ok;
}

void XenonIoLog() {
    const uint32_t n = g_reads.exchange(0, std::memory_order_relaxed);
    const uint32_t bytes = g_bytes.exchange(0, std::memory_order_relaxed), hits = g_hits.exchange(0, std::memory_order_relaxed);
    const uint32_t opens = g_opens.exchange(0, std::memory_order_relaxed), slow = g_slow.exchange(0, std::memory_order_relaxed);
    const uint64_t us = g_us.exchange(0, std::memory_order_relaxed);
    std::string path, ahead;
    uint32_t worst, worstBytes, have, size;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        worst = g_worstUs.exchange(0, std::memory_order_relaxed);
        path = g_worstPath;
        worstBytes = g_worstBytes;
        have = g_aheadHave;
        size = g_aheadSize;
        ahead = g_aheadPath;
    }
    if (n == 0) return;
    const auto base = [](const std::string& s) { const size_t k = s.find_last_of("/\\"); return k == std::string::npos ? s : s.substr(k + 1); };
    xsdk_log_write("nsmbw360: io: small files in memory: %u KB, %u reads from them", (unsigned)(g_smallBytes >> 10), (unsigned)g_smallHits.exchange(0));
    if (g_pak.f) xsdk_log_write("nsmbw360: io: %u reads from nsmbw.pak, %u from the prefetch (%u files, %u MB in memory)", (unsigned)g_pakReads.exchange(0), (unsigned)g_preHits.exchange(0), (unsigned)g_preFiles.load(), (unsigned)(g_preBytes.load() >> 20));
    xsdk_log_write("nsmbw360: io: %u reads, %u KB in %.1f ms (%u from memory, %u files opened, %u over 4 ms); longest %.1f ms: %u bytes of %s; ahead %u of %u KB of %s",
                   (unsigned)n, (unsigned)(bytes >> 10), us / 1000.0, (unsigned)hits, (unsigned)opens, (unsigned)slow, worst / 1000.0,
                   (unsigned)worstBytes, base(path).c_str(), (unsigned)(have >> 10), (unsigned)(size >> 10), base(ahead).c_str());
}
#else
void XenonIoLog() {}
#endif
