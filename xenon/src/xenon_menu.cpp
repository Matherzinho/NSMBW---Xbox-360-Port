// The options menu: the Xbox's side of the "Options" button of the pause window and the world map
// (nsmbw_pause_options.cpp / nsmbw_map_options.cpp call NsmbwOptionsMenuRequestOpen and wait for
// NsmbwOptionsMenuTakeReturnToPause). It also opens by itself on the title screen while no language has been chosen
// (first boot: the language list only).
//
// Everything here runs on the game thread, once a frame, from KPADRead for the first remote
// (nsmbw_kpad_overrides.cpp calls XnMenuTick, and gives the game no buttons while XnMenuSwallow is true). What to
// draw goes to the worker as a list of rectangles and texts (XnMenuList); xenon_gx.cpp MenuPass draws them a frame
// later with the font of tools/make_menufont.py.
//
// Pages: the options (language, vibration, screen, FPS, music and effects volumes, controls), the language list,
// the controls (one button per action, for every player), and a question before what restarts the game.
// The choices are saved in nsmbw360_opcoes.txt beside the .xex.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <SDL3/SDL.h>
#include "xsdk/kernel.h"
#include "xsdk/log.h"

extern "C" int XnLangCurrent();
extern "C" int XnLangCount();
extern "C" bool XnLangSave(int i);
extern "C" int XnTitleUp();   // xenon_gx.cpp: the title screen is up
extern "C" void XnRumbleStopAll();   // xenon_rumble.cpp
extern "C" void XnRumbleTick();
extern "C" void XnRumblePulse(uint32_t chan, uint32_t ms);
extern "C" int NsmbwControlsGetPad(const char* id, int slot, char* out, int n);   // nsmbw_controls.cpp
extern "C" void NsmbwControlsSetPad(const char* id, const char* first, const char* second);
extern "C" void NsmbwControlsResetPads();
extern "C" const char* NsmbwControlsPressedPadControl();
namespace MusicAttenuation {   // nsmbw_sound_volumes.cpp: the game's sound players, by category
void SetMusicVolume(float volume) noexcept;
void SetSoundEffectsVolume(float volume) noexcept;
}

// What the worker draws (xenon_gx.cpp MenuPass): 1280x720 coordinates.
struct XnMenuCmd {
    short x, y, w, h;          // a rectangle's; a text's position (x by `align`, y its top) and w its width limit
    unsigned char kind, id;    // kind 0: rectangle of solid `id` (tools/make_menufont.py SOLIDS); 1: text, id = colour set
    unsigned char align, pad;  // text: 0 left, 1 centre, 2 right
    float scale;
    char text[60];             // UTF-8; \uE000.. the button icons
};

