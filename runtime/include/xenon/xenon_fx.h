// What abi_opt.py's output uses: guest calls with the guest's registers in the host's (see that file), the indirect
// calls' cache, and guest memory without the hardware-register check.
#pragma once
#include "abi_bridge.h"
#include "guest_flat_memory.h"
#include "memory.h"

#define XN_FX(name) extern "C" uint64_t name(CpuContext* MKW_RESTRICT ctx, uint32_t r1, uint32_t r3, uint32_t r4, \
    uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8, double d1, double d2, double d3, double d4)
typedef uint64_t (*XnFx)(CpuContext* ctx, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                         double, double, double, double);

#define XN_RET(a, b) ((static_cast<uint64_t>(a) << 32) | static_cast<uint32_t>(b))
#define XN_R3(v) static_cast<uint32_t>((v) >> 32)
#define XN_R4(v) static_cast<uint32_t>(v)
// A register nobody has set: whatever the host's holds.
#define XN_UNDEF32 ({ uint32_t xnU; __asm__("" : "=r"(xnU)); xnU; })
#define XN_UNDEFD ({ double xnU; __asm__("" : "=d"(xnU)); xnU; })

// func_ADDR(ctx): fx with its arguments from ctx and its results back there. r1 comes back as it was.
extern "C" void XnWrap(XnFx fx, CpuContext* ctx);

