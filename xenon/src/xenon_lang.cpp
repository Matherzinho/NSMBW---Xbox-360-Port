// The game's language, chosen in the port (nsmbw360_idioma.txt beside the .xex) instead of the Wii's settings.
//
// The PAL disc has English, German, French, Spanish and Italian (files/EU/<Lang>EU: messages, fonts, three layouts,
// the staff roll). The game asks SCGetLanguage (0x801DD460) and picks the folder from the answer (dGameCom::
// AreaLanguageFolder, 0x800B4670): 1 English, 2 German, 3 French, 4 Spanish, 5 Italian. abi_opt.py makes the generated
// SCGetLanguage return XnSCLanguage() when that is not 0xFF.
//
// Portuguese (Brazil) is not on any disc: the game runs in English and dvd.cpp registers the files under
// <dvd root>/lang/PorEU in place of the ones under /EU/EngEU (XnLangOverlay), so a file that isn't translated stays
// English. tools/nsmbw_lang.py makes them (lang/README.md).
//
// The file holds one word: pt, en, es, fr, de, it. No file: the first boot asks (xenon_menu.cpp) and the game starts
// in English meanwhile. A change takes effect when the game starts again (the messages and fonts are read at boot);
// the menu starts it again itself (xenon_gx.cpp RestartIfAsked).
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "xsdk/kernel.h"
#include "xsdk/log.h"

namespace {
struct Lang { const char* code; uint32_t sc; const char* overlay; };
// The order of the menu.
constexpr Lang kLangs[] = {
    {"pt", 1, "PorEU"}, {"en", 1, nullptr}, {"es", 4, nullptr}, {"fr", 3, nullptr}, {"de", 2, nullptr}, {"it", 5, nullptr},
};
constexpr int kCount = sizeof kLangs / sizeof kLangs[0];
constexpr const char* kFile = "game:\\nsmbw360_idioma.txt";

int ReadChoice() {   // -1: none yet
    FILE* f = std::fopen(kFile, "rb");
    if (!f) return -1;
    char b[8] = {};
    const size_t n = std::fread(b, 1, sizeof b - 1, f);
    std::fclose(f);
    for (size_t i = 0; i < n; ++i) if (b[i] >= 'A' && b[i] <= 'Z') b[i] = char(b[i] + 32);
    for (int i = 0; i < kCount; ++i) if (std::strncmp(b, kLangs[i].code, 2) == 0) return i;
    return -1;
}
int Choice() {
    static const int c = [] {
        const int v = ReadChoice();
        xsdk_log_write("nsmbw360: language: %s", v < 0 ? "not chosen yet (English)" : kLangs[v].code);
        return v;
    }();
    return c;
}
} // namespace

extern "C" uint32_t XnSCLanguage() { const int c = Choice(); return c < 0 ? 0xFFu : kLangs[c].sc; }
extern "C" const char* XnLangOverlay() { const int c = Choice(); return c < 0 ? nullptr : kLangs[c].overlay; }
// For the menu: the language the game runs in (-1 none chosen) and the count.
extern "C" int XnLangCurrent() { return Choice(); }
extern "C" int XnLangCount() { return kCount; }
extern "C" const char* XnLangCode(int i) { return i >= 0 && i < kCount ? kLangs[i].code : ""; }

// Writes the choice; false if the file could not be written.
extern "C" bool XnLangSave(int i) {
    if (i < 0 || i >= kCount) return false;
    FILE* f = std::fopen(kFile, "wb");
    if (!f) { xsdk_log_write("nsmbw360: language: cannot write %s", kFile); return false; }
    std::fputs(kLangs[i].code, f);
    std::fputs("\n", f);
    std::fclose(f);
    xsdk_log_write("nsmbw360: language: %s saved", kLangs[i].code);
    return true;
}

// The pause window's and the world map's Options button (nsmbw_layout_patch.cpp): the Xbox's options menu, in
// the language the game runs in. Latin-1 (SetText takes a byte a letter).
extern "C" const char* XnLangMenuLabel() {
    static const char* const kLabel[kCount] = {"Op\xE7\xF5" "es", "Options", "Opciones", "Options", "Optionen", "Opzioni"};
    const int c = Choice();
    return kLabel[c < 0 ? 1 : c];
}