namespace {
// ---- the options, saved -------------------------------------------------------------------------------------------
struct Opts { int vibration = 1, screen = 0, fps = 0, music = 10, effects = 10; };
const char* const kOptsFile = "game:\\nsmbw360_opcoes.txt";
Opts g_opts;
bool g_optsLoaded = false;
void LoadOpts() {
    if (g_optsLoaded) return;
    g_optsLoaded = true;
    if (FILE* f = std::fopen(kOptsFile, "rb")) {
        char key[32]; int v;
        while (std::fscanf(f, " %31[a-z_] = %d", key, &v) == 2) {
            if (!std::strcmp(key, "vibracao")) g_opts.vibration = v != 0;
            else if (!std::strcmp(key, "tela")) g_opts.screen = v >= 0 && v <= 2 ? v : 0;
            else if (!std::strcmp(key, "fps")) g_opts.fps = v != 0;
            else if (!std::strcmp(key, "musica")) g_opts.music = v >= 0 && v <= 10 ? v : 10;
            else if (!std::strcmp(key, "efeitos")) g_opts.effects = v >= 0 && v <= 10 ? v : 10;
        }
        std::fclose(f);
    }
    xsdk_log_write("nsmbw360: options: vibration %d, screen %d, fps %d, music %d, effects %d", g_opts.vibration,
                   g_opts.screen, g_opts.fps, g_opts.music, g_opts.effects);
}
void SaveOpts() {
    FILE* f = std::fopen(kOptsFile, "wb");
    if (!f) { xsdk_log_write("nsmbw360: options: cannot write %s", kOptsFile); return; }
    std::fprintf(f, "vibracao = %d\ntela = %d\nfps = %d\nmusica = %d\nefeitos = %d\n", g_opts.vibration, g_opts.screen,
                 g_opts.fps, g_opts.music, g_opts.effects);
    std::fclose(f);
}
void ApplyVolumes() {
    MusicAttenuation::SetMusicVolume(g_opts.music / 10.0f);
    MusicAttenuation::SetSoundEffectsVolume(g_opts.effects / 10.0f);
}
bool ConsoleWide() {
    static const bool wide = [] { VIDEO_MODE m{}; VdQueryVideoMode(&m); xsdk_log_write("nsmbw360: options: the console's screen is %s", m.is_widescreen ? "16:9" : "4:3"); return m.is_widescreen != 0; }();
    return wide;
}
// The game's aspect is read once (the game reads it at its start; the screen option restarts the game).
bool WideGame() {
    static const bool wide = [] { LoadOpts(); return g_opts.screen == 1 || (g_opts.screen == 0 && ConsoleWide()); }();
    return wide;
}

// ---- texts --------------------------------------------------------------------------------------------------------
// The languages in xenon_lang.cpp's order: pt, en, es, fr, de, it.
enum Text {
    tOptions, tLanguage, tVibration, tScreen, tShowFps, tMusic, tEffects, tControls, tOn, tOff, tAuto, tSelect,
    tBack, tChange, tRestart, tCancel, tLangRestart, tScreenRestart, tLost, tJump, tRun, tSpin, tBubble, tTiltL,
    tTiltR, tReset, tPress, tBackCancels, tControlsNote, tOnF, tOffF, tCount
};
const char* const kText[tCount][6] = {
    {"Opções", "Options", "Opciones", "Options", "Optionen", "Opzioni"},
    {"Idioma", "Language", "Idioma", "Langue", "Sprache", "Lingua"},
    {"Vibração", "Vibration", "Vibración", "Vibrations", "Vibration", "Vibrazione"},
    {"Tela", "Screen", "Pantalla", "Écran", "Bildformat", "Schermo"},
    {"Mostrar FPS", "Show FPS", "Mostrar FPS", "Afficher les FPS", "FPS anzeigen", "Mostra FPS"},
    {"Volume da música", "Music volume", "Volumen de la música", "Volume de la musique", "Musiklautstärke", "Volume musica"},
    {"Volume dos efeitos", "Effects volume", "Volumen de los efectos", "Volume des effets", "Effektlautstärke", "Volume effetti"},
    {"Controles", "Controls", "Controles", "Commandes", "Steuerung", "Comandi"},
    {"Ligado", "On", "Sí", "Oui", "An", "Sì"},
    {"Desligado", "Off", "No", "Non", "Aus", "No"},
    {"Automático", "Automatic", "Automático", "Automatique", "Automatisch", "Automatico"},
    {"Escolher", "Select", "Elegir", "Choisir", "Auswählen", "Scegli"},
    {"Voltar", "Back", "Volver", "Retour", "Zurück", "Indietro"},
    {"Mudar", "Change", "Cambiar", "Changer", "Ändern", "Cambia"},
    {"Reiniciar", "Restart", "Reiniciar", "Redémarrer", "Neu starten", "Riavvia"},
    {"Cancelar", "Cancel", "Cancelar", "Annuler", "Abbrechen", "Annulla"},
    {"O jogo vai reiniciar em português.", "The game will restart in English.", "El juego se reiniciará en español.",
     "Le jeu va redémarrer en français.", "Das Spiel startet auf Deutsch neu.", "Il gioco si riavvierà in italiano."},
    {"O jogo vai reiniciar para mudar a tela.", "The game will restart to change the screen.",
     "El juego se reiniciará para cambiar la pantalla.", "Le jeu va redémarrer pour changer l'écran.",
     "Das Spiel startet neu, um das Bildformat zu ändern.", "Il gioco si riavvierà per cambiare lo schermo."},
    {"O progresso não salvo será perdido.", "Unsaved progress will be lost.", "Se perderá el progreso no guardado.",
     "La progression non sauvegardée sera perdue.", "Ungespeicherter Fortschritt geht verloren.",
     "I progressi non salvati andranno persi."},
    {"Pular", "Jump", "Saltar", "Sauter", "Springen", "Salta"},
    {"Correr / bola de fogo", "Run / fireball", "Correr / bola de fuego", "Courir / boule de feu", "Rennen / Feuerball",
     "Corri / palla di fuoco"},
    {"Girar (sacudir)", "Spin (shake)", "Girar (agitar)", "Tourbillon (secouer)", "Drehen (schütteln)", "Giravolta (scuoti)"},
    {"Bolha", "Bubble", "Burbuja", "Bulle", "Blase", "Bolla"},
    {"Inclinar para a esquerda", "Tilt left", "Inclinar a la izquierda", "Incliner à gauche", "Nach links neigen",
     "Inclina a sinistra"},
    {"Inclinar para a direita", "Tilt right", "Inclinar a la derecha", "Incliner à droite", "Nach rechts neigen",
     "Inclina a destra"},
    {"Restaurar o padrão", "Reset to default", "Restablecer", "Par défaut", "Standard wiederherstellen", "Ripristina"},
    {"Aperte um botão para:", "Press a button for:", "Pulsa un botón para:", "Appuyez sur un bouton pour :",
     "Drücke eine Taste für:", "Premi un tasto per:"},
    {"\uE009 cancela", "\uE009 cancels", "\uE009 cancela", "\uE009 annule", "\uE009 bricht ab", "\uE009 annulla"},
    {"Vale para todos os jogadores.", "Applies to every player.", "Vale para todos los jugadores.",
     "S'applique à tous les joueurs.", "Gilt für alle Spieler.", "Vale per tutti i giocatori."},
    {"Ligada", "On", "Sí", "Oui", "An", "Sì"},   // "a vibração"
    {"Desligada", "Off", "No", "Non", "Aus", "No"},
};
const char* const kLangName[6] = {"Português (Brasil)", "English", "Español", "Français", "Deutsch", "Italiano"};

// ---- state --------------------------------------------------------------------------------------------------------
std::atomic<int> g_xnRestart{0};   // xenon_gx.cpp starts the .xex again at the end of the frame
enum Source { kNone, kFirstBoot, kPause };
enum Page { pMain, pLang, pLangAsk, pScreenAsk, pControls, pCapture };
enum : uint32_t { kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kA = 16, kB = 32, kBack = 64 };
constexpr int32_t kSndCursor = 120, kSndDecide = 121, kSndBack = 122;

Source g_source = kNone;
Page g_page = pMain;
int g_cursor = 0, g_mainCursor = 0, g_ctlCursor = 0, g_askLang = 0, g_askScreen = 0;
uint32_t g_prev = 0;
int g_hold = 0;                // frames a direction has been held
bool g_returnToPause = false;
bool g_releaseWait = false;    // closed: the game gets no buttons until all are let go
bool g_askedFirstBoot = false;
int g_titleFrames = 0;
int32_t g_sounds[8]; int g_soundN = 0;
int g_openFrames = 0;
int g_captureWait = 0;               // capture: frames until a press counts (everything let go first)
uint64_t g_firstOpen = 0;            // SDL_GetTicks when the menu first opened

bool FileThere(const char* p) { FILE* f = std::fopen(p, "rb"); if (f) std::fclose(f); return f != nullptr; }
void Sound(int32_t id) { if (g_soundN < 8) g_sounds[g_soundN++] = id; }
int Running() { const int c = XnLangCurrent(); return c < 0 ? 1 : c; }   // none chosen: English
const char* T(int t) { return kText[t][Running()]; }

uint32_t Buttons() {
    uint32_t b = 0;
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; ++i) {
        SDL_Gamepad* g = SDL_GetGamepadFromID(ids[i]);
        if (!g) continue;
        const int lx = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX), ly = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY);
        if (SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_UP) || ly < -20000) b |= kUp;
        if (SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_DOWN) || ly > 20000) b |= kDown;
        if (SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_LEFT) || lx < -20000) b |= kLeft;
        if (SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || lx > 20000) b |= kRight;
        if (SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_SOUTH) || SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_START)) b |= kA;
        if (SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_EAST)) b |= kB;
        if (SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_BACK)) b |= kBack;
    }
    SDL_free(ids);
    return b;
}

