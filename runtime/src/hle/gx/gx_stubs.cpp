#include "gx_internal.h"
#include "runtime_log.h"

extern "C" void __GXSetSUTexRegs();

// ============================================================================
// FIFO Write Helpers
// ============================================================================

// The game's word-by-word FIFO writes: counted, and every 16th one timed (x16) for the log.
extern "C" { unsigned long long g_hleWordTicks = 0, g_hleWords = 0; unsigned g_wordPath = 0; unsigned long long g_wordPathTicks[16] = {}, g_wordPathN[16] = {}; unsigned long long g_dlPhTicks[8] = {}, g_dlPhN = 0, g_dlProbeKind[4] = {}; }
#if defined(__PPC__) && defined(XN_MEASURE)
#define XN_WORD_TIMED(call) do { if ((++g_hleWords & 15u) != 0) { call; break; } unsigned t0_; asm volatile("mftb %0" : "=r"(t0_)); g_wordPath = 0; call; unsigned t1_; asm volatile("mftb %0" : "=r"(t1_)); g_hleWordTicks += (unsigned long long)(t1_ - t0_) * 16u; g_wordPathTicks[g_wordPath & 15u] += (unsigned long long)(t1_ - t0_) * 16u; g_wordPathN[g_wordPath & 15u] += 16u; } while (0)
#else
#define XN_WORD_TIMED(call) call
#endif
#ifdef XN_WORDSRC   // who still writes word by word: by return address, every 600 frames in the log
#include <xsdk/log.h>
extern "C" { struct XnSrc { unsigned pc, n; }; static XnSrc s_src[4096];
void XnWordSrc(unsigned pc) { unsigned i = (pc >> 2) * 2654435761u >> 20; for (int k = 0; k < 64; ++k, i = (i + 1) & 4095u) { if (s_src[i].pc == pc) { ++s_src[i].n; return; } if (!s_src[i].pc) { s_src[i].pc = pc; s_src[i].n = 1; return; } } }
void XnWordSrcLog(unsigned scene) { for (int t = 0; t < 60; ++t) { int b = -1; for (int i = 0; i < 4096; ++i) if (s_src[i].n && (b < 0 || s_src[i].n > s_src[b].n)) b = i; if (b < 0 || s_src[b].n < 300) break; xsdk_log_write("nsmbw360: wsrc %08X %u", s_src[b].pc, s_src[b].n / 300); s_src[b].n = 0; } for (int i = 0; i < 4096; ++i) s_src[i].n = 0; xsdk_log_write("nsmbw360: wsrc end"); } }
#undef XN_WORD_TIMED
#define XN_WORD_TIMED(call) do { XnWordSrc((unsigned)__builtin_return_address(0)); call; } while (0)
#endif
static void WriteFloatBody(float val) {
    if (HleFifoAppendFloat(val)) return;
    u32 raw; std::memcpy(&raw, &val, 4);
    try { HleFifoWrite(raw, 4); } catch (...) { RT_LOGF(RT_TAG_GX, "FIFO write float failed\n"); }
}
extern "C" void GX_HLE_FIFO_WriteFloat(float val) { XN_WORD_TIMED(WriteFloatBody(val)); }

extern "C" void GX_HLE_FIFO_Write32(uint32_t val) { XN_WORD_TIMED(HleFifoWrite(val, 4)); }
extern "C" void GX_HLE_FIFO_Write16(uint16_t val) { XN_WORD_TIMED(HleFifoWrite(static_cast<u32>(val), 2)); }
extern "C" void GX_HLE_FIFO_Write8(uint8_t val) { XN_WORD_TIMED(HleFifoWrite(static_cast<u32>(val), 1)); }

extern "C" void GX__SetDrawSync_8016ed08(uint32_t token) {
    (void)token;
    try { uint32_t gd = Memory::Read32(kGXDataPtrAddr); if (gd) {
        if (Memory::Read32(gd + 0x5FCu)) GX__SetDirtyState_8016ee78();
        Memory::Write16(gd + 2, 0);
    } } catch (...) {}
}

extern "C" void GX__SetDrawSync_8016e9fc(uint32_t token) { GX__SetDrawSync_8016ed08(token); }
PPC_NATIVE_OVERRIDE_VOID(8016e9fc, GX__SetDrawSync_8016e9fc, (uint32_t token), (token));

extern "C" void GX__FinishInterruptHandler_8016ed94() {
    try {
        uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) Memory::Write16(gd + 0x0Au, static_cast<uint16_t>(Memory::Read16(gd + 0x0Au) | 0x0008u));
        Memory::Write8(kGxDrawDoneFlagAddr, 1);
    } catch (...) {}
}
PPC_NATIVE_OVERRIDE_VOID(8016ed94, GX__FinishInterruptHandler_8016ed94, (), ());