// The direct entry of an indirect call's target, or XnGeneric, which takes the address from ctx->ctr.
// The reverb on the mix worker (ax_mix.cpp): true if it took the call; and a wait for what it has.
// an earlier build. nw4r::math::SinFIdx/CosFIdx (80237D10, 80237D80), for abi_opt.py's calls: an angle of 65536ths * 256, the table's
// 256 rows of {sin, cos, their steps}, the index rounded to zero. One trip through memory, not four.
static inline __attribute__((always_inline)) const float* XnIdx(double x, float& frac) {
    float f = static_cast<float>(__builtin_fabs(x));
    while (__builtin_expect(f > 65536.0f, 0)) f -= 65536.0f;
    double i; int32_t w;
    __asm__("fctiwz %0,%1" : "=d"(i) : "d"(static_cast<double>(f)));
    __asm__("stfiwx %1,0,%2" : "=m"(w) : "d"(i), "r"(&w));
    double n;
    __asm__("fctidz %0,%1\n\tfcfid %0,%0" : "=&d"(n) : "d"(static_cast<double>(f)));
    if (__builtin_expect(f == 65536.0f, 0)) { w = 65535; n = 65535.0; }
    frac = static_cast<float>(static_cast<double>(f) - n);
    return reinterpret_cast<const float*>(MKW_FLAT_HOST(0x802F77A0u)) + (w & 255) * 4;
}
static inline __attribute__((always_inline)) double XnSinIdx(double x) {
    float frac; const float* const t = XnIdx(x, frac);
    const float v = t[0] + static_cast<float>(frac * t[2]);
    return x >= 0.0 ? v : -v;
}
static inline __attribute__((always_inline)) double XnCosIdx(double x) {
    float frac; const float* const t = XnIdx(x, frac);
    return t[1] + static_cast<float>(frac * t[3]);
}
// Vertices written straight into the FIFO decoder's buffer (gx_fifo.cpp), not to the stack and copied from there (each
// word of that copy waited for the bytes it was made of). own: the stack's buffer, when the decoder isn't waiting for
// a packet's bytes. g_xnFifoFull: they were its last ones.
extern "C" uint8_t* XnFifoSpaceSlow(uint8_t* own, uint32_t bytes);
extern "C" { extern uint8_t* g_xnCur; extern uint8_t* g_xnEnd; }
extern "C" void XnFifoPut5(uint32_t b, uint32_t w);
extern "C" void XnFifoPut3(uint32_t b, uint32_t n);
extern "C" uint32_t XnTexMtxImm(uint32_t mtx, uint32_t id, uint32_t type);
// Straight to the decoder's buffer while it waits for more than this (gx_fifo.cpp, g_xnCur).
static inline __attribute__((always_inline)) uint8_t* XnFifoSpace(uint8_t* own, uint32_t n) {
    uint8_t* const p = g_xnCur;
    if (p + n < g_xnEnd && !(reinterpret_cast<uintptr_t>(p) & 3)) { g_xnCur = p + n; return p; }
    return XnFifoSpaceSlow(own, n);
}
static inline __attribute__((always_inline)) void XnFifo32(uint32_t v) {
    uint8_t* const p = g_xnCur;
    if (p + 4 < g_xnEnd) { *reinterpret_cast<uint32_t*>(p) = v; g_xnCur = p + 4; } else GX_HLE_FIFO_Write32(v);
}
static inline __attribute__((always_inline)) void XnFifo16(uint16_t v) {
    uint8_t* const p = g_xnCur;
    if (p + 2 < g_xnEnd) { *reinterpret_cast<uint16_t*>(p) = v; g_xnCur = p + 2; } else GX_HLE_FIFO_Write16(v);
}
static inline __attribute__((always_inline)) void XnFifo8(uint8_t v) {
    uint8_t* const p = g_xnCur;
    if (p + 1 < g_xnEnd) { *p = v; g_xnCur = p + 1; } else GX_HLE_FIFO_Write8(v);
}
static inline __attribute__((always_inline)) void XnFifoF(float v) {
    uint8_t* const p = g_xnCur;
    if (p + 4 < g_xnEnd && !(reinterpret_cast<uintptr_t>(p) & 3)) { *reinterpret_cast<volatile float*>(p) = v; g_xnCur = p + 4; } else GX_HLE_FIFO_WriteFloat(v);
}
extern "C" void XnFifoParse();
extern "C" uint32_t g_xnFifoFull;
extern "C" uint32_t g_xnLavaOld;
extern "C" uint32_t g_xnLavaOff;
extern "C" uint32_t g_xnLavaNoLoop;
extern "C" uint32_t XnSCLanguage();   // xenon_lang.cpp: the chosen language for SCGetLanguage, 0xFF none (abi_opt an earlier build)
extern "C" uint32_t g_xnLavaNative;   // zlavanat0.txt: the lava strips the old way (gx_fifo.cpp XnLavaCols6)
extern "C" void XnLavaCols6(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t i, uint32_t n, uint32_t sAddr, double dy);   // zlavanoloop.txt: the lava without its columns (measuring)   // zlavaoff.txt: no lava drawn (measuring, abi_opt an earlier build)   // zlava0.txt: the lava calls GXBegin for every column (abi_opt an earlier build)
// a burst built on the stack (the cursor was not word-aligned) is copied into the decoder's buffer when it fits,
// not handed to the full write path (the lava's strips: 3-byte headers left every vertex there). zburstcopy0.txt: old.
extern "C" uint32_t g_xnBurstOld;
static inline __attribute__((always_inline)) void XnBurstCopy(const uint8_t* own, uint32_t n) {
    uint8_t* const c = g_xnCur;
    if (c && c + n <= g_xnEnd && !g_xnBurstOld) { __builtin_memcpy(c, own, n); g_xnCur = c + n; if (c + n == g_xnEnd) XnFifoParse(); }
    else GX_HLE_FIFO_WriteBurst(own, n);
}
#define XN_BURST_END(p, own, n) do { if ((p) == (own)) XnBurstCopy(own, n); else if (g_xnFifoFull) XnFifoParse(); } while (0)
// xenon_nw4r.cpp: NW4R's curves (80240240, 80240380, 80240500) and its rotation matrix (802383F0).
extern "C" double XnKey96(CpuContext* ctx, uint32_t r1, uint32_t r3, double f1);
extern "C" double XnKey48(CpuContext* ctx, uint32_t r1, uint32_t r3, double f1);
extern "C" double XnKey32(CpuContext* ctx, uint32_t r1, uint32_t r3, double f1);
extern "C" void XnRotXYZ(uint32_t out, double x, double y, double z);
#ifdef XN_NWCHECK
extern "C" uint32_t g_nwOldRot;
#define XN_ROT_NATIVE (!g_nwOldRot)
#else
#define XN_ROT_NATIVE true
#endif
// xenon_ef.cpp: the particles' step on another core.
extern "C" { extern volatile uint32_t g_efBusy; uint32_t XnEfDefer(CpuContext* ctx, uint32_t r3, uint32_t r4, uint32_t r5); void XnEfLaunch(CpuContext* ctx); void XnEfSyncSlow(CpuContext* ctx); void XnEfCheck(CpuContext* ctx, uint32_t r1, uint32_t prm); void XnEfJoin(CpuContext* ctx, uint32_t r1); }
#define XN_EF_SYNC() do { if (__builtin_expect(g_efBusy != 0, 0)) XnEfSyncSlow(ctx); } while (0)
// xenon_snd.cpp: the sound engine on another core.
extern "C" { extern volatile uint32_t g_sndBusy; extern CpuContext* g_sndCtxPtr; void XnSndSyncSlow(CpuContext* ctx); uint32_t XnSndKeep(CpuContext* ctx, uint32_t fn, uint32_t r3, uint32_t r4, uint32_t r5); void XnSndLaunch(CpuContext* ctx, uint32_t r1); void XnSndHold(); }
#define XN_SND_SYNC() do { if (__builtin_expect(g_sndBusy != 0, 0)) XnSndSyncSlow(ctx); } while (0)
// xenon_pt.cpp: the particles' drawing on another core.
extern "C" uint32_t XnLightTex(CpuContext* ctx);
extern "C" uint32_t XnPtDefer(uint32_t r1, uint32_t self, uint32_t info, uint32_t mgr, uint32_t cur, uint32_t next, uint32_t draw, double f21, double f20, double f22, double f23);
// xenon_mdl.cpp: the models' joints on another core.
extern "C" { extern volatile uint32_t g_mdlBusy; void XnMdlJoinSlow(CpuContext* ctx); void XnMdlTouchSlow(CpuContext* ctx, uint32_t r3); uint32_t XnMdlDefer(CpuContext* ctx, uint32_t r1, uint32_t r3, uint32_t r4, uint32_t r5); void XnMdlFrame(CpuContext* ctx); extern CpuContext* g_mdlCtxPtr; uint32_t XnMdlPlayer(CpuContext* ctx, uint32_t r1, uint32_t fn, uint32_t pl); }
#define XN_MDL_JOIN() do { if (__builtin_expect(g_mdlBusy != 0, 0)) XnMdlJoinSlow(ctx); } while (0)
#define XN_MDL_TOUCH(a) do { if (__builtin_expect(g_mdlBusy != 0, 0)) XnMdlTouchSlow(ctx, a); } while (0)
extern "C" uint32_t XnSetDirtyState(CpuContext* ctx, uint32_t r1);
extern "C" bool XnReverbDefer(CpuContext* ctx, uint32_t buffers, uint32_t state);
extern "C" void XnReverbSync();