// ---- the list for the worker: three buffers, the middle one swapped in and out --------------------------------
constexpr int kMaxCmds = 120;
struct CmdList { int n = 0; XnMenuCmd c[kMaxCmds]; };
CmdList g_lists[3];
int g_write = 0, g_read = 2;
std::atomic<int> g_middle{1};   // bit 2: a list not yet taken
CmdList* g_cur = nullptr;

void Rect(int solid, int x, int y, int w, int h) {
    if (!g_cur || g_cur->n >= kMaxCmds) return;
    XnMenuCmd& c = g_cur->c[g_cur->n++];
    c = XnMenuCmd{}; c.kind = 0; c.id = (unsigned char)solid; c.x = (short)x; c.y = (short)y; c.w = (short)w; c.h = (short)h;
}
void Text(const char* s, int x, int y, float scale = 1.0f, int align = 0, int set = 0, int maxW = 0) {
    if (!g_cur || g_cur->n >= kMaxCmds) return;
    XnMenuCmd& c = g_cur->c[g_cur->n++];
    c = XnMenuCmd{}; c.kind = 1; c.id = (unsigned char)set; c.align = (unsigned char)align; c.scale = scale;
    c.x = (short)x; c.y = (short)y; c.w = (short)maxW;
    std::snprintf(c.text, sizeof(c.text), "%s", s);
}
void Publish() {
    g_cur = nullptr;
    g_write = g_middle.exchange(g_write | 4) & 3;
}

