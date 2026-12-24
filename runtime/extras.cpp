// In-game EXTRAS menu.
//
// Frontend structure (see docs/re-notes.md, "Frontend menus"):
//   - Each screen is a state; 0x46a890(id) returns its handler from the table at 0x4b7930 ({id, handler} pairs).
//     The main loop (0x4632fe) calls handler(cfg) every frame and the return value is the next state.
//   - A menu is a 0x2c-byte header (title[0x20], +0x20 own state, +0x24 back state, +0x28 count, +0x29 selection)
//     followed by 0x44-byte items: text[0x20], +0x20 enabled, +0x24 next state, +0x28 transition id
//     (0x10 = backwards), +0x2c 1, +0x30/+0x34 left/right handlers (select calls +0x34 when +0x30 is set),
//     +0x38/+0x3c left/right enable, +0x40 help text.
//   - 0x46e7f8(menu) runs the intro transition, 0x46e2f2(menu, cfg) runs a frame; 0x52eb10 is the shared
//     "menu is up" flag the handlers use to tell the two apart.
// We relocate the main menu (0x4b6798) into a 5-item copy with EXTRAS before QUIT, and add a new state for the
// Extras screen by wrapping 0x46a890.
#include "extras.h"
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <string>
#include "../common/shared.h"
#include "log.h"
#include "patch.h"
#include "input.h"
#include "engine.h"

namespace {

constexpr int kExtrasState = 0x40;
constexpr int kCheatsState = 0x41;
constexpr int kQolState = 0x42;
constexpr int kGraphicsState = 0x1e;
constexpr uintptr_t kGraphicsMenu = 0x4b6600;
constexpr int kCheats = 22;
// Icon ids for our items: real game ids (see "menu icons" below), never drawn.
constexpr int kExtrasIcon = 0x24;
constexpr int kSubIcon = 0x21;
constexpr uintptr_t kMainMenu = 0x4b6798;
constexpr int kHdr = 0x2c, kItem = 0x44;

struct Menu {
    uint8_t b[kHdr + 8 * kItem];
    uint8_t* item(int i) { return b + kHdr + i * kItem; }
};
Menu g_main, g_extras, g_cheats, g_qol;

uint32_t& U(void* p, int off) { return *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(p) + off); }
int& Gi(uintptr_t a) { return *reinterpret_cast<int*>(a); }
uint8_t* Cfg() {
    return *reinterpret_cast<uint8_t**>(0x4b0670); }

using MenuRunFn = int(__stdcall*)(void* menu, void* arg);
using MenuInitFn = int(__stdcall*)(void* menu);
using CfgFn = void(__stdcall*)(void* cfg);
using IntFn = void(__stdcall*)(int);
using VoidFn = void(__cdecl*)();
const auto MenuRun = reinterpret_cast<MenuRunFn>(0x46e2f2);
const auto MenuInit = reinterpret_cast<MenuInitFn>(0x46e7f8);
const auto SaveCfg = reinterpret_cast<CfgFn>(0x466f85);
const auto SetShowdown = reinterpret_cast<IntFn>(0x4696f9);
const auto CheatSpeech = reinterpret_cast<VoidFn>(0x476e79);
using AllowedFn = int(__stdcall*)(int idx);
const auto CheatAllowedRaw = reinterpret_cast<AllowedFn>(0x476da8);
uint8_t* Cfg();
int CheatAllowed(int i) { return Cfg() ? CheatAllowedRaw(i) : 1; }
const auto CheatRelockSide = reinterpret_cast<VoidFn>(0x476ce9);  // CMLOCK
const auto CheatGarageSide = reinterpret_cast<VoidFn>(0x476d20);  // CMGARAGE

// Cheat names as typed on the game's cheat screen (table 0x4b92f0, stored encrypted).
const char* const kCheatNames[kCheats] = {"CMMICRO", "CMCHUN",   "CMSTARS", "CMTOON",   "CMMAYHEM", "CMLOGRAV", "CMRAINUP", "CMCATDOG",
                                          "CMNOHITS", "CMUPSIDE", "CMHANDY", "CODIES",   "CMDISCO",  "CMFOLLOW", "CMLOCK",   "GONGOGO",
                                          "CMCOPTER", "XBOOSTME", "JHAMMO",  "CMIMPOSS", "CMGARAGE", "PATSCREEM"};
// What each cheat does, shown in the Cheats screen (from the community cheat lists; CODIES/GONGOGO are
// not documented anywhere, GONGOGO gates the bonus cars on the car select screen).
const char* const kCheatLabels[kCheats] = {"OVERHEAD VIEW",      "GO KART VIEW",     "NIGHT SKY",        "CARTOON SKY",
                                           "AGGRESSIVE DRIVERS", "LOW GRAVITY",      "RAIN FALLS UP",    "HEAVY RAIN",
                                           "NO COLLISIONS",      "UPSIDE DOWN",      "BIG HANDS",        "CODIES SECRET",
                                           "DISCO FOG",          "TRACKSIDE CAMERA", "LOCK TRACKS",      "EXTRA CARS",
                                           "HELICOPTER VIEW",    "DOUBLE SPEED",     "ALL TRACKS",       "HARDER OPPONENTS",
                                           "BONUS CARS",         "TOCA SHOWDOWN"};
