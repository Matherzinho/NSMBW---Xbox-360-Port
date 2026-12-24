// an earlier build. NW4R's animation curves and rotation matrices, native. The console's code converts every key field through
// memory with quantised pair loads; on Xenon each of those is a store that the next load waits for. Here the fields
// are read as integers, converted together, and the same float operations follow in the same order.
// Common to games with NW4R (g3d: ResAnmChr and the like); the addresses are New Super Mario Bros. Wii's.
#include "xenon/xenon_fx.h"
#include <cstring>
#include <cstdio>

namespace {
struct alignas(16) Words { uint32_t w[8]; };
// An integer as a float through one store and one load: below 2^23 unsigned, below 2^22 signed.
inline uint32_t UBits(uint32_t v) { return 0x4B000000u | v; }
inline uint32_t SBits(int32_t v) { return 0x4B400000u + static_cast<uint32_t>(v); }
constexpr float kU = 8388608.0f, kS = 12582912.0f;
inline float F(const Words& x, int i) { return *reinterpret_cast<const volatile float*>(&x.w[i]); }
inline float Madd(float a, float b, float c) { float r; __asm__("fmadds %0,%1,%2,%3" : "=f"(r) : "f"(a), "f"(b), "f"(c)); return r; }
inline float Msub(float a, float b, float c) { float r; __asm__("fmsubs %0,%1,%2,%3" : "=f"(r) : "f"(a), "f"(b), "f"(c)); return r; }
inline uint32_t Be16(const uint8_t* p) { return *reinterpret_cast<const uint16_t*>(p); }
inline uint32_t Be32(const uint8_t* p) { return *reinterpret_cast<const uint32_t*>(p); }
inline float BeF(const uint8_t* p) { return *reinterpret_cast<const float*>(p); }
inline const uint8_t* Host(uint32_t a) { return reinterpret_cast<const uint8_t*>(MKW_FLAT_HOST(a)); }

// f rounded to zero, and whether that is f itself. One below zero for a negative f: smaller than every key.
inline int32_t Trunc(float f, bool& whole) {
    double i, n; int32_t w;
    __asm__("fctiwz %0,%1" : "=d"(i) : "d"(static_cast<double>(f)));
    __asm__("stfiwx %1,0,%2" : "=m"(w) : "d"(i), "r"(&w));
    __asm__("fctidz %0,%1\n\tfcfid %0,%0" : "=&d"(n) : "d"(static_cast<double>(f)));
    whole = n == static_cast<double>(f);
    return w;
}
struct Recip { float v[256]; Recip() { v[0] = 0.f; for (int i = 1; i < 256; ++i) v[i] = 1.f / static_cast<float>(i); } };
const Recip g_recip;

// The curve between two keys: t from the first one, rd one over their distance; values and slopes at both.
inline float Curve(float t, float rd, float v0, float v1, float s0, float s1) {
    const float a = t * rd, b = Msub(t, rd, 1.0f);
    const float c = Msub(2.0f, a, 3.0f), e = a * s1, g = t * b, dv = v0 - v1;
    const float h = Madd(b, s0, e), k = a * (c * dv);
    return Madd(g, h, Madd(a, k, v0));
}
double Old(CpuContext* ctx, XnFx fx, uint32_t r3, double f1) {
    const uint32_t r1 = ctx->gpr[1];
    fx(ctx, r1, r3, 0, 0, 0, 0, 0, f1, 0.0, 0.0, 0.0);
    return ctx->fpr[1].d;
}
inline bool Off() { static const bool off = [] { FILE* f = std::fopen("game:/znw0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }(); return off; }
}

#ifdef XN_NWCHECK   // both ways, and the largest difference in the log
#define XnKey96 N_Key96
#define XnKey48 N_Key48
#define XnKey32 N_Key32
#define XnRotXYZ N_RotXYZ
#endif
extern "C" {
XN_FX(fx_80240240); XN_FX(fx_80240380); XN_FX(fx_80240500);

// Keys of {float frame, float value, float slope}.
double XnKey96(CpuContext* ctx, uint32_t r1, uint32_t r3, double f1) {
    const uint8_t* const p = Host(r3);
    const uint32_t n = Be16(p);
    if (n == 0 || Off()) [[unlikely]] { ctx->gpr[1] = r1; return Old(ctx, fx_80240240, r3, f1); }
    const float f = static_cast<float>(f1);
    const uint8_t* k = p + 8;
    const uint8_t* const last = k + (n - 1) * 12;
    if (f <= BeF(k)) return BeF(k + 4);
    if (BeF(last) <= f) return BeF(last + 4);
    if (n > 6) {
        bool whole;
        const int32_t g = Trunc((f - BeF(k)) * static_cast<float>(BeF(p + 4) * static_cast<float>(n)), whole);
        k += static_cast<uint32_t>(g < 0 ? 0 : g >= static_cast<int32_t>(n) ? n - 1 : g) * 12;
        while (f < BeF(k)) k -= 12;
    }
    while (BeF(k + 12) <= f) k += 12;
    if (f == BeF(k)) return BeF(k + 4);
    return Curve(f - BeF(k), 1.0f / (BeF(k + 12) - BeF(k)), BeF(k + 4), BeF(k + 16), BeF(k + 8), BeF(k + 20));
}

// Keys of {s10.5 frame, u16 value, s7.8 slope}.
double XnKey48(CpuContext* ctx, uint32_t r1, uint32_t r3, double f1) {
    const uint8_t* const p = Host(r3);
    const uint32_t n = Be16(p);
    if (n == 0 || ctx->gqr[6] != 0x05070507u || ctx->gqr[7] != 0x08070807u || ctx->gqr[3] != 0x00050005u || Off()) [[unlikely]] {
        ctx->gpr[1] = r1; return Old(ctx, fx_80240380, r3, f1);
    }
    const float f = static_cast<float>(f1), scale = BeF(p + 8), off = BeF(p + 12);
    bool whole;
    const int32_t t = Trunc(f * 32.0f, whole);
    const uint8_t* k = p + 16;
    const auto Fr = [](const uint8_t* q) { return static_cast<int32_t>(*reinterpret_cast<const int16_t*>(q)); };
    const uint8_t* const last = k + (n - 1) * 6;
    const uint8_t* only = nullptr;
    if (f < 0.0f || t < Fr(k) || (t == Fr(k) && whole)) {
        if (f < 0.0f && f > static_cast<float>(Fr(k)) * 0.03125f) [[unlikely]] { ctx->gpr[1] = r1; return Old(ctx, fx_80240380, r3, f1); }
        only = k;
    } else if (Fr(last) <= t) only = last;
    else {
        if (n > 8) {   // halves until close
            uint32_t lo = 0, hi = n - 1;
            while (hi - lo > 4) { const uint32_t m = (lo + hi) >> 1; if (Fr(k + m * 6) <= t) lo = m; else hi = m; }
            k += lo * 6;
        }
        while (Fr(k + 6) <= t) k += 6;
        if (whole && Fr(k) == t) only = k;
    }
    Words x;
    if (only) {
        x.w[0] = UBits(Be16(only + 2));
        return Madd(scale, F(x, 0) - kU, off);
    }
    const int32_t k0 = Fr(k), d = Fr(k + 6) - k0;
    x.w[0] = SBits(k0); x.w[1] = UBits(Be16(k + 2)); x.w[2] = UBits(Be16(k + 8));
    x.w[3] = SBits(Fr(k + 4)); x.w[4] = SBits(Fr(k + 10)); x.w[5] = SBits(d);
    const float rd = !(d & 31) && d < 256 * 32 ? g_recip.v[d >> 5] : 1.0f / ((F(x, 5) - kS) * 0.03125f);
    return Curve(f - (F(x, 0) - kS) * 0.03125f, rd, Madd(scale, F(x, 1) - kU, off), Madd(scale, F(x, 2) - kU, off),
                 (F(x, 3) - kS) * 0.00390625f, (F(x, 4) - kS) * 0.00390625f);
}

// Keys of one word: 8 bits of frame, 12 of value, 12 of signed slope (s6.5).
double XnKey32(CpuContext* ctx, uint32_t r1, uint32_t r3, double f1) {
    const uint8_t* const p = Host(r3);
    const uint32_t n = Be16(p);
    const float f = static_cast<float>(f1);
    if (n == 0 || f < 0.0f || ctx->gqr[6] != 0x05070507u || ctx->gqr[2] != 0x00040004u || ctx->gqr[3] != 0x00050005u || Off()) [[unlikely]] {
        ctx->gpr[1] = r1; return Old(ctx, fx_80240500, r3, f1);
    }
    const float scale = BeF(p + 8), off = BeF(p + 12);
    bool whole;
    const uint32_t t = static_cast<uint32_t>(Trunc(f, whole));
    const uint32_t* k = reinterpret_cast<const uint32_t*>(p + 16);
    const uint32_t* const last = k + (n - 1);
    const uint32_t* only = nullptr;
    if (t < *k >> 24 || (t == *k >> 24 && whole)) only = k;
    else if (*last >> 24 <= t) only = last;
    else {
        if (n > 8) {
            uint32_t lo = 0, hi = n - 1;
            while (hi - lo > 4) { const uint32_t m = (lo + hi) >> 1; if (k[m] >> 24 <= t) lo = m; else hi = m; }
            k += lo;
        }
        while (k[1] >> 24 <= t) ++k;
        if (whole && *k >> 24 == t) only = k;
    }
    Words x;
    if (only) {
        x.w[0] = UBits(*only >> 12 & 0xFFFu);
        return Madd(scale, F(x, 0) - kU, off);
    }
    const uint32_t a = k[0], b = k[1];
    x.w[0] = UBits(a >> 24); x.w[1] = UBits(a >> 12 & 0xFFFu); x.w[2] = UBits(b >> 12 & 0xFFFu);
    x.w[3] = SBits(static_cast<int32_t>(a << 20) >> 20); x.w[4] = SBits(static_cast<int32_t>(b << 20) >> 20);
    return Curve(f - (F(x, 0) - kU), g_recip.v[(b >> 24) - (a >> 24)], Madd(scale, F(x, 1) - kU, off), Madd(scale, F(x, 2) - kU, off),
                 (F(x, 3) - kS) * 0.03125f, (F(x, 4) - kS) * 0.03125f);
}

// nw4r::math::MTX34RotXYZFIdx(Mtx out, x, y, z): angles of 65536ths * 256.
void XnRotXYZ(uint32_t out, double dx, double dy, double dz) {
    float v[3] = {static_cast<float>(dx), static_cast<float>(dy), static_cast<float>(dz)};
    float a[3]; double n[3]; int32_t w[3];
    for (int i = 0; i < 3; ++i) {
        float f = __builtin_fabsf(v[i]);
        while (f > 65536.0f) f -= 65536.0f;
        a[i] = f;
        double q;
        __asm__("fctiwz %0,%1" : "=d"(q) : "d"(static_cast<double>(f)));
        __asm__("stfiwx %1,0,%2" : "=m"(w[i]) : "d"(q), "r"(&w[i]));
        __asm__("fctidz %0,%1\n\tfcfid %0,%0" : "=&d"(n[i]) : "d"(static_cast<double>(f)));
    }
    float s[3], c[3];
    for (int i = 0; i < 3; ++i) {
        if (a[i] == 65536.0f) [[unlikely]] { w[i] = 65535; n[i] = 65535.0; }
        const float fr = static_cast<float>(static_cast<double>(a[i]) - n[i]);
        const float* const t = reinterpret_cast<const float*>(MKW_FLAT_HOST(0x802F77A0u)) + (w[i] & 255) * 4;
        s[i] = Madd(t[2], fr, t[0]); c[i] = Madd(t[3], fr, t[1]);
        if (v[i] < 0.0f) s[i] = -s[i];
    }
    const float sx = s[0], cx = c[0], sy = s[1], cy = c[1], sz = s[2], cz = c[2];
    float* const m = reinterpret_cast<float*>(MKW_FLAT_HOST(out));
    m[0] = cz * cy;
    m[1] = Madd(sx * cz, sy, -cx * sz);
    m[2] = Madd(cx * cz, sy, sx * sz);
    m[3] = 0.0f;
    m[4] = sz * cy;
    m[5] = Madd(sx * sz, sy, cx * cz);
    m[6] = Madd(cx * sz, sy, -(sx * cz));
    m[7] = 0.0f;
    m[8] = -sy;
    m[9] = sx * cy;
    m[10] = cx * cy;
    m[11] = 0.0f;
}
}

#ifdef XN_NWCHECK
#undef XnKey96
#undef XnKey48
#undef XnKey32
#undef XnRotXYZ
#include <xsdk/log.h>
extern "C" { XN_FX(fx_802383F0); uint32_t g_nwOldRot; }
#define CHK(NAME, NEW, OLD) extern "C" double NAME(CpuContext* ctx, uint32_t r1, uint32_t r3, double f1) { \
    const double n = NEW(ctx, r1, r3, f1); ctx->gpr[1] = r1; const double o = Old(ctx, OLD, r3, f1); \
    static unsigned long long calls; static double worst; ++calls; const double d = __builtin_fabs(n - o) / (1e-3 + __builtin_fabs(o)); \
    if (d > worst || d != d) { worst = d; xsdk_log_write("nsmbw360: nwcheck " #NAME " call %u: frame %g new %.9g old %.9g rel %g keys %u", (unsigned)calls, f1, n, o, d, Be16(Host(r3))); } \
    if (!(calls % 200000)) xsdk_log_write("nsmbw360: nwcheck " #NAME " %u calls, worst %g", (unsigned)calls, worst); \
    return o; }
CHK(XnKey96, N_Key96, fx_80240240)
CHK(XnKey48, N_Key48, fx_80240380)
CHK(XnKey32, N_Key32, fx_80240500)
extern "C" void XnRotXYZ(uint32_t out, double x, double y, double z) {
    static uint32_t calls; static float worst;
    N_RotXYZ(out, x, y, z);
    float n[12]; std::memcpy(n, Host(out), 48);
    CpuContext* ctx = TryGetCpuContext();
    g_nwOldRot = 1; fx_802383F0(ctx, ctx->gpr[1] - 0x200, out, 0, 0, 0, 0, 0, x, y, z, 0.0); g_nwOldRot = 0;
    const float* o = reinterpret_cast<const float*>(Host(out));
    for (int i = 0; i < 12; ++i) { const float d = __builtin_fabsf(n[i] - o[i]); if (d > worst || d != d) { worst = d; xsdk_log_write("nsmbw360: nwcheck rot el %d: %g %g %g new %.9g old %.9g", i, x, y, z, n[i], o[i]); } }
    if (!(++calls % 20000)) xsdk_log_write("nsmbw360: nwcheck rot %u calls, worst %g", calls, worst);
}
#endif