// ---- pages --------------------------------------------------------------------------------------------------------
enum MainRow { rLanguage, rVibration, rScreen, rFps, rMusic, rEffects, rControls };
int MainRows() { return 7; }
struct CtlRow { const char* id; int text; bool keepSecond; };
const CtlRow kCtl[] = {{"jump", tJump, false}, {"run", tRun, false}, {"spin", tSpin, false}, {"bubble", tBubble, false},
                           {"tilt_left", tTiltL, true}, {"tilt_right", tTiltR, true}};
constexpr int kCtlRows = 6;   // then "reset"

// A control's icon (tools/make_menufont.py's code points).
const char* Icon(const char* name) {
    struct M { const char* n; const char* i; };
    static const M m[] = {{"south", "\uE000"}, {"east", "\uE001"}, {"west", "\uE002"}, {"north", "\uE003"},
        {"left_shoulder", "\uE004"}, {"right_shoulder", "\uE005"}, {"left_trigger", "\uE006"}, {"right_trigger", "\uE007"},
        {"start", "\uE008"}, {"back", "\uE009"}, {"left_stick", "\uE00A"}, {"right_stick", "\uE00B"},
        {"dpad_up", "\uE00F"}, {"dpad_down", "\uE010"}, {"dpad_left", "\uE011"}, {"dpad_right", "\uE012"}};
    for (const M& e : m) if (!std::strcmp(e.n, name)) return e.i;
    static const M sticks[] = {{"lstick_up", "\uE00A\uE00F"}, {"lstick_down", "\uE00A\uE010"}, {"lstick_left", "\uE00A\uE013"},
        {"lstick_right", "\uE00A\uE014"}, {"rstick_up", "\uE00B\uE00F"}, {"rstick_down", "\uE00B\uE010"},
        {"rstick_left", "\uE00B\uE013"}, {"rstick_right", "\uE00B\uE014"}};   // the stick's button and the way
    for (const M& e : sticks) if (!std::strcmp(e.n, name)) return e.i;
    return "?";
}
void Bound(const char* id, char* out, size_t n) {
    char a[32], b[32];
    NsmbwControlsGetPad(id, 0, a, sizeof a); NsmbwControlsGetPad(id, 1, b, sizeof b);
    if (a[0] && b[0]) std::snprintf(out, n, "%s  /  %s", Icon(a), Icon(b));
    else if (a[0] || b[0]) std::snprintf(out, n, "%s", Icon(a[0] ? a : b));
    else std::snprintf(out, n, "-");
}