// Browsable in the Cheats screen: everything except CODIES (effect unknown), CMDISCO (the game never allows
// it) and CMLOCK (an action).
bool Browsable(int i) { return i != 11 && i != 12 && i != 14; }

// Cheats the player wants on. The game wipes all cheat flags at start-up and on mode selection
// (0x468653); we replace that with "apply the wanted set, minus what the current mode forbids" and keep the
// wanted set in tocafix.ini so it survives sessions.
uint32_t g_want = 0;
bool g_wantKnown = false;
uint32_t g_applied = 0;


const char kHelpExtras[] = "BONUS FEATURES";
const char kHelpUnlock[] = "UNLOCK ALL CARS TRACKS AND MODES";
const char kHelpBack[] = "RETURN TO THE MAIN MENU";
const char kHelpCheats[] = "SWITCH INDIVIDUAL CHEATS ON OR OFF";
const char kHelpBrowse[] = "LEFT RIGHT TO CHOOSE  SELECT TO SWITCH";
const char kHelpAllOff[] = "SWITCH EVERY CHEAT OFF";
const char kHelpBackExtras[] = "RETURN TO EXTRAS";
const char kHelpQol[] = "OPTIONAL FIXES FOR ANNOYANCES";
const char kHelpStorm[] = "LIGHTNING FLASHES IN STORMS";
const char kHelpFilter[] = "SMOOTH OR PIXELATED TEXTURES";
const char kHelpSpin[] = "SUDDEN SPINS WHEN THE CAR SLIDES";

void SetText(uint8_t* item, const char* s) {
    memset(item, 0, 0x20);
    strncpy(reinterpret_cast<char*>(item), s, 0x1f);
}

int CheatFlag(int idx) { return Cfg() ? int(U(Cfg(), 0x48 + idx * 4)) : 0; }
uint32_t CfgMask() {
    uint32_t m = 0;
    for (int i = 0; i < kCheats; ++i) if (CheatFlag(i)) m |= 1u << i;
    return m;
}
void SaveWant() {
    wchar_t v[16];
    swprintf(v, 16, L"0x%06lx", (unsigned long)g_want);
    WritePrivateProfileStringW(L"cheats", L"enabled", v, tf::IniPath().c_str());
}
// Pick up cheats typed on the game's own cheat screen since we last applied ours.
void SyncFromGame() {
    if (!Cfg()) return;
    uint32_t now = CfgMask();
    if (!g_wantKnown) { g_want = now; g_wantKnown = true; SaveWant(); }
    else if (now != g_applied) { g_want = (g_want & ~(now ^ g_applied)) | (now & (now ^ g_applied)); SaveWant(); }
    g_applied = now;
}
void ApplyWant() {
    uint8_t* c = Cfg();
    if (!c) return;
    for (int i = 0; i < kCheats; ++i) U(c, 0x48 + i * 4) = ((g_want >> i) & 1) && CheatAllowed(i) ? 1 : 0;
    g_applied = CfgMask();
}
// Replacement for 0x468653 (clear all cheats).
void __cdecl ResetCheats() {
    SyncFromGame();
    ApplyWant();
}
// Whether Unlock everything is in effect: the saved cheat selection (the live flags are cleared on every save and
// only re-applied, where the game allows them, when a race mode is picked) plus the saved bonus unlocks.
bool AllUnlocked() {
    uint8_t* c = Cfg();
    return c && ((g_want >> 15) & 1) && ((g_want >> 18) & 1) && U(c, 0x38) && U(c, 0x3c) && U(c, 0x40);
}

void RefreshLabels() { SetText(g_extras.item(0), AllUnlocked() ? "EVERYTHING UNLOCKED" : "UNLOCK EVERYTHING"); }

// Mirrors what the cheat-entry screen (0x4765bb) does for the unlock codes:
//   15 GONGOGO (all cars), 18 JHAMMO (all tracks), 20 CMGARAGE (bonus championships: cfg+0x3c/+0x40),
//   21 PATSCREEM (cfg+0x38 + 0x4696f9(1)).
void __stdcall UnlockEverything(void*, void*) {
    uint8_t* c = Cfg();
    if (!c) return;
    bool was = AllUnlocked();
    static const int kIdx[] = {15, 18, 20, 21};
    SyncFromGame();
    for (int idx : kIdx) { U(c, 0x48 + idx * 4) = 1; g_want |= 1u << idx; }
    g_applied = CfgMask();
    SaveWant();
    U(c, 0x38) = 1;
    U(c, 0x3c) = 1;
    U(c, 0x40) = 1;
    SetShowdown(1);
    SaveCfg(c);
    if (!was) CheatSpeech();
    RefreshLabels();
    TFLOG("extras: everything unlocked");
}


