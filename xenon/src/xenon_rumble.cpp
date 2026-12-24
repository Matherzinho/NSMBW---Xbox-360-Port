// Vibration: the Wii Remote's motor on the Xbox 360 controller.
//
// 0x801E1620 = WPADControlMotor(chan, command): EGG::CoreController's motor on / off (0x802BCBF0 calls it with 1,
// 0x802BCC00 with 0) for the rumble patterns the game plays (a hit, a ground pound, a quake, a POW block).
// tools/hooks.py makes the translated body call XnRumbleHook first (no retranslation needed).
//
// an earlier build passed each on / off straight to SDL and was not felt on the console: the patterns switch the motor every frame
// or two (the Wii Remote's small motor coasts between them), and the Xbox's heavy motors don't spin up in 16 ms. Now an
// "on" keeps the motors going until no "on" has come for kHoldMs (XnRumbleTick, once a frame from xenon_menu.cpp).
// the game itself only rumbles a remote whose dRemoconMng_c::dConnect_c has its "rumble allowed" byte (+85) set;
// the constructor clears it and only leaving the pause menu (0x800D0F80) sets it, so on the console a level played
// without pausing never rumbled (the an earlier build log: no request at all). XnRumbleTick keeps it set while "Vibration" is on.
// The options menu's "Vibration" turns it off; turning it on gives a short pulse (XnRumblePulse) to feel it.
#include <cstdint>
#include <SDL3/SDL.h>
#include <xsdk/log.h>
#include "memory.h"

extern "C" SDL_Gamepad* NsmbwControlsPadFor(uint32_t chan);   // nsmbw_controls.cpp: the pad that plays player chan
extern "C" int XnOptVibration();                               // xenon_menu.cpp

namespace {
constexpr uint32_t kRemoconMng = 0x8042A308u;   // dRemoconMng_c::m_instance; +4 + 4*i = player i's dConnect_c
constexpr uint32_t kCoreCtrl = 0x80377F88u;     // EGG::CoreController* per channel (+2888: its motor is usable)
bool Guest(uint32_t a) { return (a >= 0x80000000u && a < 0x81800000u) || (a >= 0x90000000u && a < 0x94000000u); }
constexpr uint64_t kHoldMs = 150, kRefreshMs = 250;
bool g_on[4], g_want[4];
uint64_t g_lastOn[4], g_sent[4], g_pulseUntil[4];
uint32_t g_said;

void Send(uint32_t c, bool on) {
    SDL_Gamepad* g = NsmbwControlsPadFor(c);
    if (!g) {
        if (g_said++ < 10) xsdk_log_write("nsmbw360: vibration: player %u has no controller", c + 1);
        return;
    }
    const bool ok = on ? SDL_RumbleGamepad(g, 0x8000, 0xC000, 400) : SDL_RumbleGamepad(g, 0, 0, 0);
    if (g_said++ < 10 || !ok)
        xsdk_log_write("nsmbw360: vibration: player %u %s%s%s", c + 1, on ? "on" : "off", ok ? "" : ", failed: ", ok ? "" : SDL_GetError());
}
} // namespace

// Every motor off (vibration turned off, or the options menu opened).
extern "C" void XnRumbleStopAll() {
    for (uint32_t c = 0; c < 4; ++c) {
        g_want[c] = false;
        g_pulseUntil[c] = 0;
        if (!g_on[c]) continue;
        g_on[c] = false;
        Send(c, false);
    }
}

// A short vibration on player chan's controller (the options menu, when vibration is turned on).
extern "C" void XnRumblePulse(uint32_t chan, uint32_t ms) {
    if (chan >= 4) return;
    const uint64_t now = SDL_GetTicks();
    g_pulseUntil[chan] = now + ms;
    g_on[chan] = true;
    g_sent[chan] = now;
    Send(chan, true);
}

extern "C" void XnRumbleHook(uint32_t chan, uint32_t command) {
    if (chan >= 4) return;
    g_want[chan] = command == 1;
    if (!g_want[chan]) return;
    const uint64_t now = SDL_GetTicks();
    g_lastOn[chan] = now;
    if (!g_on[chan] && XnOptVibration()) {
        g_on[chan] = true;
        g_sent[chan] = now;
        Send(chan, true);
    }
}

extern "C" void XnRumbleTick() {
    const uint64_t now = SDL_GetTicks();
    const bool allowed = XnOptVibration() != 0;
    static uint64_t nextLook;
    static uint32_t looks;
    const uint32_t mng = MemoryInline::FlatRead32(kRemoconMng);
    if (Guest(mng)) {
        const bool say = looks < 6 && now >= nextLook;
        if (say) { nextLook = now + 20000; ++looks; }
        for (uint32_t c = 0; c < 4; ++c) {
            const uint32_t conn = MemoryInline::FlatRead32(mng + 4 + 4 * c);
            if (!Guest(conn)) continue;
            const uint8_t was = MemoryInline::FlatRead8(conn + 85);
            if (allowed && !was) MemoryInline::FlatWrite8(conn + 85, 1);
            if (say && c == 0) {
                const uint32_t ch = MemoryInline::FlatRead32(conn + 4);
                const uint32_t core = ch < 4 ? MemoryInline::FlatRead32(kCoreCtrl + 4 * ch) : 0u;
                xsdk_log_write("nsmbw360: vibration: player 1 allowed byte %u, controller %08X motor field %08X", was, core, Guest(core) ? MemoryInline::FlatRead32(core + 2888) : 0u);
            }
        }
    }
    for (uint32_t c = 0; c < 4; ++c) {
        if (!g_on[c]) continue;
        const bool pulse = now < g_pulseUntil[c];
        const bool game = allowed && (g_want[c] || now - g_lastOn[c] <= kHoldMs);
        if (!pulse && !game) {
            g_on[c] = false;
            Send(c, false);
        } else if (now - g_sent[c] > kRefreshMs) {   // SDL stops it after the 400 ms it was given
            g_sent[c] = now;
            Send(c, true);
        }
    }
}