// The frame around a page, and its rows' cursor bar.
constexpr int kPanelX = 220, kPanelW = 840, kRowY = 168, kRowH = 50;
void Frame(const char* title, int rows, int top = 70) {
    Rect(0, 0, 0, 1280, 720);
    const int bottom = kRowY + rows * kRowH + 80;
    Rect(1, kPanelX, top, kPanelW, bottom - top);
    Text(title, 640, top + 14, 1.3f, 1, 1);
    Rect(3, kPanelX + 40, top + 84, kPanelW - 80, 2);
}
void Hint(const char* s, int rows) { Text(s, 640, kRowY + rows * kRowH + 18, 0.85f, 1); }
void Bar(int row) { Rect(2, kPanelX + 24, kRowY + row * kRowH + 2, kPanelW - 48, kRowH - 4); }
int RowTextY(int row) { return kRowY + row * kRowH + 2; }
// A row: its label on the left, its value on the right; with arrows when it is selected and can change.
void Row(int row, const char* label, const char* value, bool arrows) {
    const int y = RowTextY(row);
    Text(label, kPanelX + 50, y, 0.95f, 0, 0, 470);
    if (value) {
        Text(value, 880, y, 0.95f, 1, 0, 260);
        if (arrows && row == g_cursor) { Text("\uE013", 720, y, 0.95f, 1); Text("\uE014", 1040, y, 0.95f, 1); }
    }
}
void Slider(int row, const char* label, int v) {
    const int y = RowTextY(row);
    Text(label, kPanelX + 50, y, 0.95f, 0, 0, 450);
    Rect(4, 750, y + 20, 200, 8);
    Rect(5, 750, y + 20, v * 20, 8);
    char pct[8]; std::snprintf(pct, sizeof pct, "%d%%", v * 10);
    Text(pct, 1030, y, 0.9f, 2);
    if (row == g_cursor) { Text("\uE013", 720, y, 0.95f, 1); Text("\uE014", 1050, y, 0.85f, 0); }
}

