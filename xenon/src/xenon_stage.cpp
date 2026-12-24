// an earlier build, only used by a measuring build (abi_opt.py -stage): the time of each stage of the frame and of each kind of
// object's step, two clock reads around a few hundred calls a frame, so what is measured is the build as it is.
#include "xenon/xenon_fx.h"
#include <xsdk/log.h>
#include <cstdio>
namespace {
struct Slot { uint32_t key, n; uint64_t ticks; } g_slots[1024];
uint32_t g_frames = 0;
// slow frames apart. cur = this frame's ticks per slot; spike/calm = summed over frames over/under 17.4 ms.
uint32_t g_cur[1024]; uint64_t g_spike[1024], g_calm[1024]; uint32_t g_nSpike = 0, g_nCalm = 0, g_lastEnd = 0;
}
extern "C" void XnStageAdd(uint32_t key, uint32_t t0) {
    uint32_t t; __asm__ volatile("mftb %0" : "=r"(t));
    for (uint32_t i = (key * 2654435761u) >> 22, k = 0; k < 1024; ++k, i = (i + 1) & 1023) {
        Slot& s = g_slots[i];
        if (s.key == 0) s.key = key;
        if (s.key == key) { ++s.n; s.ticks += t - t0; g_cur[i] += t - t0; break; }
    }
    if (key != 0x800E47D0u) return;
    {
        const uint32_t len = t - g_lastEnd; g_lastEnd = t;
        const bool spike = len > 49875u * 174u / 10u;
        if (len < 49875u * 100u) { if (spike) ++g_nSpike; else ++g_nCalm; for (int i = 0; i < 1024; ++i) { (spike ? g_spike : g_calm)[i] += g_cur[i]; g_cur[i] = 0; } }
        else for (int i = 0; i < 1024; ++i) g_cur[i] = 0;
    }
    if (++g_frames % 600) return;
    if (g_nSpike && g_nCalm) {   // what grows in the slow frames: per-frame average, slow minus normal
        xsdk_log_write("nsmbw360: spike: %u slow frames, %u normal", g_nSpike, g_nCalm);
        static bool used[1024];
        for (int i = 0; i < 1024; ++i) used[i] = false;
        for (int k = 0; k < 25; ++k) {
            int best = -1; double bd = 0.03;
            for (int i = 0; i < 1024; ++i) if (!used[i] && g_slots[i].key) { const double d = ((double)g_spike[i] / g_nSpike - (double)g_calm[i] / g_nCalm) / 49875.0; if (d > bd) { bd = d; best = i; } }
            if (best < 0) break;
            used[best] = true;
            xsdk_log_write("nsmbw360: spike: +%.3f ms (%.3f vs %.3f) %08X", bd, g_spike[best] / 49875.0 / g_nSpike, g_calm[best] / 49875.0 / g_nCalm, g_slots[best].key);
        }
    }
    for (int i = 0; i < 1024; ++i) { g_spike[i] = 0; g_calm[i] = 0; }
    g_nSpike = g_nCalm = 0;
    const double ms = 1.0 / 49875.0 / 600.0;
    xsdk_log_write("nsmbw360: stage: ---- frame %u", g_frames);
    for (int k = 0; k < 130; ++k) {
        Slot* top = nullptr;
        for (Slot& s : g_slots) if (s.ticks && (!top || s.ticks > top->ticks)) top = &s;
        if (!top || top->ticks * ms < 0.02) break;
        char name[40] = "";                                  // an object's model: its MDL0, then that one's name
        const uint32_t o = top->key & ~3u;
        auto ok = [](uint32_t a) { return (a >= 0x80000000u && a < 0x81700000u) || (a >= 0x90000000u && a < 0x93FE0000u); };
        // the model's own words, and its owner's (+0xF0), searched for a pointer to an MDL0 (or to a ResMdl word that points at one)
        for (int pass = 0; pass < 2 && ok(o) && o > 0x80990000u && !name[0]; ++pass) {
            const uint32_t base = pass ? XnMem::Read32(o + 0xF0) : o;
            if (!ok(base)) continue;
            for (uint32_t w = 0; w < 0x200 && !name[0]; w += 4) {
                uint32_t m = XnMem::Read32(base + w);
                if ((m & 3) || !ok(m)) continue;
                if (XnMem::Read32(m) != 0x4D444C30u) { const uint32_t m2 = XnMem::Read32(m); if ((m2 & 3) || !ok(m2) || XnMem::Read32(m2) != 0x4D444C30u) continue; m = m2; }
                const uint32_t p = m + XnMem::Read32(m + 0x48);
                if (ok(p)) for (int c = 0; c < 39; ++c) { const uint32_t b = XnMem::Read32((p + c) & ~3u) >> (24 - 8 * ((p + c) & 3)) & 255; if (b < 32 || b > 126) break; name[c] = char(b); name[c + 1] = 0; }
            }
        }
        if (ok(o) && o > 0x80990000u) for (uint32_t w = 0xD0; w < 0x120 && !name[0]; w += 4) {
            const uint32_t m = XnMem::Read32(o + w);
            if (!(m & 3) && ok(m) && XnMem::Read32(m) == 0x4D444C30u) {
                const uint32_t p = m + XnMem::Read32(m + 0x48);
                if (ok(p)) for (int c = 0; c < 39; ++c) { const uint32_t b = XnMem::Read32((p + c) & ~3u) >> (24 - 8 * ((p + c) & 3)) & 255; if (b < 32 || b > 126) break; name[c] = char(b); name[c + 1] = 0; }
            }
        }
        if (!name[0] && o > 0x80990000u && ok(o) && top->ticks * ms > 0.1) {     // not a model: its functions
            const uint32_t v = XnMem::Read32(o);
            const uint32_t u = XnMem::Read32(o + 0xF0);
            if (ok(u)) {
                char t[200]; int n = 0; uint32_t vt = 0;
                for (int k = 0; k < 14; ++k) { const uint32_t w = XnMem::Read32(u + 4 * k); n += std::snprintf(t + n, sizeof t - n, " %08X", w); if (!vt && ok(w) && ((w >= 0x802E0000u && w < 0x80430000u) || (w > 0x80700000u && w < 0x80B00000u))) vt = w; }
                xsdk_log_write("nsmbw360: stage: of %08X: user %08X:%s", o, u, t);
                if (vt) { n = 0; for (int k = 0; k < 14; ++k) n += std::snprintf(t + n, sizeof t - n, " %08X", XnMem::Read32(vt + 4 * k)); xsdk_log_write("nsmbw360: stage: of %08X: table %08X:%s", o, vt, t); }
            }
            if (ok(v)) xsdk_log_write("nsmbw360: stage: of %08X: %08X: %08X %08X %08X %08X %08X %08X %08X %08X, owner words %08X %08X", o, v, XnMem::Read32(v + 8), XnMem::Read32(v + 12), XnMem::Read32(v + 16), XnMem::Read32(v + 20),
                                      XnMem::Read32(v + 24), XnMem::Read32(v + 28), XnMem::Read32(v + 32), XnMem::Read32(v + 36), XnMem::Read32(o + 0xE8), XnMem::Read32(o + 0xEC));
        }
        xsdk_log_write("nsmbw360: stage: %6.3f ms %7.1f calls %08X %s", top->ticks * ms, top->n / 600.0, top->key, name);
        top->ticks = 0;
    }
    for (Slot& s : g_slots) { s.ticks = 0; s.n = 0; }
}