// ---------------------------------------------------------------- menu icons
// Menu icons: item+0x28 is the icon id, drawn by 0x4705d7(id, x, y, highlighted). The same id also feeds the
// menu transition animation, which only copes with the game's own ids (0 or an unknown id leaves it running
// forever), so our items carry real ids and the hook simply draws nothing for them. The hook can tell which
// item is being drawn because both item draw routines keep it at [ebp+8] (captured by TfIconStub).
using IconFn = int(__stdcall*)(int, int, int, int);
uint8_t* g_iconTramp = nullptr;

}  // namespace
extern "C" volatile uint32_t g_tfIconItem = 0;  // [ebp+8] of the routine that called 0x4705d7 (set by the stub)
namespace {

int __stdcall MenuIconHookImpl(int id, int x, int y, int hi) {
    auto tramp = reinterpret_cast<IconFn>(g_iconTramp);
    if (id <= 0 || id > 60) return 0;
    uint32_t item = g_tfIconItem;
    auto inMenu = [item](Menu& m) { return item >= uint32_t(uintptr_t(m.item(0))) && item < uint32_t(uintptr_t(m.item(8))); };
    if (item == uint32_t(uintptr_t(g_main.item(3))) || inMenu(g_extras) || inMenu(g_cheats) || inMenu(g_qol)) return 0;  // our items: no icon
    return tramp(id, x, y, hi);
}

int g_cur = 0;  // cheat being browsed

void RefreshCheatLabels() {
    char t[0x20];
    bool on = (g_want >> g_cur) & 1;
    snprintf(t, sizeof t, "%s  %s", kCheatLabels[g_cur], on ? "ON" : "OFF");
    SetText(g_cheats.item(0), t);
    SetText(g_cheats.item(1), g_want ? "SWITCH ALL CHEATS OFF" : "NO CHEATS ON");
}
void Browse(int dir) {
    do g_cur = (g_cur + dir + kCheats) % kCheats; while (!Browsable(g_cur));
    RefreshCheatLabels();
}
void __stdcall CheatPrev(void*, void*) { Browse(-1); }
void __stdcall CheatToggle(void*, void*);
}  // namespace
// The menu calls an item's +0x34 handler for both RIGHT and SELECT; the input that triggered it is in the
// caller's (0x46e2f2) frame at [ebp-4]: 3 = right, 4 = select. TfCheatRightStub captures it.
extern "C" volatile int g_tfMenuInput = -1;
extern "C" void __stdcall CheatRightOrSelect(void* m, void* a) {
    if (g_tfMenuInput == 4) CheatToggle(m, a);
    else Browse(+1);
}
extern "C" void TfCheatRightStub();
#ifdef _MSC_VER
extern "C" __declspec(naked) void TfCheatRightStub() {
    __asm {
        mov eax, [ebp - 4]
        mov g_tfMenuInput, eax
        jmp CheatRightOrSelect
    }
}
#else
asm(".globl _TfCheatRightStub\n"
    "_TfCheatRightStub:\n"
    "    movl -4(%ebp), %eax\n"
    "    movl %eax, _g_tfMenuInput\n"
    "    jmp _CheatRightOrSelect@8\n");