void Draw() {
    g_cur = &g_lists[g_write];
    g_cur->n = 0;
    if (g_source == kNone && !g_xnRestart.load(std::memory_order_relaxed)) { Publish(); return; }
    char buf[96];
    switch (g_page) {
    case pMain: {
        const int rows = MainRows();
        Frame(T(tOptions), rows);
        Bar(g_cursor);
        Row(rLanguage, T(tLanguage), kLangName[Running()], false);
        Row(rVibration, T(tVibration), T(g_opts.vibration ? tOnF : tOffF), true);
        if (g_opts.screen == 0) std::snprintf(buf, sizeof buf, "%s (%s)", T(tAuto), ConsoleWide() ? "16:9" : "4:3");
        else std::snprintf(buf, sizeof buf, "%s", g_opts.screen == 1 ? "16:9" : "4:3");
        Row(rScreen, T(tScreen), buf, true);
        Row(rFps, T(tShowFps), T(g_opts.fps ? tOn : tOff), true);
        Slider(rMusic, T(tMusic), g_opts.music);
        Slider(rEffects, T(tEffects), g_opts.effects);
        Row(rControls, T(tControls), "\uE014", false);
        std::snprintf(buf, sizeof buf, "\uE011\uE012 %s     \uE000 %s     \uE001 %s", T(tChange), T(tSelect), T(tBack));
        Hint(buf, rows);
        break;
    }
    case pLang: {
        const int count = XnLangCount();
        Frame(T(tLanguage), count);
        Bar(g_cursor);
        for (int i = 0; i < count; ++i) {
            Text(kLangName[i], 640, RowTextY(i), 1.0f, 1);
            if (i == Running()) Text("\uE015", kPanelX + 60, RowTextY(i), 1.0f, 0);
        }
        if (g_source == kFirstBoot) std::snprintf(buf, sizeof buf, "\uE000 %s", kText[tSelect][g_cursor]);
        else std::snprintf(buf, sizeof buf, "\uE000 %s     \uE001 %s", kText[tSelect][g_cursor], kText[tBack][g_cursor]);
        Hint(buf, count);
        break;
    }
    case pLangAsk: case pScreenAsk: {
        const int L = g_page == pLangAsk ? g_askLang : Running();
        Frame(g_page == pLangAsk ? kText[tLanguage][L] : kText[tScreen][L], 3);
        if (g_page == pLangAsk) {
            Text(kLangName[L], 640, RowTextY(0), 1.1f, 1, 1);
            Text(kText[tLangRestart][L], 640, RowTextY(1) + 10, 0.9f, 1, 0, 760);
            Text(kText[tLost][L], 640, RowTextY(2) + 10, 0.9f, 1, 0, 760);
        } else {
            Text(g_askScreen == 0 ? T(tAuto) : g_askScreen == 1 ? "16:9" : "4:3", 640, RowTextY(0), 1.1f, 1, 1);
            Text(T(tScreenRestart), 640, RowTextY(1) + 10, 0.9f, 1, 0, 760);
            Text(T(tLost), 640, RowTextY(2) + 10, 0.9f, 1, 0, 760);
        }
        std::snprintf(buf, sizeof buf, "\uE000 %s     \uE001 %s", kText[tRestart][L], kText[tCancel][L]);
        Hint(buf, 3);
        break;
    }
    case pControls: case pCapture: {
        Frame(T(tControls), kCtlRows + 2);
        if (g_page == pControls) Bar(g_cursor);
        for (int i = 0; i < kCtlRows; ++i) {
            Bound(kCtl[i].id, buf, sizeof buf);
            Row(i, T(kCtl[i].text), buf, false);
        }
        Row(kCtlRows, T(tReset), nullptr, false);
        Text(T(tControlsNote), 640, RowTextY(kCtlRows + 1) + 6, 0.75f, 1);
        if (g_page == pCapture) {
            Rect(1, 340, 300, 600, 160);
            Rect(3, 340, 300, 600, 2);
            Text(T(tPress), 640, 318, 0.95f, 1);
            Text(T(kCtl[g_ctlCursor].text), 640, 362, 1.1f, 1, 1);
            Text(T(tBackCancels), 640, 410, 0.8f, 1);
        }
        std::snprintf(buf, sizeof buf, "\uE000 %s     \uE001 %s", T(tChange), T(tBack));
        Hint(buf, kCtlRows + 2);
        break;
    }
    }
    Publish();
}