extern "C" void GX__DrawDone_8016eab0() {
    try { Memory::Write8(kGxDrawDoneFlagAddr, 0); } catch (...) {}
    GXDrawDone(); GX__FinishInterruptHandler_8016ed94();
}
#ifndef MKW_RUNTIME_PRODUCT_NSMBW
// Not registered for NSMBW: this MKW address is a live, unrelated NSMBW function
// (GX::DrawDone -> NSMBW saveCurrentHeap__5mHeapFv). The lowercase hex in the macro means the generated
// func_ symbol never collided with the translator's uppercase one, so this went
// unnoticed - but REGISTER_NATIVE_FUNCTION still binds the address, which would send
// any indirect call to that NSMBW function into MKW's GX code.
PPC_NATIVE_OVERRIDE_VOID(8016eab0, GX__DrawDone_8016eab0, (), ());
#endif

extern "C" void GX__PixModeSync_8016eb70() {
    try { uint32_t gd = Memory::Read32(kGXDataPtrAddr); if (gd) Memory::Write16(gd + 2, 0); } catch (...) {}
    GXPixModeSync();
}
PPC_NATIVE_OVERRIDE_VOID(8016eb70, GX__PixModeSync_8016eb70, (), ());

// ============================================================================
// Hardware Revision / Thread Query - No-ops
// ============================================================================

extern "C" void __GX__InitRevisionBits_8016b720() {}
PPC_NATIVE_OVERRIDE_VOID(8016b720, __GX__InitRevisionBits_8016b720, (), ());

// ============================================================================
// Texture State Management - Aurora handles internally
// ============================================================================

extern "C" void __GX__SetSUTexRegs_801712f0() {
    __GXSetSUTexRegs();
    try { uint32_t gd = Memory::Read32(kGXDataPtrAddr); if (gd) Memory::Write16(gd + 2, 0); } catch (...) {}
}
PPC_NATIVE_OVERRIDE_VOID(801712f0, __GX__SetSUTexRegs_801712f0, (), ());

extern "C" void __GX__SetTmemConfig_80171458(uint32_t mode) {
    // TMEM layout configuration - Aurora manages internally
    (void)mode;
}
PPC_NATIVE_OVERRIDE_VOID(80171458, __GX__SetTmemConfig_80171458, (uint32_t mode), (mode));

extern "C" void __GX__FlushTextureState_80171c28() {
    // BP texture state flush - Aurora handles via API
    try { uint32_t gd = Memory::Read32(kGXDataPtrAddr); if (gd) Memory::Write16(gd + 2, 0); } catch (...) {}
}
PPC_NATIVE_OVERRIDE_VOID(80171c28, __GX__FlushTextureState_80171c28, (), ());

// ============================================================================
// Copy Configuration - No-ops for features Aurora doesn't use
// ============================================================================

extern "C" void GX__SetDispCopyFrame2Field_8016f5f8(uint32_t f) {
    GXSetDispCopyFrame2Field(f);
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) {
            Memory::Write32(gd + 0x23Cu, (Memory::Read32(gd + 0x23Cu) & 0xFFFFCFFFu) | ((f & 3u) << 12));
            Memory::Write32(gd + 0x24Cu, Memory::Read32(gd + 0x24Cu) & 0xFFFFCFFFu);
        }
    } catch (...) {}
}
PPC_NATIVE_OVERRIDE_VOID(8016f5f8, GX__SetDispCopyFrame2Field_8016f5f8, (uint32_t f), (f));

extern "C" void GX__SetCopyClamp_8016f618(uint32_t c) {
    GXSetCopyClamp(static_cast<GXFBClamp>(c));
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) {
            const uint32_t clamp = c & 3u;
            Memory::Write32(gd + 0x23Cu, (Memory::Read32(gd + 0x23Cu) & 0xFFFFFFFCu) | clamp);
            Memory::Write32(gd + 0x24Cu, (Memory::Read32(gd + 0x24Cu) & 0xFFFFFFFCu) | clamp);
        }
    } catch (...) {}
}
PPC_NATIVE_OVERRIDE_VOID(8016f618, GX__SetCopyClamp_8016f618, (uint32_t c), (c));

extern "C" void GX__ClearBoundingBox_8016fecc() {
    GXClearBoundingBox();
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) Memory::Write16(gd + 2, 0);
    } catch (...) {}
}
PPC_NATIVE_OVERRIDE_VOID(8016fecc, GX__ClearBoundingBox_8016fecc, (), ());

// ============================================================================
// FIFO/State Management - No-ops
// ============================================================================

extern "C" void GX__SetDirtyState_8016ee78() {
    try { uint32_t gd = Memory::Read32(kGXDataPtrAddr); if (gd) Memory::Write32(gd + 0x5FCu, 0); } catch (...) {}
}
PPC_NATIVE_OVERRIDE_VOID(8016ee78, GX__SetDirtyState_8016ee78, (), ());

extern "C" void GX__ResetWriteGatherPipe_8016e6b0() {
    // WPAR reset - not needed on host
}
PPC_NATIVE_OVERRIDE_VOID(8016e6b0, GX__ResetWriteGatherPipe_8016e6b0, (), ());
