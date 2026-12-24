// What the credits need of the game: whether they are on, and skipping the painting of a late frame.
#include <cstdint>
#include "ppc_runtime.h"
#include "memory.h"

// dScStage_c::m_isStaffCredit: the credits' course is on (xenon_gx.cpp, SkipLate).
extern "C" int XnInCredits() { return MemoryInline::FlatRead8(0x8042A4FFu) != 0; }
// The next frame's picture, painted by the game or not: dGraph_c::painter calls the function at its start only if there is
// one; the lists it draws are emptied by dSys_c::execute itself (xenon_gx.cpp, SkipLate).
extern "C" void XnPainter(int skip) {
    static uint32_t saved = 0;
    if (!saved && !skip) return;
    const uint32_t g = MemoryInline::FlatRead32(0x8042A238u);   // dGraph_c::ms_Instance
    if (g < 0x80000000u || g >= 0x94000000u) { saved = 0; return; }
    if (saved && MemoryInline::FlatRead32(g) == 0) MemoryInline::FlatWrite32(g, saved);
    saved = 0;
    if (skip && (saved = MemoryInline::FlatRead32(g)) != 0) MemoryInline::FlatWrite32(g, 0);
}