void Open(Source s) {
    LoadOpts();
    g_source = s;
    g_page = s == kFirstBoot ? pLang : pMain;
    g_cursor = s == kFirstBoot ? 0 : 0;
    g_prev = Buttons();   // what is held now (the A that opened it) is not a press here
    g_hold = 0; g_openFrames = 0;
    if (!g_firstOpen) g_firstOpen = SDL_GetTicks() | 1;
    XnRumbleStopAll();
    xsdk_log_write("nsmbw360: language menu open (%s)", s == kFirstBoot ? "first boot" : "options");
}
void Close(bool back) {
    if (g_source == kPause) g_returnToPause = true;
    g_source = kNone; g_releaseWait = true;
    if (back) Sound(kSndBack);
}
void Restart() {
    g_xnRestart.store(1, std::memory_order_release);
    g_releaseWait = true;   // stays open until the worker starts the game again
}
void ChooseLang(int lang) {
    if (!XnLangSave(lang)) { Sound(kSndBack); Close(false); return; }
    Restart();
}
void TickMain(uint32_t pressed, uint32_t move) {
    const int rows = MainRows();
    if (move & kUp) { g_cursor = (g_cursor + rows - 1) % rows; Sound(kSndCursor); return; }
    if (move & kDown) { g_cursor = (g_cursor + 1) % rows; Sound(kSndCursor); return; }
    const int dir = (move & kRight) ? 1 : (move & kLeft) ? -1 : (pressed & kA) ? 1 : 0;
    if (pressed & kB) { Close(true); return; }
    if (dir == 0) return;
    switch (g_cursor) {
    case rLanguage: if (pressed & kA) { Sound(kSndDecide); g_mainCursor = g_cursor; g_page = pLang; g_cursor = Running(); } break;
    case rVibration: g_opts.vibration ^= 1; if (!g_opts.vibration) XnRumbleStopAll(); else XnRumblePulse(0, 350); SaveOpts(); Sound(kSndCursor); break;
    case rScreen: {
        const int next = (g_opts.screen + (dir > 0 ? 1 : 2)) % 3;
        g_askScreen = next; g_mainCursor = g_cursor; g_page = pScreenAsk; Sound(kSndDecide);
        break;
    }
    case rFps: g_opts.fps ^= 1; SaveOpts(); Sound(kSndCursor); break;
    case rMusic: case rEffects: {
        int& v = g_cursor == rMusic ? g_opts.music : g_opts.effects;
        if (pressed & kA && !(move & (kLeft | kRight))) break;
        const int nv = v + dir;
        if (nv < 0 || nv > 10) break;
        v = nv; ApplyVolumes(); SaveOpts(); Sound(kSndCursor);
        break;
    }
    case rControls: if (pressed & kA) { Sound(kSndDecide); g_mainCursor = g_cursor; g_page = pControls; g_cursor = 0; } break;
    }
}

void BackToMain() { Sound(kSndBack); g_page = pMain; g_cursor = g_mainCursor; }

void TickLang(uint32_t pressed, uint32_t move) {
    const int count = XnLangCount();
    if (move & kUp) { g_cursor = (g_cursor + count - 1) % count; Sound(kSndCursor); }
    else if (move & kDown) { g_cursor = (g_cursor + 1) % count; Sound(kSndCursor); }
    else if (pressed & kA) {
        Sound(kSndDecide);
        if (g_cursor == Running()) {   // nothing to change: keep it (the first boot's choice is saved)
            if (g_source == kFirstBoot) { XnLangSave(g_cursor); Close(false); }
            else { g_page = pMain; g_cursor = g_mainCursor; }
        } else if (g_source == kFirstBoot) ChooseLang(g_cursor);
        else { g_askLang = g_cursor; g_page = pLangAsk; }
    } else if ((pressed & kB) && g_source != kFirstBoot) BackToMain();
}

void TickControls(uint32_t pressed, uint32_t move) {
    const int rows = kCtlRows + 1;
    if (move & kUp) { g_cursor = (g_cursor + rows - 1) % rows; Sound(kSndCursor); }
    else if (move & kDown) { g_cursor = (g_cursor + 1) % rows; Sound(kSndCursor); }
    else if (pressed & kA) {
        Sound(kSndDecide);
        if (g_cursor == kCtlRows) NsmbwControlsResetPads();
        else { g_ctlCursor = g_cursor; g_page = pCapture; g_captureWait = 1; }
    } else if (pressed & kB) BackToMain();
}

void TickCapture(uint32_t now) {
    const char* c = NsmbwControlsPressedPadControl();
    if (g_captureWait) { if (!c && !(now & (kA | kBack))) g_captureWait = 0; return; }   // the A that chose the row, let go
    if (now & kBack) { Sound(kSndBack); g_page = pControls; g_cursor = g_ctlCursor; g_prev = ~0u; return; }
    if (!c) return;
    const CtlRow& r = kCtl[g_ctlCursor];
    NsmbwControlsSetPad(r.id, c, r.keepSecond ? nullptr : "");
    xsdk_log_write("nsmbw360: controls: %s = %s", r.id, c);
    Sound(kSndDecide);
    g_page = pControls; g_cursor = g_ctlCursor;
    g_captureWait = 0;
    g_prev = ~0u;   // the button just pressed does nothing more here
}