#endif
namespace {
void __stdcall CheatToggle(void*, void*) {
    uint8_t* c = Cfg();
    if (!c) return;
    SyncFromGame();
    g_want ^= 1u << g_cur;
    bool on = (g_want >> g_cur) & 1;
    if (on && g_cur == 20) CheatGarageSide();
    if (on && g_cur == 21) { U(c, 0x38) = 1; SetShowdown(1); }
    ApplyWant();
    SaveWant();
    SaveCfg(c);
    if (on) CheatSpeech();
    RefreshCheatLabels();
    TFLOG("extras: cheat %s %s", kCheatNames[g_cur], on ? "on" : "off");
}
void __stdcall CheatsAllOff(void*, void*) {
    SyncFromGame();
    g_want = 0;
    ApplyWant();
    SaveWant();
    if (Cfg()) SaveCfg(Cfg());
    RefreshCheatLabels();
    TFLOG("extras: all cheats off");
}

int RunMenu(Menu& m, int self, void* arg, void (*refresh)()) {
    int& up = Gi(0x52eb10);
    if (up) {
        int r = MenuRun(&m, arg);
        if (r != self) up = 0;
        return r;
    }
    SyncFromGame();
    refresh();
    if (MenuInit(&m) == 1) up = 1;
    return self;
}
int __stdcall CheatsState(void* arg) { return RunMenu(g_cheats, kCheatsState, arg, RefreshCheatLabels); }

int __stdcall ExtrasState(void* arg) { return RunMenu(g_extras, kExtrasState, arg, RefreshLabels); }

// ---------------------------------------------------------------- quality of life
void RefreshQolLabels() {
    SetText(g_qol.item(0), EngineStormFlash() ? "STORM FLASHES  ON" : "STORM FLASHES  OFF");
    SetText(g_qol.item(1), EngineSpinReduce() ? "CANNED SPINS  OFF" : "CANNED SPINS  ON");
}
void __stdcall ToggleStorm(void*, void*) {
    EngineSetStormFlash(!EngineStormFlash());
    RefreshQolLabels();
}
void __stdcall ToggleSpin(void*, void*) {
    EngineSetSpinReduce(!EngineSpinReduce());
    RefreshQolLabels();
}
int __stdcall QolState(void* arg) { return RunMenu(g_qol, kQolState, arg, RefreshQolLabels); }

// Graphics setup (state 0x1e, menu 0x4b6600): the resolution and detail items do nothing useful any more
// (tocafix renders at the display's resolution, and the race setup always uses the highest detail). Resolution
// is hidden (item +0x2c = 0: not drawn, skipped by navigation) and the selection kept off it; detail stays at
// VERY HIGH (cfg+0x328 = 3) and its item becomes our texture filtering switch. The game sets the texts up when
// the frontend starts (0x46646f), so ours are put back on every pass through the screen.
void RefreshFilterLabel() {
    SetText(reinterpret_cast<uint8_t*>(kGraphicsMenu) + kHdr + 1 * kItem, EngineTexFilter() ? "TEXTURE FILTERING  ON" : "TEXTURE FILTERING  OFF");
}
void __stdcall ToggleFilter(void*, void*) {
    EngineSetTexFilter(!EngineTexFilter());
    RefreshFilterLabel();
}
void TidyGraphicsMenu() {
    uint8_t* m = reinterpret_cast<uint8_t*>(kGraphicsMenu);
    U(m + kHdr + 0 * kItem, 0x2c) = 0;
    uint8_t* tf = m + kHdr + 1 * kItem;
    U(tf, 0x2c) = 1;
    U(tf, 0x30) = uint32_t(uintptr_t(&ToggleFilter));
    U(tf, 0x34) = uint32_t(uintptr_t(&ToggleFilter));
    U(tf, 0x38) = 1;
    U(tf, 0x3c) = 1;
    U(tf, 0x40) = uint32_t(uintptr_t(kHelpFilter));
    RefreshFilterLabel();
    int8_t& sel = *reinterpret_cast<int8_t*>(m + 0x29);
    if (sel < 1) sel = 1;
}

// First run with a pad connected: make it player 1's controller. Each player's device is an index into the
// game's input device table (0x60c4b0, 0x88 bytes per entry; type at +0: 1 keyboard layout, 0/2 joystick,
// -1 unused), stored at cfg+0xfc + player*0x84 and saved in TOURCARS.CFG. Steering sensitivity is at
// cfg+0x100 + player*0x84 (1 low, 2 medium, 3 high, tocafix 4 PAD): PAD suits an analogue stick. Done once
// ([input] pad_assigned=2; 1 = assigned at LOW by an earlier tocafix).
bool IsPadDevice(int dev) {
    if (dev < 0 || dev >= 0x12) return false;
    int type = *reinterpret_cast<int*>(0x60c4b0 + dev * 0x88);
    return type == 0 || type == 2;
}
void AssignPadOnce() {
    std::wstring ini = tf::IniPath();
    int done = GetPrivateProfileIntW(L"input", L"pad_assigned", 0, ini.c_str());
    if (done >= 2) return;
    uint8_t* c = Cfg();
    if (done == 1) {
        // Earlier tocafix set the pad to LOW: move it to the new PAD setting once.
        if (IsPadDevice(int(U(c, 0xfc))) && U(c, 0x100) == 1) { U(c, 0x100) = 4; SaveCfg(c); TFLOG("input: player 1 sensitivity LOW -> PAD"); }
        WritePrivateProfileStringW(L"input", L"pad_assigned", L"2", ini.c_str());
        return;
    }
    if (!InputPadConnected()) return;  // try again next launch
    int pad = -1;
    for (int i = 0; i < 0x12; ++i) {
        int type = *reinterpret_cast<int*>(0x60c4b0 + i * 0x88);
        if (type == 0 || type == 2) { pad = i; break; }
    }
    if (pad < 0) { TFLOG("input: pad connected but the game lists no joystick"); return; }
    int cur = int(U(c, 0xfc));
    int curType = cur >= 0 && cur < 0x12 ? *reinterpret_cast<int*>(0x60c4b0 + cur * 0x88) : -1;
    if (curType != 0 && curType != 2) {
        U(c, 0xfc) = uint32_t(pad);
        TFLOG("input: player 1 controller set to the pad (device %d, was %d)", pad, cur);
    } else {
        TFLOG("input: player 1 already uses a joystick (device %d)", cur);
    }
    U(c, 0x100) = 4;  // sensitivity PAD (tocafix: 75% of LOW)
    SaveCfg(c);
    TFLOG("input: player 1 sensitivity set to PAD");
    WritePrivateProfileStringW(L"input", L"pad_assigned", L"2", ini.c_str());
}

void* __stdcall StateHandler(int id) {
    static bool padChecked = false;
    if (!padChecked && Cfg() && *reinterpret_cast<int*>(0x60d050) > 0) {
        padChecked = true;
        AssignPadOnce();
    }
    // Which cheats the game allows depends on the game mode (cfg+4: 0x476da8 blocks most in championships), and
    // TOURCARS.CFG is saved with every cheat flag cleared. The game itself only re-applies cheats when a
    // championship is picked (0x468653), so on loading and whenever the mode changes (single race, time trial,
    // championship...), put back the saved selection for that mode.
    static int lastMode = -1;
    if (padChecked && g_wantKnown) {
        int mode = int(U(Cfg(), 4));
        if (mode != lastMode) {
            lastMode = mode;
            ResetCheats();
            TFLOG("extras: mode %d, cheats applied (0x%06lx)", mode, (unsigned long)g_applied);
        }
    }
    static int last = -1, logged = 0;
    if (id != last && logged < 400) {
        ++logged;
        TFLOG("frontend: state 0x%x (handler %p)", id, id == kExtrasState || id == kCheatsState || id == kQolState ? nullptr : *reinterpret_cast<void**>(0x4b7934 + id * 8));
        last = id;
    }
    if (id == kGraphicsState) TidyGraphicsMenu();
    if (uint8_t* c = Cfg()) U(c, 0x328) = 3;  // detail: always VERY HIGH (the option is hidden)
    if (id == kExtrasState) return reinterpret_cast<void*>(&ExtrasState);
    if (id == kQolState) return reinterpret_cast<void*>(&QolState);
    if (id == kCheatsState) return reinterpret_cast<void*>(&CheatsState);
    return *reinterpret_cast<void**>(0x4b7934 + id * 8);
}

void BuildMenus() {
    // Main menu: START RACE, GAME OPTIONS, HIGH SCORES, EXTRAS, QUIT.
    const uint8_t* orig = reinterpret_cast<const uint8_t*>(kMainMenu);
    memcpy(g_main.b, orig, kHdr + 3 * kItem);
    memcpy(g_main.item(4), orig + kHdr + 3 * kItem, kItem);  // QUIT moves down one
    uint8_t* ex = g_main.item(3);
    memcpy(ex, orig + kHdr + 2 * kItem, kItem);  // template: HIGH SCORES (plain "go to state" item)
    SetText(ex, "EXTRAS");
    U(ex, 0x28) = kExtrasIcon;
    U(ex, 0x24) = kExtrasState;
    U(ex, 0x40) = uint32_t(uintptr_t(kHelpExtras));
    g_main.b[0x28] = 5;

    // Extras screen.
    memcpy(g_extras.b, orig, kHdr);
    memset(g_extras.b, 0, 0x20);
    strcpy(reinterpret_cast<char*>(g_extras.b), "EXTRAS");
    U(g_extras.b, 0x20) = kExtrasState;
    U(g_extras.b, 0x24) = 2;
    g_extras.b[0x28] = 4;
    g_extras.b[0x29] = 0;

    uint8_t* u = g_extras.item(0);
    memcpy(u, orig + kHdr, kItem);
    U(u, 0x20) = 1;
    U(u, 0x24) = kExtrasState;
    U(u, 0x28) = kSubIcon;
    U(u, 0x30) = uint32_t(uintptr_t(&UnlockEverything));
    U(u, 0x34) = uint32_t(uintptr_t(&UnlockEverything));
    U(u, 0x38) = 0;
    U(u, 0x3c) = 0;
    U(u, 0x40) = uint32_t(uintptr_t(kHelpUnlock));

    uint8_t* ch = g_extras.item(1);
    memcpy(ch, orig + kHdr, kItem);
    SetText(ch, "CHEATS");
    U(ch, 0x20) = 1;
    U(ch, 0x24) = kCheatsState;
    U(ch, 0x28) = kSubIcon;
    U(ch, 0x40) = uint32_t(uintptr_t(kHelpCheats));

    uint8_t* ql = g_extras.item(2);
    memcpy(ql, orig + kHdr, kItem);
    SetText(ql, "QUALITY OF LIFE");
    U(ql, 0x20) = 1;
    U(ql, 0x24) = kQolState;
    U(ql, 0x28) = kSubIcon;
    U(ql, 0x40) = uint32_t(uintptr_t(kHelpQol));

    uint8_t* back = g_extras.item(3);
    memcpy(back, orig + kHdr, kItem);
    SetText(back, "BACK");
    U(back, 0x20) = 1;
    U(back, 0x24) = 2;
    U(back, 0x28) = 0x10;  // the game's BACK id: also gives the backwards transition
    U(back, 0x40) = uint32_t(uintptr_t(kHelpBack));
    RefreshLabels();

    // Cheats screen: [< cheat  ON/OFF >] [ALL CHEATS OFF] [BACK]
    memcpy(g_cheats.b, g_extras.b, kHdr);
    memset(g_cheats.b, 0, 0x20);
    strcpy(reinterpret_cast<char*>(g_cheats.b), "CHEATS");
    U(g_cheats.b, 0x20) = kCheatsState;
    U(g_cheats.b, 0x24) = kExtrasState;
    g_cheats.b[0x28] = 3;
    g_cheats.b[0x29] = 0;
    auto opt = [](uint8_t* it, void* left, void* right, const char* help) {
        memcpy(it, reinterpret_cast<const uint8_t*>(kMainMenu) + kHdr, kItem);
        U(it, 0x20) = 1;
        U(it, 0x24) = kCheatsState;
        U(it, 0x28) = kSubIcon;
        U(it, 0x30) = uint32_t(uintptr_t(left));
        U(it, 0x34) = uint32_t(uintptr_t(right));
        U(it, 0x38) = left != right ? 1 : 0;
        U(it, 0x3c) = left != right ? 1 : 0;
        U(it, 0x40) = uint32_t(uintptr_t(help));
    };
    opt(g_cheats.item(0), reinterpret_cast<void*>(&CheatPrev), reinterpret_cast<void*>(&TfCheatRightStub), kHelpBrowse);
    opt(g_cheats.item(1), reinterpret_cast<void*>(&CheatsAllOff), reinterpret_cast<void*>(&CheatsAllOff), kHelpAllOff);
    uint8_t* cb = g_cheats.item(2);
    memcpy(cb, back, kItem);
    U(cb, 0x24) = kExtrasState;
    U(cb, 0x40) = uint32_t(uintptr_t(kHelpBackExtras));
    g_cur = 0;
    RefreshCheatLabels();

    // Quality of life screen: [STORM FLASHES ON/OFF] [CANNED SPINS ON/OFF] [BACK]
    memcpy(g_qol.b, g_cheats.b, kHdr);
    memset(g_qol.b, 0, 0x20);
    strcpy(reinterpret_cast<char*>(g_qol.b), "QUALITY OF LIFE");
    U(g_qol.b, 0x20) = kQolState;
    U(g_qol.b, 0x24) = kExtrasState;
    g_qol.b[0x28] = 3;
    g_qol.b[0x29] = 0;
    uint8_t* st = g_qol.item(0);
    opt(st, reinterpret_cast<void*>(&ToggleStorm), reinterpret_cast<void*>(&ToggleStorm), kHelpStorm);
    U(st, 0x24) = kQolState;
    U(st, 0x38) = 1;  // left/right switch it too
    U(st, 0x3c) = 1;
    uint8_t* sp = g_qol.item(1);
    opt(sp, reinterpret_cast<void*>(&ToggleSpin), reinterpret_cast<void*>(&ToggleSpin), kHelpSpin);
    U(sp, 0x24) = kQolState;
    U(sp, 0x38) = 1;
    U(sp, 0x3c) = 1;
    uint8_t* qb = g_qol.item(2);
    memcpy(qb, cb, kItem);
    RefreshQolLabels();
}

// Every reference to the main-menu struct (all in 0x468946 init / 0x468a01 handler); the 32-bit address is
// at +1 in each instruction.
const uintptr_t kRefs[] = {0x468954, 0x46896c, 0x468984, 0x46899c, 0x4689b4, 0x4689cb,
                           0x4689da, 0x4689e9, 0x4689f8, 0x468a19, 0x468a3b};

}  // namespace

