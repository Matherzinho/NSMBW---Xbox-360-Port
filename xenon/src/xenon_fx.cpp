// See xenon_fx.h and abi_opt.py.
#include "xenon/xenon_fx.h"

extern "C" {
// abi_opt.py <ADDR>...: a call at the start of those functions (diagnosis).
extern "C" void xsdk_log_write(const char* fmt, ...);
#ifdef XN_STACKS   // the host's call chain of a traced function's entry, a few per function, once the world map runs
extern uint32_t g_nsmbwCurrentSceneProfile; int snprintf(char*, size_t, const char*, ...);
void XnTrace(uint32_t a, uint32_t, uint32_t, uint32_t) {
    if (a & 1u) return;
    static uint32_t seen[16][2]; int k = 0;
    while (k < 15 && seen[k][0] && seen[k][0] != a) ++k;
    seen[k][0] = a;
    if (g_nsmbwCurrentSceneProfile != 3u || ++seen[k][1] % 400 != 1 || seen[k][1] > 2400) return;
    char b[400]; int n = 0;
    const uint32_t* f = static_cast<const uint32_t*>(__builtin_frame_address(0));
    for (int d = 0; d < 24 && f && n < 380; ++d) { f = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(f[0])); if (!f) break; n += snprintf(b + n, sizeof b - n, " %08X", (unsigned)f[1]); if (!f[0]) break; }
    xsdk_log_write("nsmbw360: stack %08X:%s", (unsigned)a, b);
}
#else
void XnTrace(uint32_t a, uint32_t r3, uint32_t r4, uint32_t r5) {
    static uint32_t seen[64], n = 0, calls = 0;
    static uint32_t lastObj = 0, mtxSaid = 0;
    if ((a & ~1u) == 0x802C9F30u) {
        static uint32_t said = 0;
        if (MemoryInline::FlatRead8(r3 + 60) == 2 && said++ < 12)
            xsdk_log_write("nsmbw360: CALCVIEW %s %08X flags %04X dir %g %g %g view %g %g %g", a & 1 ? "out" : "in", r3, MemoryInline::FlatRead16(r3 + 104),
                           (double)MemoryInline::FlatReadFloat32(r3 + 32), (double)MemoryInline::FlatReadFloat32(r3 + 36), (double)MemoryInline::FlatReadFloat32(r3 + 40),
                           (double)MemoryInline::FlatReadFloat32(r3 + 148), (double)MemoryInline::FlatReadFloat32(r3 + 152), (double)MemoryInline::FlatReadFloat32(r3 + 156));
        return;
    }
    if (a == 0x801C7F40u) {
        const float m0 = MemoryInline::FlatReadFloat32(r4), m1 = MemoryInline::FlatReadFloat32(r4 + 4), m2 = MemoryInline::FlatReadFloat32(r4 + 8);
        if (m0 * m0 + m1 * m1 + m2 * m2 < 0.2f && mtxSaid++ < 12) {
            for (uint32_t o = 0; lastObj && o < 164; o += 16)
                xsdk_log_write("nsmbw360: ZEROLIGHT +%u: %08X %08X %08X %08X  %g %g %g %g", o, MemoryInline::FlatRead32(lastObj + o), MemoryInline::FlatRead32(lastObj + o + 4), MemoryInline::FlatRead32(lastObj + o + 8), MemoryInline::FlatRead32(lastObj + o + 12),
                    (double)MemoryInline::FlatReadFloat32(lastObj + o), (double)MemoryInline::FlatReadFloat32(lastObj + o + 4), (double)MemoryInline::FlatReadFloat32(lastObj + o + 8), (double)MemoryInline::FlatReadFloat32(lastObj + o + 12));
            xsdk_log_write("nsmbw360: LIGHTMTX id %u exp %d  %g %g %g | %g %g %g  last light %08X dir %g %g %g", r3, (int)r5, (double)MemoryInline::FlatReadFloat32(r4),
                           (double)MemoryInline::FlatReadFloat32(r4 + 4), (double)MemoryInline::FlatReadFloat32(r4 + 8), (double)MemoryInline::FlatReadFloat32(r4 + 12),
                           (double)MemoryInline::FlatReadFloat32(r4 + 16), (double)MemoryInline::FlatReadFloat32(r4 + 20), lastObj,
                           lastObj ? (double)MemoryInline::FlatReadFloat32(lastObj + 148) : 0.0, lastObj ? (double)MemoryInline::FlatReadFloat32(lastObj + 152) : 0.0,
                           lastObj ? (double)MemoryInline::FlatReadFloat32(lastObj + 156) : 0.0);
        }
        return;
    }
    if (a == 0x802CA120u) {
        ++calls;
        lastObj = r3;
        for (uint32_t i = 0; i < n; ++i) if (seen[i] == r3) return;
        if (n == 64) return;
        seen[n++] = r3;
        xsdk_log_write("nsmbw360: LIGHTOBJ %08X (call %u) caller obj %08X", r3, calls, r4);
        for (uint32_t o = 0; o < 176; o += 16)
            xsdk_log_write("nsmbw360: LIGHTOBJ   +%u: %08X %08X %08X %08X  %g %g %g %g", o, MemoryInline::FlatRead32(r3 + o), MemoryInline::FlatRead32(r3 + o + 4),
                           MemoryInline::FlatRead32(r3 + o + 8), MemoryInline::FlatRead32(r3 + o + 12), (double)MemoryInline::FlatReadFloat32(r3 + o),
                           (double)MemoryInline::FlatReadFloat32(r3 + o + 4), (double)MemoryInline::FlatReadFloat32(r3 + o + 8), (double)MemoryInline::FlatReadFloat32(r3 + o + 12));
    }
}
#endif
XnSlot g_xnSlots[8192] = {};
XnTime g_xnTimes[1024] = {};
unsigned g_xnPacks = 0, g_xnUnpacks = 0;
void xsdk_log_write(const char* fmt, ...);

