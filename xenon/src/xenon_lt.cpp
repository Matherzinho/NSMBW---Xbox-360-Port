// an earlier build. The toon lighting's textures (EGG's LightTexture: a ramp per light drawn into a corner of the screen and copied,
// about twenty a frame, 802CD7A0): drawn again only when something they are made of changed. They come from the lights
// (direction in the camera's space, colour, strength), the ambient colour and the texture's own settings, and the
// game's camera does not turn, so they are the same nearly every frame. Not drawing them keeps last frame's copies
// (XnKeepCopies: the renderer lets go of a copy after two frames). zlt0.txt: drawn every frame, as before.
#include "xenon/xenon_fx.h"
#include <xsdk/log.h>
#include <cstdio>
extern "C" {
void func_802CD7A0(CpuContext* MKW_RESTRICT ctx);
uint32_t g_ltRecord = 0, g_ltCount = 0; const void* g_ltDest[64];       // GXCopyTex notes its destinations while recording
void XnKeepCopies(const void* const* dest, uint32_t n);
}
namespace {
inline uint32_t R(uint32_t a) { return MemoryInline::FlatRead32(a); }
inline uint32_t B(uint32_t a) { return R(a & ~3u) >> (24u - 8u * (a & 3u)) & 255u; }
inline uint32_t H(uint32_t a) { return R(a & ~3u) >> (16u - 8u * (a & 2u)) & 0xFFFFu; }
inline bool Ram(uint32_t a) { return (a >= 0x80000000u && a < 0x81800000u) || (a >= 0x90000000u && a < 0x94000000u); }
struct Memo { uint32_t mgr, frame, n; uint64_t key; const void* dest[64]; } g_memo[4];
uint32_t g_drawn = 0, g_kept = 0, g_last = 0;
bool Key(uint32_t r13, uint32_t mgr, const float* f, uint64_t& key) {
    uint32_t h1 = 2166136261u, h2 = 0x9E3779B9u;
    auto Add = [&](uint32_t v) { h1 = (h1 ^ v) * 16777619u; h1 ^= h1 >> 15; h2 = (h2 + v) * 2246822519u; h2 ^= h2 >> 13; };
    auto Words = [&](uint32_t a, uint32_t n) { for (uint32_t i = 0; i < n; ++i) Add(R(a + 4u * i)); };
    for (int i = 0; i < 4; ++i) { union { float f; uint32_t u; } v{f[i]}; Add(v.u); }
    Add(B(mgr + 4u)); Add(H(mgr + 6u)); Add(R(mgr + 8u)); Add(R(mgr + 12u));
    Add(H(r13 - 23352u)); Add(R(r13 - 18280u)); Add(R(r13 - 18276u)); Add(R(r13 - 18272u)); Add(R(r13 - 18260u)); Add(R(r13 - 18352u));
    const uint32_t count = H(mgr + 6u), list = R(mgr + 8u);
    if (!count || count > 48u || !Ram(list)) return false;
    uint32_t seen[8]; uint32_t sets = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t t = R(list + 4u * i);
        if (!Ram(t)) return false;
        Add(t); Words(t, 29u);                       // up to 116: the rest is the drawing's own scratch
        const uint32_t n = B(t + 52u);
        if (n > 128u || !Ram(R(t + 68u)) || !Ram(R(t + 72u)) || !Ram(R(t + 76u))) return false;
        Words(R(t + 68u), n);
        for (uint32_t k = 0; k < n; ++k) Add(B(R(t + 72u) + k) << 8 | B(R(t + 76u) + k));
        const uint32_t lights = R(t + 48u);
        if (!Ram(lights)) return false;
        bool had = false;
        for (uint32_t k = 0; k < sets; ++k) had |= seen[k] == lights;
        if (!had) {
            const uint32_t m = H(lights + 20u), at = R(lights + 24u);
            if (m > 128u || !Ram(at)) return false;
            for (uint32_t k = 0; k < m; ++k) {
                const uint32_t l = R(at + 4u * k);
                Add(l);
                if (!l) break;
                if (!Ram(l)) return false;
                const uint32_t on = H(l + 104u) & 0x21u;   // what 802CCA20 and 802CA120 read of a light
                Add(on);
                if (on == 0x21u) { Add(H(l + 4u)); Add(R(l + 48u)); Add(R(l + 56u)); Add(R(l + 120u)); Words(l + 148u, 3u); }
            }
            if (sets < 8u) seen[sets++] = lights;
        }
        if (B(t + 54u) & 1u) {                       // its ambient colour
            const uint32_t a = R(lights + 12u), c = Ram(a) ? R(a + 12u) : 0;
            if (!Ram(c)) return false;
            Words((c + B(t + 53u) * 12u) & ~3u, 2u);
        }
    }
    key = (uint64_t)h1 << 32 | h2;
    return true;
}
}
// 802CD7A0(manager, x, y, w, h) whole. 1: done here.
extern "C" uint32_t XnLightTex(CpuContext* ctx) {
    const uint32_t mgr = ctx->gpr[3];
    static const bool off = [] { FILE* f = std::fopen("game:/zlt0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (off || g_ltRecord) return 0;
    const uint32_t r13 = ctx->gpr[13], mask = 1u << B(R(mgr + 12u) + 29u), frame = R(r13 - 21304u);
    if (!(B(mgr + 4u) & 16u) || (R(mgr + 16u) & mask) || !H(mgr + 6u)) return 0;
    if (frame - g_last >= 600u) {
        if (g_drawn + g_kept) xsdk_log_write("nsmbw360: light textures: drawn %u times in %u frames, kept %u", g_drawn, frame - g_last, g_kept);
        g_last = frame; g_drawn = g_kept = 0;
    }
    const float f[4] = {(float)ctx->fpr[1].d, (float)ctx->fpr[2].d, (float)ctx->fpr[3].d, (float)ctx->fpr[4].d};
    Memo* m = &g_memo[0];
    for (Memo& c : g_memo) { if (c.mgr == mgr) { m = &c; break; } if (c.frame < m->frame) m = &c; }
    uint64_t key = 0;
    const bool ok = Key(r13, mgr, f, key);
    if (ok && m->mgr == mgr && m->key == key && m->n && m->frame + 1u == frame) {
        m->frame = frame; ++g_kept;
        static const bool walk = [] { FILE* f = std::fopen("game:/zltk.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();   // all of it but the copies
        if (walk) { g_ltRecord = 2; func_802CD7A0(ctx); g_ltRecord = 0; XnKeepCopies(m->dest, m->n); return 1; }
        MemoryInline::FlatWrite32(mgr + 16u, R(mgr + 16u) | mask);
        XnKeepCopies(m->dest, m->n);
        return 1;
    }
    g_ltRecord = 1; g_ltCount = 0; ++g_drawn;
    func_802CD7A0(ctx);
    g_ltRecord = 0;
#ifdef XN_LTDIAG
    static uint32_t said = 0;
    if (said++ < 60) {
        xsdk_log_write("nsmbw360: lt: drawn at %u: %u textures, %u copies, ok %u, flags %02X %02X, +16 %08X", frame, H(mgr + 6u), g_ltCount, ok, B(mgr + 4u), B(mgr + 5u), R(mgr + 16u));
        for (uint32_t i = 0; i < g_ltCount && i < 24u && said < 6; ++i) xsdk_log_write("nsmbw360: lt:   to %p", g_ltDest[i]);
    }
#endif
    m->mgr = mgr; m->frame = frame; m->key = key; m->n = ok && g_ltCount <= 64u ? g_ltCount : 0;
    for (uint32_t i = 0; i < m->n; ++i) m->dest[i] = g_ltDest[i];
    return 1;
}