extern "C" int __stdcall MenuIconHook(int id, int x, int y, int hi) { return MenuIconHookImpl(id, x, y, hi); }
extern "C" void TfIconStub();
#ifdef _MSC_VER
extern "C" __declspec(naked) void TfIconStub() {
    __asm {
        mov eax, [ebp + 8]
        mov g_tfIconItem, eax
        jmp MenuIconHook
    }
}
#else
asm(".globl _TfIconStub\n"
    "_TfIconStub:\n"
    "    movl 8(%ebp), %eax\n"
    "    movl %eax, _g_tfIconItem\n"
    "    jmp _MenuIconHook@16\n");
#endif


// ---------------------------------------------------------------- PAD steering sensitivity
// Sensitivity (cfg+0x100 + player*0x84) is 1 LOW, 2 MEDIUM, 3 HIGH; tocafix adds 4 PAD, 75% of LOW, for
// analogue sticks. 0x418bb0 (race setup) turns it into each player's steering rates (0x4c2148, 0x4c2120 and
// 0x4c2100 rise with sensitivity; 0x4c2170 and 0x4c2198 = 1/0x1b333 are the same for all); the options screen
// labels it in 0x472c22 (whose default case resets anything else to MEDIUM) and steps it in 0x473427 (left) /
// 0x47355c (right). The player being set up is the byte at 0x4b8e31; the sensitivity item is at 0x4b903c.
namespace {
constexpr int kPadSens = 4;
const char* const kPadText[6] = {"PAD", "PAD", "PAD", "PAD", "PAD", nullptr};  // one per language
using SetupFn = void(__cdecl*)();
using DeviceStepFn = void(__stdcall*)(void*, int, int);
using SensLabelFn = void(__stdcall*)(void*, int);

bool IsJoystick(int dev) {
    if (dev < 0 || dev >= 0x12) return false;
    int type = *reinterpret_cast<int*>(0x60c4b0 + dev * 0x88);
    return type == 0 || type == 2;
}

void __cdecl SteerSetup() {
    // The game divides by a per-setting value it only sets for 1-3, so set PAD players up as LOW first.
    // Local races read each player's setting from the config; network races from the link's player table
    // (count at 0x52c5d4, setting at 0x52c5f4 + player*0x28, as 0x463d37/0x463d67 read them).
    uint8_t* c = Cfg();
    if (!c) { reinterpret_cast<SetupFn>(0x418bb0)(); return; }
    bool net = U(c, 4) == 3;
    int n = std::min(net ? *reinterpret_cast<int*>(0x52c5d4) : int(U(c, 0xac)), 8);
    auto sens = [&](int i) -> uint32_t& {
        return net ? *reinterpret_cast<uint32_t*>(0x52c5f4 + i * 0x28) : U(c, 0x100 + i * 0x84);
    };
    bool pad[8] = {};
    for (int i = 0; i < n; ++i)
        if (sens(i) == uint32_t(kPadSens)) { pad[i] = true; sens(i) = 1; }
    reinterpret_cast<SetupFn>(0x418bb0)();
    for (int i = 0; i < n; ++i) {
        if (!pad[i]) continue;
        sens(i) = uint32_t(kPadSens);
        *reinterpret_cast<int*>(0x4c2148 + i * 4) = 0x0e66;   // LOW 0x1333
        *reinterpret_cast<int*>(0x4c2120 + i * 4) = 0xc000;   // LOW 0x10000
        *reinterpret_cast<int*>(0x4c2100 + i * 4) = 0x2666;   // LOW 0x3333
        *reinterpret_cast<int*>(0x4c2170 + i * 4) = 0xb333;
        *reinterpret_cast<int*>(0x4c2198 + i * 4) = int(0x100000000LL / 0x1b333);
    }
}

// Changing the controller on the options screen: a joystick gets PAD, and PAD on anything else goes back to
// the game's default (MEDIUM). Then relabel the sensitivity item.
void __stdcall DeviceStep(void* cfg, int dir, int arg) {
    reinterpret_cast<DeviceStepFn>(0x4732ca)(cfg, dir, arg);
    uint8_t* c = Cfg();
    if (!c) return;
    int p = *reinterpret_cast<signed char*>(0x4b8e31);
    if (p < 0 || p > 3) return;
    int dev = int(U(c, 0xfc + p * 0x84));
    uint32_t& sens = U(c, 0x100 + p * 0x84);
    uint32_t want = IsJoystick(dev) ? uint32_t(kPadSens) : sens == uint32_t(kPadSens) ? 2u : sens;
    if (want == sens) return;
    sens = want;
    reinterpret_cast<SensLabelFn>(0x472c22)(reinterpret_cast<void*>(0x4b903c), dev);
}

uint8_t* Stub(size_t n) { return static_cast<uint8_t*>(VirtualAlloc(nullptr, n, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)); }
void Rel(uint8_t*& t, uintptr_t to) { int32_t r = int32_t(to - (uintptr_t(t) + 4)); memcpy(t, &r, 4); t += 4; }
bool JmpTo(uintptr_t at, const void* to, size_t len) {
    uint8_t b[16];
    memset(b, 0x90, sizeof b);
    b[0] = 0xE9;
    int32_t r = int32_t(uintptr_t(to) - (at + 5));
    memcpy(b + 1, &r, 4);
    return PatchBytes(at, b, len);
}
bool CallTo(uintptr_t at, const void* to) {
    uint8_t b[5] = {0xE8};
    int32_t r = int32_t(uintptr_t(to) - (at + 5));
    memcpy(b + 1, &r, 4);
    return PatchBytes(at, b, 5);
}

// Step stub for the sensitivity switch: [ebp-0x14] = current value, result to [ebp-0xc], then back to `back`.
uint8_t* StepStub(bool up, uintptr_t back) {
    uint8_t* s = Stub(64);
    if (!s) return nullptr;
    uint8_t* t = s;
    const uint8_t wrap = up ? 1 : uint8_t(kPadSens);
    uint8_t code[] = {0x8B, 0x45, 0xEC,              // mov eax, [ebp-0x14]
                      uint8_t(up ? 0x40 : 0x48),     // inc/dec eax
                      0x83, 0xF8, 0x01, 0x7C, 0x05,  // cmp eax, 1; jl wrap
                      0x83, 0xF8, uint8_t(kPadSens), 0x7E, 0x05,  // cmp eax, 4; jle ok
                      0xB8, wrap, 0, 0, 0,           // wrap: mov eax, wrap
                      0x89, 0x45, 0xF4,              // ok: mov [ebp-0xc], eax
                      0xE9};
    // the "jl wrap" target is the mov eax, so it skips the second compare (5 bytes)
    memcpy(t, code, sizeof code); t += sizeof code;
    Rel(t, back);
    return s;
}
}  // namespace

