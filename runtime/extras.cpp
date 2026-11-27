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
#include <string>
#include "../common/shared.h"
#include "log.h"
#include "patch.h"
#include "input.h"

namespace {

constexpr int kExtrasState = 0x40;
constexpr int kCheatsState = 0x41;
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
Menu g_main, g_extras, g_cheats;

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
// Browsable in the Cheats screen: everything except CMDISCO (the game never allows it) and CMLOCK (an action).
bool Browsable(int i) { return i != 12 && i != 14; }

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
bool AllUnlocked() {
    uint8_t* c = Cfg();
    return c && CheatFlag(15) && CheatFlag(18) && U(c, 0x38) && U(c, 0x3c) && U(c, 0x40);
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
    if (item == uint32_t(uintptr_t(g_main.item(3))) || inMenu(g_extras) || inMenu(g_cheats)) return 0;  // our items: no icon
    return tramp(id, x, y, hi);
}

int g_cur = 0;  // cheat being browsed

void RefreshCheatLabels() {
    char t[0x20];
    bool on = (g_want >> g_cur) & 1;
    snprintf(t, sizeof t, "%s  %s", kCheatLabels[g_cur], on ? "ON" : "OFF");
    SetText(g_cheats.item(0), t);
    SetText(g_cheats.item(1), g_want ? "ALL CHEATS OFF" : "NO CHEATS ON");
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

// First run with a pad connected: make it player 1's controller. Each player's device is an index into the
// game's input device table (0x60c4b0, 0x88 bytes per entry; type at +0: 1 keyboard layout, 0/2 joystick,
// -1 unused), stored at cfg+0xfc + player*0x84 and saved in TOURCARS.CFG. Done once ([input] pad_assigned).
void AssignPadOnce() {
    std::wstring ini = tf::IniPath();
    if (GetPrivateProfileIntW(L"input", L"pad_assigned", 0, ini.c_str())) return;
    if (!InputPadConnected()) return;  // try again next launch
    uint8_t* c = Cfg();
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
        SaveCfg(c);
        TFLOG("input: player 1 controller set to the pad (device %d, was %d)", pad, cur);
    } else {
        TFLOG("input: player 1 already uses a joystick (device %d)", cur);
    }
    WritePrivateProfileStringW(L"input", L"pad_assigned", L"1", ini.c_str());
}

void* __stdcall StateHandler(int id) {
    static bool padChecked = false;
    if (!padChecked && Cfg() && *reinterpret_cast<int*>(0x60d050) > 0) {
        padChecked = true;
        AssignPadOnce();
    }
    static int last = -1, logged = 0;
    if (id != last && logged < 400) {
        ++logged;
        TFLOG("frontend: state 0x%x (handler %p)", id, id == kExtrasState || id == kCheatsState ? nullptr : *reinterpret_cast<void**>(0x4b7934 + id * 8));
        last = id;
    }
    if (id == kExtrasState) return reinterpret_cast<void*>(&ExtrasState);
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
    g_extras.b[0x28] = 3;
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

    uint8_t* back = g_extras.item(2);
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

void ExtrasInstall() {
    BuildMenus();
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