void TickAsk(uint32_t pressed) {
    if (pressed & kB) { Sound(kSndBack); g_page = g_page == pLangAsk ? pLang : pMain;
                        g_cursor = g_page == pLang ? g_askLang : g_mainCursor; return; }
    if (!(pressed & kA)) return;
    Sound(kSndDecide);
    if (g_page == pLangAsk) ChooseLang(g_askLang);
    else { g_opts.screen = g_askScreen; SaveOpts(); Restart(); }
}
} // namespace

extern "C" const XnMenuCmd* XnMenuList(int* n) {
    if (g_middle.load(std::memory_order_acquire) & 4) g_read = g_middle.exchange(g_read) & 3;
    *n = g_lists[g_read].n;
    return g_lists[g_read].c;
}
extern "C" uint32_t XnMenuView() { return g_source != kNone || g_xnRestart.load(std::memory_order_relaxed) ? 1u : 0u; }
extern "C" int XnMenuRestartAsked() { return g_xnRestart.load(std::memory_order_acquire); }
extern "C" bool XnMenuSwallow() { return g_source != kNone || g_releaseWait; }
extern "C" int XnOptVibration() { LoadOpts(); return g_opts.vibration; }
extern "C" int XnOptShowFps() { LoadOpts(); return g_opts.fps; }
extern "C" int XnWideGame() { return WideGame() ? 1 : 0; }
// The game's 4:3 picture on a 16:9 console: drawn 960 wide in the middle (on a 4:3 console it fills the 1280, which
// the console's scaler then shows at 4:3).
extern "C" int XnPillarbox() { return !WideGame() && ConsoleWide() ? 1 : 0; }
extern "C" void XnMenuTick() {
    static bool started = false;
    if (!started) { started = true; LoadOpts(); ApplyVolumes(); }
    XnRumbleTick();
    if (g_xnRestart.load(std::memory_order_relaxed)) { Draw(); return; }
    const uint32_t now = Buttons();
    if (g_releaseWait && g_source == kNone && (now & (kA | kB | kBack)) == 0) g_releaseWait = false;
    if (g_source == kNone) {
        // First boot: the title, a second after it is up.
        if (!g_askedFirstBoot && XnLangCurrent() < 0) {
            g_titleFrames = XnTitleUp() ? g_titleFrames + 1 : 0;
            if (g_titleFrames >= 60) { g_askedFirstBoot = true; Open(kFirstBoot); }
        }
        g_prev = now;
        if (g_source != kNone) Draw();
        return;
    }
    uint32_t pressed = now & ~g_prev;
    ++g_openFrames;
    g_prev = now;
    const uint32_t dirs = kUp | kDown | kLeft | kRight;
    uint32_t move = pressed & dirs;
    if (now & dirs) { if (++g_hold > 20 && (g_hold - 20) % 5 == 0) move = now & dirs; }
    else g_hold = 0;
    switch (g_page) {
    case pMain: TickMain(pressed, move); break;
    case pLang: TickLang(pressed, move); break;
    case pControls: TickControls(pressed, move); break;
    case pCapture: TickCapture(now); break;
    default: TickAsk(pressed); break;
    }
    Draw();
}

// The options menu's interface (runtime/src/product/nsmbw_options_menu.cpp on the PC).
extern "C" int32_t NsmbwOptionsMenuTakeSound() {
    if (g_soundN == 0) return -1;
    const int32_t s = g_sounds[0];
    for (int i = 1; i < g_soundN; ++i) g_sounds[i - 1] = g_sounds[i];
    --g_soundN;
    return s;
}
extern "C" bool NsmbwOptionsMenuTakeReturnToPause() {
    if (!g_returnToPause) return false;
    g_returnToPause = false;
    return true;
}
extern "C" void NsmbwOptionsMenuRequestOpen() { if (g_source == kNone) Open(kPause); }