struct XnSlot { volatile uint64_t word; };   // {address, entry} read and written in one go: two threads use the table
extern "C" XnSlot g_xnSlots[8192];
extern "C" XnFx XnFindSlow(uint32_t address) __attribute__((noinline, cold));
__attribute__((always_inline)) inline XnFx XnFind(uint32_t address) {
    const XnSlot& s = g_xnSlots[((address >> 4) ^ (address >> 17)) & 8191u];
    const uint64_t w = s.word;
    if (__builtin_expect(static_cast<uint32_t>(w >> 32) == address && address != 0, 1)) return reinterpret_cast<XnFx>(static_cast<uintptr_t>(static_cast<uint32_t>(w)));
    return XnFindSlow(address);
}

// Time in each native the guest calls, by address (the log's "natives" lines); one slot per address, seldom shared.
struct XnTime { uint32_t address, calls; uint64_t ticks; };
extern "C" XnTime g_xnTimes[1024];
struct XnTimed {
    XnTime& t; uint32_t t0;
    __attribute__((always_inline)) static uint32_t Tb() { uint32_t v; __asm__ volatile("mftb %0" : "=r"(v)); return v; }
    __attribute__((always_inline)) explicit XnTimed(uint32_t a) : t(g_xnTimes[((a >> 4) ^ (a >> 14)) & 1023u]), t0(Tb()) { t.address = a; }
    __attribute__((always_inline)) ~XnTimed() { t.ticks += Tb() - t0; ++t.calls; }
};