// The game thread, every 300 frames.
void XnLogTimes(unsigned frames) {
    double total = 0; unsigned calls = 0;
    for (const XnTime& t : g_xnTimes) { total += (double)t.ticks; calls += t.calls; }
    if (g_xnPacks) xsdk_log_write("nsmbw360: paired singles: %.0f packed, %.0f unpacked a frame", (double)g_xnPacks / frames, (double)g_xnUnpacks / frames);
    g_xnPacks = g_xnUnpacks = 0;
    const double ms = 1.0 / 49875.0 / frames;
    xsdk_log_write("nsmbw360: natives: %.1f ms a frame in %.0f calls", total * ms, (double)calls / frames);
    for (int k = 0; k < 16; ++k) {
        XnTime* best = nullptr;
        for (XnTime& t : g_xnTimes) if (t.calls && (!best || t.ticks > best->ticks)) best = &t;
        if (!best || best->ticks * ms < 0.05) break;
        xsdk_log_write("nsmbw360: natives:   %08X %.2f ms, %.1f calls", best->address, best->ticks * ms, (double)best->calls / frames);
        best->calls = 0; best->ticks = 0;
    }
    for (XnTime& t : g_xnTimes) { t.calls = 0; t.ticks = 0; }
}

void XnWrap(XnFx fx, CpuContext* ctx) {
    const uint32_t r1 = ctx->gpr[1];
    const uint64_t r = fx(ctx, r1, ctx->gpr[3], ctx->gpr[4], ctx->gpr[5], ctx->gpr[6], ctx->gpr[7], ctx->gpr[8],
                          ctx->fpr[1].d, ctx->fpr[2].d, ctx->fpr[3].d, ctx->fpr[4].d);
    ctx->gpr[1] = r1;
    ctx->gpr[3] = XN_R3(r);
    ctx->gpr[4] = XN_R4(r);
}

XN_FX(XnGeneric) {
    ctx->gpr[1] = r1;
    ctx->gpr[3] = r3; ctx->gpr[4] = r4; ctx->gpr[5] = r5; ctx->gpr[6] = r6; ctx->gpr[7] = r7; ctx->gpr[8] = r8;
    ctx->fpr[1].d = d1; ctx->fpr[2].d = d2; ctx->fpr[3].d = d3; ctx->fpr[4].d = d4;
    InvokeIndirectCpu(ctx->ctr, ctx);
    return XN_RET(ctx->gpr[3], ctx->gpr[4]);
}

XnFx XnFindSlow(uint32_t address) {
    const RawDispatchRecord* r = address ? TranslatedFunctionRegistry::FindRawByAddressPtr(address) : nullptr;
    XnFx fx = r && r->fx ? r->fx : &XnGeneric;
    if (r && TranslatedFunctionRegistry::IsLookupPublished()) {
        XnSlot& s = g_xnSlots[((address >> 4) ^ (address >> 17)) & 8191u];
        s.word = (static_cast<uint64_t>(address) << 32) | static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fx));
    }
    return fx;
}
}
