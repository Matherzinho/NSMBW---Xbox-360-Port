// the disc's files, looked at before the game starts (nsmbw_product.cpp calls XnCheckDisc before its DVDInit).
// Without them the runtime ended at once ("DVD data is unavailable") and the player only saw the dashboard again. Now a
// screen says what is missing, in Portuguese, English and Spanish, until a button is pressed.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>
#include <SDL3/SDL_timer.h>
#include "xsdk/gpu.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/present.h"
#include "xsdk/text.h"
#include "xn_pakorder.h"

namespace {
bool Exists(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (f) std::fclose(f);
    return f != nullptr;
}
void Say(const char* title, const char* text, uint32_t frames = 60 * 600) {
    uint32_t w = 0, h = 0;
    if (!NT_SUCCESS(xsdk_gpu_open())) return;
    if (!NT_SUCCESS(xsdk_present_open(XSDK_DISPLAY_720P, 2, 1, &w, &h)) || !NT_SUCCESS(xsdk_text_open())) return;
    bool up = false;                       // what is held at the start doesn't count
    for (uint32_t frame = 0; frame < frames; ++frame) {
        bool held = false;
        for (uint32_t u = 0; u < 4; ++u) {
            INPUT_STATE in = {};
            if (XamInputGetState(u, 0, &in) == ERROR_SUCCESS) held |= (in.gamepad.buttons & (INPUT_GAMEPAD_A | INPUT_GAMEPAD_B | INPUT_GAMEPAD_BACK | INPUT_GAMEPAD_START)) != 0;
        }
        if (!held) up = true;
        if (held && up && frame > 30) break;
        uint32_t address;
        if (!NT_SUCCESS(xsdk_present_begin(&address, 5000))) break;
        xsdk_gpu_set_target(w, h);
        if (frame > 0) {
            xsdk_text_draw(100, 70, 2, 0xFFFFD040, title);
            xsdk_text_draw(100, 140, 1, 0xFFFFFFFF, text);
        }
        xsdk_gpu_resolve(address, w, h, 0xFF101830);
        xsdk_present_end();
    }
    xsdk_text_close();
    xsdk_present_close();
    xsdk_gpu_close();
}

// nsmbw.pak, every disc file in one (tools/make_pak.py has the layout), made on the first start: with it the
// scenes load without looking up each of the 1210 files on the drive, and the next ones are read ahead (xenon_io.cpp).
// About a minute and 350 MB. B or Back leaves it for good (nsmbw360_sem_pak.txt); anything that fails (no room, a
// read error) deletes what there is and the game goes on with the files one by one.
bool g_screen = false;
uint32_t g_w = 0, g_h = 0;
void Progress(uint32_t done, uint32_t all) {      // MB
    uint32_t address;
    if (!g_screen || !NT_SUCCESS(xsdk_present_begin(&address, 5000))) return;
    xsdk_gpu_set_target(g_w, g_h);
    xsdk_text_draw(100, 70, 2, 0xFFFFD040, "New Super Mario Bros. Wii");
    xsdk_text_draw(100, 150, 1, 0xFFFFFFFF,
        "Preparando o jogo no console. Só acontece uma vez.\n\n"
        "Getting the game ready on the console. It only happens once.\n\n"
        "Preparando el juego en la consola. Solo ocurre una vez.");
    char bar[40 * 3 + 1]; int n = 0;
    const uint32_t full = all ? done * 40 / all : 0;
    for (uint32_t i = 0; i < 40; ++i) { std::memcpy(bar + n, i < full ? "\xE2\x96\x88" : "\xE2\x96\x91", 3); n += 3; }
    bar[n] = 0;
    xsdk_text_draw(100, 320, 2, 0xFF60D060, bar);
    char line[64]; std::snprintf(line, sizeof line, "%u%%   (%u / %u MB)", all ? done * 100 / all : 0, done, all);
    xsdk_text_draw(100, 380, 1, 0xFFFFFFFF, line);
    xsdk_text_draw(100, 460, 1, 0xFFB0B0B0, "B: pular / skip / omitir");
    xsdk_gpu_resolve(address, g_w, g_h, 0xFF101830);
    xsdk_present_end();
}
bool SkipHeld() {
    bool held = false;
    for (uint32_t u = 0; u < 4; ++u) {
        INPUT_STATE in = {};
        if (XamInputGetState(u, 0, &in) == ERROR_SUCCESS) held |= (in.gamepad.buttons & (INPUT_GAMEPAD_B | INPUT_GAMEPAD_BACK)) != 0;
    }
    return held;
}
void Put32(std::vector<uint8_t>& v, uint32_t x) { for (int k = 24; k >= 0; k -= 8) v.push_back(uint8_t(x >> k)); }
void MakePak(const char* dir) {
    namespace fs = std::filesystem;
    if (Exists("game:\\nsmbw.pak") || Exists("game:\\nsmbw360_sem_pak.txt")) return;
    struct Item { std::string path, key; uint32_t size, at, rank; };
    std::vector<Item> items;
    std::unordered_map<std::string, uint32_t> rank;
    for (uint32_t i = 0; i < sizeof kPakOrder / sizeof *kPakOrder; ++i) rank.emplace(kPakOrder[i], i);
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    const size_t skip = std::strlen(dir) + 1;
    for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (!it->is_regular_file(e2)) continue;
        const uint64_t size = it->file_size(e2);
        if (e2 || size > 0x40000000u) continue;
        Item f{it->path().string(), {}, (uint32_t)size, 0, ~0u};
        if (f.path.size() <= skip) continue;
        f.key = f.path.substr(skip);
        for (char& c : f.key) { if (c == '\\') c = '/'; else if (c >= 'A' && c <= 'Z') c = char(c + 32); }
        const auto r = rank.find(f.key);
        if (r != rank.end()) f.rank = r->second;
        items.push_back(std::move(f));
    }
    if (ec || items.size() < 1000) { xsdk_log_write("nsmbw360: pak: only %u files listed, not made", (unsigned)items.size()); return; }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.rank != b.rank ? a.rank < b.rank : a.key < b.key; });
    auto align = [](uint32_t x) { return (x + 2047u) & ~2047u; };
    uint32_t at = 16;
    for (const Item& f : items) at += 10 + (uint32_t)f.key.size();
    at = align(at);
    const uint32_t start = at;
    for (Item& f : items) { f.at = at; at = align(at + f.size); }
    const uint32_t total = at;
    std::vector<uint8_t> head = {'N', 'P', 'A', 'K'};
    Put32(head, 1); Put32(head, (uint32_t)items.size()); Put32(head, start);
    for (const Item& f : items) {
        Put32(head, f.at); Put32(head, f.size);
        head.push_back(uint8_t(f.key.size() >> 8)); head.push_back(uint8_t(f.key.size()));
        head.insert(head.end(), f.key.begin(), f.key.end());
    }
    head.resize(start);
    constexpr uint32_t kBuf = 2u << 20;
    uint8_t* const buf = static_cast<uint8_t*>(std::malloc(kBuf));
    static const char kPart[] = "game:\\nsmbw.pak.part";
    FILE* const out = buf ? std::fopen(kPart, "wb") : nullptr;
    if (!out) { std::free(buf); xsdk_log_write("nsmbw360: pak: could not be created"); return; }
    std::setvbuf(out, nullptr, _IONBF, 0);
    g_screen = NT_SUCCESS(xsdk_gpu_open()) && NT_SUCCESS(xsdk_present_open(XSDK_DISPLAY_720P, 2, 1, &g_w, &g_h)) && NT_SUCCESS(xsdk_text_open());
    const uint32_t t0 = (uint32_t)SDL_GetTicks();
    uint32_t drawn = 0;
    bool ok = true, skipped = false, up = false;
    uint32_t have = 0, written = 0;                  // the buffer's bytes; what is on the drive
    auto flush = [&] { if (have && std::fwrite(buf, 1, have, out) != have) ok = false; written += have; have = 0; };
    auto pump = [&] {
        const uint32_t now = (uint32_t)SDL_GetTicks();
        if (!SkipHeld()) up = true; else if (up) skipped = true;
        if (now - drawn >= 200 || !drawn) { drawn = now; Progress(written >> 20, total >> 20); }
    };
    auto put = [&](const uint8_t* p, uint32_t n) { while (n && ok) { const uint32_t k = std::min(n, kBuf - have); if (p) { std::memcpy(buf + have, p, k); p += k; } else std::memset(buf + have, 0, k); have += k; n -= k; if (have == kBuf) flush(); } };
    put(head.data(), start);
    for (const Item& f : items) {
        if (!ok || skipped) break;
        FILE* const in = std::fopen(f.path.c_str(), "rb");
        if (!in) { ok = false; break; }
        std::setvbuf(in, nullptr, _IONBF, 0);
        for (uint32_t left = f.size; left && ok && !skipped;) {
            const uint32_t k = std::min(left, kBuf - have);
            if (std::fread(buf + have, 1, k, in) != k) { ok = false; break; }
            have += k; left -= k;
            if (have == kBuf) { flush(); pump(); }
        }
        std::fclose(in);
        put(nullptr, align(f.size) - f.size);
        pump();
    }
    if (ok && !skipped) flush();
    if (std::fclose(out) != 0) ok = false;
    std::free(buf);
    if (ok && !skipped && written == total) ok = std::rename(kPart, "game:\\nsmbw.pak") == 0; else ok = false;
    if (!ok) std::remove(kPart);
    if (skipped) if (FILE* f = std::fopen("game:\\nsmbw360_sem_pak.txt", "wb")) { std::fputs("Apague este arquivo para o jogo montar o nsmbw.pak. / Delete this file and the game will make nsmbw.pak.\r\n", f); std::fclose(f); }
    if (g_screen) { Progress(total >> 20, total >> 20); xsdk_text_close(); xsdk_present_close(); xsdk_gpu_close(); }
    xsdk_log_write("nsmbw360: pak: %s: %u files, %u of %u MB in %.1f s", ok ? "made" : skipped ? "skipped" : "failed", (unsigned)items.size(), written >> 20, total >> 20, ((uint32_t)SDL_GetTicks() - t0) / 1000.0);
}
} // namespace