void PadSensInstall() {
    bool ok = !memcmp(reinterpret_cast<void*>(0x472c8c), "\x0f\xbe\x0d\x31\x8e\x4b\x00", 7) &&
              !memcmp(reinterpret_cast<void*>(0x473454), "\x83\x7d\xec\x01\x74", 5) &&
              !memcmp(reinterpret_cast<void*>(0x473589), "\x83\x7d\xec\x01\x74", 5) &&
              !memcmp(reinterpret_cast<void*>(0x44f23d), "\xe8\x6e\x99\xfc\xff", 5) &&
              *reinterpret_cast<uint8_t*>(0x473672) == 0xE8 && *reinterpret_cast<uint8_t*>(0x4736c5) == 0xE8;
    if (!ok) { TFLOG("input: unexpected code, PAD sensitivity unavailable"); return; }
    // Label: value 4 -> "PAD"; anything else falls through to the game's default case.
    uint8_t* lab = Stub(64);
    uint8_t* t = lab;
    const uint8_t l1[] = {0x83, 0x7D, 0xF4, uint8_t(kPadSens), 0x75, 0x12, 0x68};  // cmp [ebp-0xc],4; jne other; push
    memcpy(t, l1, sizeof l1); t += sizeof l1;
    uint32_t txt = uint32_t(uintptr_t(kPadText)); memcpy(t, &txt, 4); t += 4;
    *t++ = 0xE8; Rel(t, 0x46550f);                       // call localised text
    *t++ = 0x89; *t++ = 0x45; *t++ = 0xFC;               // mov [ebp-4], eax
    *t++ = 0xE9; Rel(t, 0x472cb9);
    memcpy(t, "\x0f\xbe\x0d\x31\x8e\x4b\x00", 7); t += 7;  // other: the game's default case
    *t++ = 0xE9; Rel(t, 0x472c93);
    uint8_t* left = StepStub(false, 0x473481);
    uint8_t* right = StepStub(true, 0x4735b6);
    ok = lab && left && right && JmpTo(0x472c8c, lab, 7) && JmpTo(0x473454, left, 5) && JmpTo(0x473589, right, 5) &&
         CallTo(0x44f23d, reinterpret_cast<const void*>(&SteerSetup)) &&
         CallTo(0x473672, reinterpret_cast<const void*>(&DeviceStep)) && CallTo(0x4736c5, reinterpret_cast<const void*>(&DeviceStep));
    TFLOG("input: PAD steering sensitivity %s", ok ? "added" : "FAILED");
}

