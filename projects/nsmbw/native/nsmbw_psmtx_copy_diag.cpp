// DIAGNOSTIC / candidate fix: native PSMTXCopy (0x801C0640, function_map.txt).
//
// nw4r::g3d::CalcWorld (0x80250FB0) opens with PSMTXCopy(pRootMtx -> pWorldMtxArray[0]) and every
// per-node fast path in its helpers (0x80256490 etc.) reduces to PSMTXCopy / PSMTXConcat of valid
// inputs - yet every slot of the node array reads zero afterwards (NSMBW_LOG_SCNOBJ). The SDK's
// PSMTXCopy is 6 psq_l/psq_st pairs (paired-single quantized load/store through GQR0). Replacing
// only this leaf with a plain 12-float copy is the narrowest possible test of whether the
// translated paired-single memory ops are what zero the matrices. Semantics: dst = src, 3x4 floats,
// big-endian in guest memory. Requires a shard-manifest regen (new override address).
#include "hle_stubs.h"
#include "ppc_runtime.h"
#include "memory.h"
#if defined(__PPC__)
#include "xenon/xenon_fx.h"
#endif

extern "C" void PSMTXCopy_Native_801C0640(uint32_t src, uint32_t dst) {
#if defined(__PPC__)
    const uint32_t* const s = &XnMem::At<uint32_t>(src, 0);
    uint32_t* const d = &XnMem::At<uint32_t>(dst, 0);
    const uint32_t a0 = s[0], a1 = s[1], a2 = s[2], a3 = s[3], a4 = s[4], a5 = s[5];
    const uint32_t a6 = s[6], a7 = s[7], a8 = s[8], a9 = s[9], a10 = s[10], a11 = s[11];
    d[0] = a0; d[1] = a1; d[2] = a2; d[3] = a3; d[4] = a4; d[5] = a5;
    d[6] = a6; d[7] = a7; d[8] = a8; d[9] = a9; d[10] = a10; d[11] = a11;
#else
    for (int i = 0; i < 12; ++i) {
        Memory::WriteFloat32(dst + static_cast<uint32_t>(i * 4),
                             Memory::ReadFloat32(src + static_cast<uint32_t>(i * 4)));
    }
#endif
}
PPC_NATIVE_OVERRIDE_VOID(801C0640, PSMTXCopy_Native_801C0640, (uint32_t src, uint32_t dst), (src, dst));