// For code that can't reach the hardware registers (abi_opt.py's mem_fast).
extern "C" uint32_t g_xnBias;   // xenon_flat_memory.cpp
extern "C" void XnBiasCheck(uint32_t address);
namespace XnMem {
#define XN_MEM __attribute__((always_inline)) inline
// The offset of an address' region (g_flatOffset: set before any guest code runs, the same over a whole region). An
// asm that says nothing of memory, so the compiler may keep it across the stores in between and out of loops.
XN_MEM uint32_t Off(uint32_t a) {
    uint32_t o;
#if defined(XN_BIAS_ONE)
#if defined(XN_BIAS_CHECK)
    if ((a >> 29) != 4 && (a >> 21) != 0x700) [[unlikely]] XnBiasCheck(a);
#endif
    // The same for every address: once a function, kept as the table's offsets were.
    __asm__("lwz %0,0(%1)" : "=r"(o) : "b"(&g_xnBias));
    return o;
#endif
    __asm__("lwzx %0,%1,%2" : "=r"(o) : "b"(GuestFlat::g_flatOffset), "r"((a >> 21) << 2));
    return o;
}
template <typename T> XN_MEM T& At(uint32_t a, int32_t k) {
    typedef T __attribute__((may_alias)) A;
    return *reinterpret_cast<A*>(a + Off(a) + k);
}
// a: the guest register, k: the instruction's displacement. The region is the register's, so an object's fields
// share one look-up. RO and WO take the two apart; the others, the whole address.
#define XN_ACCESS(name, T) \
    XN_MEM T RO##name(uint32_t a, int32_t k) { return At<T>(a, k); } \
    XN_MEM T Read##name(uint32_t a) { return At<T>(a, 0); } \
    XN_MEM void WO##name(uint32_t a, int32_t k, T v) { At<T>(a, k) = v; } \
    XN_MEM void Write##name(uint32_t a, T v) { At<T>(a, 0) = v; }
XN_ACCESS(8, uint8_t)
XN_ACCESS(16, uint16_t)
XN_ACCESS(32, uint32_t)
XN_ACCESS(Float64, double)
#undef XN_ACCESS
XN_MEM float ROFloat32(uint32_t a, int32_t k) { return At<float>(a, k); }
XN_MEM float ReadFloat32(uint32_t a) { return At<float>(a, 0); }
XN_MEM void WOFloat32(uint32_t a, int32_t k, double v) { XN_STFS(&At<float>(a, k), v); }
XN_MEM void WriteFloat32(uint32_t a, double v) { XN_STFS(&At<float>(a, 0), v); }
// A range's host address is never null here, so the accesses through it need no test.
XN_MEM uint8_t* Range(uint32_t base, int32_t minOffset, uint32_t, bool, bool) {
    uint8_t* p = reinterpret_cast<uint8_t*>(base + Off(base) + minOffset);
    if (!p) __builtin_unreachable();
    return p;
}
#undef XN_MEM
}