void ExtrasInstall() {
    BuildMenus();
    PadSensInstall();
    uintptr_t base = uintptr_t(g_main.b);
    for (uintptr_t at : kRefs) {
        uint32_t old = *reinterpret_cast<uint32_t*>(at + 1);
        uint32_t rel = old - uint32_t(kMainMenu);
        if (rel >= uint32_t(kHdr + 3 * kItem)) rel += kItem;  // QUIT item and its help pointer moved down
        uint32_t nv = uint32_t(base + rel);
        PatchBytes(at + 1, &nv, 4);
    }
    PatchJump(0x46a890, reinterpret_cast<const void*>(&StateHandler));
    {
        wchar_t v[32] = {};
        GetPrivateProfileStringW(L"cheats", L"enabled", L"", v, 32, tf::IniPath().c_str());
        if (v[0]) { g_want = wcstoul(v, nullptr, 0); g_wantKnown = true; }
    }
    PatchJump(0x468653, reinterpret_cast<const void*>(&ResetCheats));
    {
        // 0x4705d7: push ebp / mov ebp,esp / sub esp,0x30
        static const uint8_t pro[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x30};
        if (!memcmp(reinterpret_cast<void*>(0x4705d7), pro, 6)) {
            g_iconTramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
            memcpy(g_iconTramp, pro, 6);
            g_iconTramp[6] = 0xE9;
            int32_t rel = int32_t(0x4705d7 + 6 - (uintptr_t(g_iconTramp) + 11));
            memcpy(g_iconTramp + 7, &rel, 4);
            bool ok = PatchJump(0x4705d7, reinterpret_cast<const void*>(&TfIconStub));
            TFLOG("extras: menu icon hook %s", ok ? "ok" : "FAILED");
        }
    }
    TFLOG("extras: main menu relocated to %p, extras state 0x%x", g_main.b, kExtrasState);
}
