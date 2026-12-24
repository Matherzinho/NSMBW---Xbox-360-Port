// the game's own program, read from the player's disc when the port starts. Until an earlier build the .xex carried a copy of
// main.dol's sections and of the four modules (7.6 MB of the game). They come from sys/main.dol and files/rels/*.rel.LZ
// now: the modules are unpacked and linked here at the addresses the translation was made for (relproto.py has the
// same in Python), and every piece is checked against a CRC, so another revision or a damaged copy stops with a message.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifndef XN_EXE_HOST
#include "memory.h"
#include "xsdk/log.h"
#define EXE_LOG(...) xsdk_log_write(__VA_ARGS__)
#else
#define EXE_LOG(...) (std::printf(__VA_ARGS__), std::printf("\n"))
#endif

namespace {
struct Dol { uint32_t at, size, crc; };
struct Rel { const char* name; uint32_t at, size, crc; };
#include "xn_execrc.h"      // kDol, kRel (made by tools/make_execrc.py)
uint8_t* g_rel[4];

uint32_t R32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
void W32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
void W16(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }

uint32_t Crc(const uint8_t* p, uint32_t n) {
    static uint32_t t[256];
    if (!t[1]) for (uint32_t i = 0; i < 256; ++i) { uint32_t c = i; for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; t[i] = c; }
    uint32_t c = ~0u;
    while (n--) c = t[(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}
uint8_t* Load(const char* path, uint32_t& size) {
    FILE* const f = std::fopen(path, "rb");
    if (!f) { EXE_LOG("nsmbw360: exe: no %s", path); return nullptr; }
    std::setvbuf(f, nullptr, _IONBF, 0);
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    uint8_t* p = n > 0 && n < (32 << 20) ? static_cast<uint8_t*>(std::malloc((size_t)n)) : nullptr;
    if (p && std::fread(p, 1, (size_t)n, f) != (size_t)n) { std::free(p); p = nullptr; }
    std::fclose(f);
    size = p ? (uint32_t)n : 0;
    if (!p) EXE_LOG("nsmbw360: exe: %s could not be read (%ld bytes)", path, n);
    return p;
}
// Nintendo's LZ10 and LZ11, never past either end
uint8_t* Unpack(const uint8_t* d, uint32_t n, uint32_t& size) {
    if (n < 8 || (d[0] != 0x10 && d[0] != 0x11)) return nullptr;
    const bool big = d[0] == 0x11;
    size = d[1] | uint32_t(d[2]) << 8 | uint32_t(d[3]) << 16;
    if (!size) return nullptr;
    uint8_t* const o = static_cast<uint8_t*>(std::malloc(size));
    if (!o) return nullptr;
    uint32_t p = 4, at = 0;
    while (at < size) {
        if (p >= n) { std::free(o); return nullptr; }
        const uint32_t flags = d[p++];
        for (uint32_t bit = 0x80; bit && at < size; bit >>= 1) {
            if (p + ((flags & bit) ? 4u : 1u) > n + 3u || p >= n) { std::free(o); return nullptr; }
            if (!(flags & bit)) { o[at++] = d[p++]; continue; }
            auto b = [&](uint32_t k) -> uint32_t { return p + k < n ? d[p + k] : 0u; };
            uint32_t len, dist;
            const uint32_t top = b(0) >> 4;
            if (!big) { len = top + 3; dist = ((b(0) & 15) << 8 | b(1)) + 1; p += 2; }
            else if (top == 0) { len = (b(0) << 4 | b(1) >> 4) + 0x11; dist = ((b(1) & 15) << 8 | b(2)) + 1; p += 3; }
            else if (top == 1) { len = ((b(0) & 15) << 12 | b(1) << 4 | b(2) >> 4) + 0x111; dist = ((b(2) & 15) << 8 | b(3)) + 1; p += 4; }
            else { len = top + 1; dist = ((b(0) & 15) << 8 | b(1)) + 1; p += 2; }
            if (dist > at) { std::free(o); return nullptr; }
            for (; len && at < size; --len, ++at) o[at] = o[at - dist];
        }
    }
    return o;
}
struct Module { uint8_t* file; uint32_t size, base, bss, end; uint32_t sec[32], secs; };

bool Modules(const char* folder) {
    Module m[4] = {};
    bool ok = true;
    for (int i = 0; i < 4 && ok; ++i) {
        char path[96]; std::snprintf(path, sizeof path, "%s/files/rels/%s.rel.LZ", folder, kRel[i].name);
        uint32_t n = 0;
        uint8_t* const packed = Load(path, n);
        if (packed) m[i].file = Unpack(packed, n, m[i].size);
        std::free(packed);
        const uint8_t* const f = m[i].file;
        ok = f && m[i].size > 0x4C && R32(f) == uint32_t(i + 1);
        if (!ok) { EXE_LOG("nsmbw360: exe: %s is not the module expected", path); break; }
        const uint32_t secs = m[i].secs = R32(f + 12), info = R32(f + 16);
        ok = secs <= 32 && info < m[i].size && info + secs * 8 <= m[i].size;
        for (uint32_t s = 0; ok && s < secs; ++s) {
            const uint32_t o = R32(f + info + 8 * s) & ~1u, z = R32(f + info + 8 * s + 4);
            m[i].sec[s] = o;
            if (o && o + z > m[i].end) m[i].end = o + z;
        }
        m[i].base = kRel[i].at; m[i].end = (m[i].end + 7) & ~7u; m[i].bss = m[i].base + m[i].end;
        ok = ok && m[i].end <= kRel[i].size && m[i].end <= m[i].size;
    }
    for (int i = 0; i < 4 && ok; ++i) {
        uint8_t* const out = static_cast<uint8_t*>(std::calloc(1, kRel[i].size));
        if (!out) { ok = false; break; }
        g_rel[i] = out;
        const uint8_t* const f = m[i].file; const uint32_t size = m[i].size;
        std::memcpy(out, f, m[i].end);
        const uint32_t imp = R32(f + 0x28), impSize = R32(f + 0x2C);
        for (uint32_t k = imp; ok && k + 8 <= imp + impSize && k + 8 <= size; k += 8) {
            const uint32_t from = R32(f + k);
            uint32_t p = R32(f + k + 4), at = 0;
            if (from > 4) { ok = false; break; }
            for (;; p += 8) {
                if (p + 8 > size) { ok = false; break; }
                const uint32_t step = uint32_t(f[p]) << 8 | f[p + 1], type = f[p + 2], sec = f[p + 3], add = R32(f + p + 4);
                if (type == 203) break;                                       // the list's end
                if (type == 202) { if (sec >= m[i].secs) { ok = false; break; } at = m[i].sec[sec]; continue; }
                at += step;
                if (type == 201 || type == 0) continue;
                if (at + 4 > m[i].end) { ok = false; break; }
                uint32_t s = add;
                if (from) { const Module& t = m[from - 1]; if (sec >= t.secs) { ok = false; break; } s += t.sec[sec] ? t.base + t.sec[sec] : t.bss; }
                const uint32_t pc = m[i].base + at;
                switch (type) {
                case 1: W32(out + at, s); break;
                case 4: W16(out + at, s); break;
                case 5: W16(out + at, s >> 16); break;
                case 6: W16(out + at, (s + 0x8000u) >> 16); break;
                case 10: W32(out + at, (R32(out + at) & 0xFC000003u) | ((s - pc) & 0x03FFFFFCu)); break;
                default: ok = false;
                }
                if (!ok) break;
            }
        }
        if (ok && Crc(out, kRel[i].size) != kRel[i].crc) ok = false;
        if (!ok) EXE_LOG("nsmbw360: exe: %s is not from the PAL disc, revision 1", kRel[i].name);
    }
    for (Module& x : m) std::free(x.file);
    if (!ok) for (uint8_t*& p : g_rel) { std::free(p); p = nullptr; }
    return ok;
}
template <class Put> bool Program(const char* folder, Put put) {
    char path[96]; std::snprintf(path, sizeof path, "%s/sys/main.dol", folder);
    uint32_t n = 0;
    uint8_t* const d = Load(path, n);
    if (!d) return false;
    bool ok = n > 0x100;
    for (const Dol& want : kDol) {
        bool found = false;
        for (uint32_t s = 0; ok && s < 18 && !found; ++s) {
            const uint32_t o = R32(d + 4 * s), at = R32(d + 0x48 + 4 * s), z = R32(d + 0x90 + 4 * s);
            if (at != want.at || z != want.size || o > n || z > n - o || Crc(d + o, z) != want.crc) continue;
            found = put(want.at, d + o, z);
        }
        if (!found) { EXE_LOG("nsmbw360: exe: main.dol is not from the PAL disc, revision 1 (0x%08X)", (unsigned)want.at); ok = false; break; }
    }
    std::free(d);
    return ok;
}
} // namespace

#ifndef XN_EXE_HOST
extern "C" void InitializeDataSections() {}      // XnExeLoad did it, from XnCheckDisc
extern "C" bool XnExeLoad(const char* folder) {
    const bool ok = Program(folder, [](uint32_t at, const uint8_t* p, uint32_t n) {
        if (!Memory::Contains(at, n)) return false;
        std::memcpy(Memory::GetPointer(at, n), p, n);
        return true;
    }) && Modules(folder);
    EXE_LOG("nsmbw360: exe: the game's program %s", ok ? "read from the disc's files" : "is missing or not the right one");
    return ok;
}
// nsmbw_guest_ctor_hook.cpp, once OSInit is done with the arena the modules live in
extern "C" void XnExeModules() {
    for (int i = 0; i < 4; ++i) {
        if (!g_rel[i]) continue;
        if (Memory::Contains(kRel[i].at, kRel[i].size)) std::memcpy(Memory::GetPointer(kRel[i].at, kRel[i].size), g_rel[i], kRel[i].size);
        std::free(g_rel[i]); g_rel[i] = nullptr;
    }
}
#else
int main(int c, char** v) {
    if (c < 2) return 2;
    const bool a = Program(v[1], [](uint32_t, const uint8_t*, uint32_t) { return true; }), b = Modules(v[1]);
    std::printf("main.dol %d, modules %d\n", a, b);
    return a && b ? 0 : 1;
}
#endif