extern "C" bool XnExeLoad(const char* folder);   // xenon_exe.cpp
static const char kOther[] =
    "Seu disco é de outra revisão. O port precisa da versão EUROPEIA (PAL), Revisão 1.\n\n"
    "Your disc is another revision. The port needs the EUROPEAN (PAL) version, Revision 1.\n\n"
    "Tu disco es de otra revisión. El port necesita la versión EUROPEA (PAL), Revisión 1.\n\n\nA / B";
static const char kBad[] =
    "Os arquivos do jogo estão incompletos ou são de outra versão. Copie de novo as pastas files\ne sys do SEU disco (PAL, Revisão 1). O log diz qual arquivo falhou.\n\n"
    "The game's files are incomplete or from another version. Copy the files and sys folders of\nYOUR disc (PAL, Revision 1) again. The log names the file that failed.\n\n"
    "Los archivos del juego están incompletos o son de otra versión. Copia de nuevo las carpetas\nfiles y sys de TU disco (PAL, Revisión 1). El registro indica qué archivo falló.\n\n\n"
    "      sys\\main.dol\n      files\\rels\\d_basesNP.rel.LZ, d_enemiesNP, d_en_bossNP, d_profileNP\n\n\nA / B";
extern "C" void XnCheckDisc() {
    const bool inFolder = Exists("game:\\nsmbw\\sys\\fst.bin"), beside = !inFolder && Exists("game:\\sys\\fst.bin");
    const char* const boot = inFolder ? "game:\\nsmbw\\sys\\boot.bin" : "game:\\sys\\boot.bin";
    const char* const probe = inFolder ? "game:\\nsmbw\\files\\WIIMJ2DNP.str" : "game:\\files\\WIIMJ2DNP.str";
    char id[8] = {};
    if (inFolder || beside)
        if (FILE* f = std::fopen(boot, "rb")) { if (std::fread(id, 1, 8, f) != 8) id[0] = 0; std::fclose(f); }
    xsdk_log_write("nsmbw360: disc: %s, id %.6s revision %d", inFolder ? "nsmbw\\" : beside ? "beside the .xex" : "not found", id[0] ? id : "?", id[7]);
    if ((inFolder || beside) && Exists(probe) && (!id[0] || std::memcmp(id, "SMNP01", 6) == 0) && !Exists("game:\\zsetup.txt")) {
        const bool test = Exists("game:\\zsetup2.txt");      // the other revision's screen, for 5 s
        if ((id[0] && id[7] != 1) || test)
            Say("New Super Mario Bros. Wii", kOther, test ? 300 : 60 * 600);
        if (id[0] && id[7] != 1) std::_Exit(0);              // the program is read from the disc: it has to be this one
        if (!XnExeLoad(inFolder ? "nsmbw" : ".") || Exists("game:\\zexebad.txt")) {
            Say("New Super Mario Bros. Wii", kBad);
            std::_Exit(0);
        }
        MakePak(inFolder ? "nsmbw/files" : "files");
        return;
    }
    static char text[2400];
    if (id[0] && std::memcmp(id, "SMNP01", 6) != 0) {
        std::snprintf(text, sizeof text,
            "Este disco (%.6s) não funciona aqui. O port precisa da versão EUROPEIA (PAL), Revisão 1:\nSMNP01. Extraia esse disco no Dolphin e troque as pastas files e sys.\n\n"
            "This disc (%.6s) does not work here. The port needs the EUROPEAN (PAL) version, Revision 1:\nSMNP01. Extract that disc with Dolphin and replace the files and sys folders.\n\n"
            "Este disco (%.6s) no funciona aquí. El port necesita la versión EUROPEA (PAL), Revisión 1:\nSMNP01. Extrae ese disco con Dolphin y cambia las carpetas files y sys.\n\n\nA / B", id, id, id);
        Say("New Super Mario Bros. Wii", text);
    } else {
        std::snprintf(text, sizeof text, "%s",
            "Faltam os arquivos do jogo. Extraia o SEU disco (PAL, Revisão 1) no Dolphin e copie as\npastas files e sys para a mesma pasta do NSMBW360.xex. Veja o LEIA-ME.\n\n"
            "The game's files are missing. Extract YOUR disc (PAL, Revision 1) with Dolphin and copy the\nfiles and sys folders next to NSMBW360.xex.\n\n"
            "Faltan los archivos del juego. Extrae TU disco (PAL, Revisión 1) con Dolphin y copia las\ncarpetas files y sys junto a NSMBW360.xex.\n\n\n"
            "      NSMBW360.xex\n      files\\\n      sys\\\n\n\nA / B");
        Say("New Super Mario Bros. Wii", text);
    }
    xsdk_log_write("nsmbw360: disc: nothing to play, back to the dashboard");
    std::_Exit(0);
}