// Paired singles as two singles (ps_lift.py).
struct XnP { float a, b; };
#define XN_PS __attribute__((always_inline)) inline
XN_PS double XnPackP(XnP v) { union { double d; XnP p; } u; u.p = v; return u.d; }
XN_PS XnP XnUnpackP(double d) { union { double d; XnP p; } u; u.d = d; return u.p; }
XN_PS XnP XnFS(double v) { const float f = static_cast<float>(v); return XnP{f, f}; }
XN_PS XnP XnPsMul(XnP x, XnP y) { return XnP{x.a * y.a, x.b * y.b}; }
XN_PS XnP XnPsAdd(XnP x, XnP y) { return XnP{x.a + y.a, x.b + y.b}; }
XN_PS XnP XnPsSub(XnP x, XnP y) { return XnP{x.a - y.a, x.b - y.b}; }
XN_PS XnP XnPsNeg(XnP x) { return XnP{-x.a, -x.b}; }
XN_PS XnP XnPsMadd(XnP x, XnP y, XnP z) { return XnP{__builtin_fmaf(x.a, y.a, z.a), __builtin_fmaf(x.b, y.b, z.b)}; }
XN_PS XnP XnPsMsub(XnP x, XnP y, XnP z) { return XnP{__builtin_fmaf(x.a, y.a, -z.a), __builtin_fmaf(x.b, y.b, -z.b)}; }
XN_PS XnP XnPsNmsub(XnP x, XnP y, XnP z) { return XnP{-__builtin_fmaf(x.a, y.a, -z.a), -__builtin_fmaf(x.b, y.b, -z.b)}; }
XN_PS XnP XnPsNmadd(XnP x, XnP y, XnP z) { return XnP{-__builtin_fmaf(x.a, y.a, z.a), -__builtin_fmaf(x.b, y.b, z.b)}; }
XN_PS XnP XnPsMuls0(XnP x, XnP y) { return XnP{x.a * y.a, x.b * y.a}; }
XN_PS XnP XnPsMuls1(XnP x, XnP y) { return XnP{x.a * y.b, x.b * y.b}; }
XN_PS XnP XnPsMadds0(XnP x, XnP y, XnP z) { return XnP{__builtin_fmaf(x.a, y.a, z.a), __builtin_fmaf(x.b, y.a, z.b)}; }
XN_PS XnP XnPsMadds1(XnP x, XnP y, XnP z) { return XnP{__builtin_fmaf(x.a, y.b, z.a), __builtin_fmaf(x.b, y.b, z.b)}; }
XN_PS XnP XnPsSum0(XnP x, XnP y, XnP z) { return XnP{x.a + y.b, z.b}; }
XN_PS XnP XnPsSum1(XnP x, XnP y, XnP z) { return XnP{z.a, x.a + y.b}; }
XN_PS XnP XnPsMerge00(XnP x, XnP y) { return XnP{x.a, y.a}; }
XN_PS XnP XnPsMerge01(XnP x, XnP y) { return XnP{x.a, y.b}; }
XN_PS XnP XnPsMerge10(XnP x, XnP y) { return XnP{x.b, y.a}; }
XN_PS XnP XnPsMerge11(XnP x, XnP y) { return XnP{x.b, y.b}; }
// psq_l and psq_st through GQR0, which holds floats (0) in every thread; W 1: one single, the other 1.0.
template <unsigned W> XN_PS XnP XnPsqL(uint32_t a) {
    const float* const p = &XnMem::At<float>(a, 0);
    return XnP{p[0], W ? 1.0f : p[1]};
}
template <unsigned W> XN_PS void XnPsqSt(uint32_t a, XnP v) {
    float* const p = &XnMem::At<float>(a, 0);
    p[0] = v.a;
    if (!W) p[1] = v.b;
}
#undef XN_PS
// xenon_stage.cpp, abi_opt.py -stage.
extern "C" void XnStageAdd(uint32_t key, uint32_t t0);
static inline __attribute__((always_inline)) uint32_t XnTb() { uint32_t t; __asm__ volatile("mftb %0" : "=r"(t)); return t; }
