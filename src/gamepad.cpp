// Gamepad play (see gamepad.h).
//
// Key names are the ones wInputKBM.dll accepts in szOptions.ini [Controls] (ACTION_1..3): single
// letters and digits, the named keys below, and LEFT_MOUSE / RIGHT_MOUSE / MIDDLE_MOUSE.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "gamepad.h"

#include <windows.h>
#include <xinput.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include "aim.h"
#include "config.h"

namespace gamepad {
namespace {

const uintptr_t kGameMode = 0x4dbc0c;  // 1 loading, 2 playing, 3 menu
const uintptr_t kGetCamera = 0x40cac0;

typedef DWORD(WINAPI* GetStateFn)(DWORD, XINPUT_STATE*);
GetStateFn g_getState = nullptr;
bool g_loaded = false;
int g_pad = -1;  // controller in use
DWORD g_lastScan = 0;
bool g_connected = false;

bool g_keys[256];
float g_rateX = 0, g_rateY = 0;  // look, in the game's turn steps per second
float g_carryX = 0, g_carryY = 0;
long g_totalX = 0, g_totalY = 0;  // injected so far (test log)
LARGE_INTEGER g_freq, g_lastTake;
char g_status[128] = "No controller found";

// aim assist (LT held)
const void* g_lock = nullptr;  // full assist: the locked target
aim::Target g_aimTarget;
bool g_aimHave = false, g_aimLocked = false;

// the game's own mouse settings (szOptions.ini [Settings])
float g_mouseSens = 0.3f;
bool g_mouseInvert = false;
// wInputKBM turns each frame's mouse movement into whole steps, trunc(counts * Mouse Sensitivity)
// (the sensitivity is the exe's float at 0x4dbc78), and the game turns a fixed angle per step
// (measured with SZM_TEST_PAD: 180 steps turned the Slave 46 degrees). The controller plans in
// steps and picks counts that truncate to exactly that many.
const float kRadPerStep = 46.0f / 180.0f * 3.14159265f / 180.0f;
const uintptr_t kMouseSensitivity = 0x4dbc78;

float GameSensitivity() {
    float s = ExeKnown() ? *(const float*)kMouseSensitivity : g_mouseSens;
    return (s > 0.01f && s < 100.0f) ? s : g_mouseSens;
}

// Mouse counts that the game turns into `steps` (or as close as it gets); returns the steps.
long CountsFor(long steps, float sens, long* counts) {
    long n = labs(steps);
    if (!n) { *counts = 0; return 0; }
    long c = std::max(1L, (long)ceilf(n / sens) - 1);
    while ((long)((float)c * sens) < n) ++c;  // same float math as the game (fild, fmul, ftol)
    long got = (long)((float)c * sens);
    *counts = steps < 0 ? -c : c;
    return steps < 0 ? -got : got;
}

// ---------------------------------------------------------------------------
// Bindings
// ---------------------------------------------------------------------------

struct KeyName { const char* name; int vk; };
const KeyName kKeyNames[] = {
    {"LEFT_MOUSE", VK_LBUTTON}, {"RIGHT_MOUSE", VK_RBUTTON}, {"MIDDLE_MOUSE", VK_MBUTTON},
    {"BACKSPACE", 8}, {"TAB", 9}, {"RETURN", 13}, {"SHIFT", 16}, {"CONTROL", 17}, {"SPACE", 32},
    {"PAGEUP", 33}, {"PAGEDOWN", 34}, {"END", 35}, {"HOME", 36}, {"LEFT", 37}, {"UP", 38}, {"RIGHT", 39},
    {"DOWN", 40}, {"INSERT", 45}, {"DELETE", 46}, {"KPAD_0", 96}, {"KPAD_1", 97}, {"KPAD_2", 98},
    {"KPAD_3", 99}, {"KPAD_4", 100}, {"KPAD_5", 101}, {"KPAD_6", 102}, {"KPAD_7", 103}, {"KPAD_8", 104},
    {"KPAD_9", 105}, {"KPAD_MULTIPLY", 106}, {"KPAD_ADD", 107}, {"KPAD_SUBTRACT", 109}, {"KPAD_DOT", 110},
    {"KPAD_DIVIDE", 111}, {"F1", 112}, {"F2", 113}, {"F3", 114}, {"F4", 115}, {"F5", 116}, {"F6", 117},
    {"F7", 118}, {"F8", 119}, {"F9", 120}, {"F10", 121}, {"F11", 122}, {"F12", 123}, {"COMMA", 188},
    {"PERIOD", 190}, {"SEMICOLON", 186}, {"QUOTE", 222}, {"LEFT_BRACKET", 219}, {"RIGHT_BRACKET", 221},
    {"HYPHEN", 189}, {"EQUAL", 187}, {"BACKSLASH", 220}, {"TILDE", 192}, {"SLASH", 191},
};

int KeyFromName(const char* s) {
    if (!s[0]) return 0;
    if (!s[1] && isalnum((unsigned char)s[0])) return toupper((unsigned char)s[0]);
    for (const KeyName& k : kKeyNames)
        if (_stricmp(s, k.name) == 0) return k.vk;
    return 0;  // NONE, joystick inputs, unknown
}

// Controller inputs that can trigger an action.
enum Src { LUp, LDown, LLeft, LRight, RT, LT, BtnA, BtnB, BtnX, BtnY, LB, RB, LS, RS, DUp, DDown, DLeft, DRight,
           SrcNone, SrcCount };
// The buttons an action can be mapped to (the left stick always moves): ini name, label in the menu.
struct SrcName { Src src; const char* ini; const char* label; };
const SrcName kSrcNames[] = {
    {SrcNone, "NONE", "(none)"},    {RT, "RT", "RT"},   {LT, "LT", "LT"},     {BtnA, "A", "A"},
    {BtnB, "B", "B"},               {BtnX, "X", "X"},   {BtnY, "Y", "Y"},     {LB, "LB", "LB"},
    {RB, "RB", "RB"},               {LS, "LS", "Left stick click"},           {RS, "RS", "Right stick click"},
    {DUp, "DPAD_UP", "D-pad up"},   {DDown, "DPAD_DOWN", "D-pad down"},       {DLeft, "DPAD_LEFT", "D-pad left"},
    {DRight, "DPAD_RIGHT", "D-pad right"},
};
const int kSrcNameCount = sizeof kSrcNames / sizeof kSrcNames[0];

struct Binding { const char* action; Src src; int vk; const char* label; };
// The first four (left stick) are fixed; the rest can be mapped to any button ([Gamepad] Button_<ACTION>).
// AIM_ASSIST is ours: it presses no key.
Binding g_play[] = {
    {"FORWARD", LUp, 'W', nullptr},          {"BACKWARD", LDown, 'S', nullptr},
    {"STRAFE_LEFT", LLeft, 'A', nullptr},    {"STRAFE_RIGHT", LRight, 'D', nullptr},
    {"FIRE1", RT, VK_LBUTTON, "Fire"},       {"FIRE2", RB, VK_RBUTTON, "Second fire"},
    {"AIM_ASSIST", LT, 0, "Aim assist (hold)"},
    {"JUMP", BtnA, 'E', "Jump"},             {"STOMP", BtnB, 'F', "Stomp"},
    {"PICKUP", BtnX, VK_CONTROL, "Pick up"}, {"SWITCH_WEAPON", BtnY, 'C', "Switch weapon"},
    {"ROAR", LB, 'Q', "Roar"},               {"SUPER_JUMP", LS, 'R', "Super jump"},
    {"CENTER_LOOK", RS, VK_END, "Center the view"},
    {"TURN_LEFT", DLeft, VK_LEFT, "Turn left"},   {"TURN_RIGHT", DRight, VK_RIGHT, "Turn right"},
    {"LOOK_UP", DUp, VK_UP, "Look up"},           {"LOOK_DOWN", DDown, VK_DOWN, "Look down"},
};
const int kFixed = 4;
const int kPlayCount = sizeof g_play / sizeof g_play[0];
const int kAssist = 6;  // g_play index of AIM_ASSIST
Src g_default[kPlayCount];
bool g_defaultSaved = false;
void SaveDefaults() {
    if (g_defaultSaved) return;
    g_defaultSaved = true;
    for (int i = 0; i < kPlayCount; ++i) g_default[i] = g_play[i].src;
}

void ReadBindings() {
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\szOptions.ini", g_gameDir);
    for (Binding& b : g_play) {
        int vk = 0;
        for (int i = 1; i <= 3 && !vk; ++i) {
            char key[48], val[64];
            snprintf(key, sizeof key, "%s_%d", b.action, i);
            GetPrivateProfileStringA("Controls", key, "", val, sizeof val, path);
            vk = KeyFromName(val);
        }
        if (vk) b.vk = vk;  // otherwise keep the game's default key
    }
    char buf[32];
    GetPrivateProfileStringA("Settings", "Mouse Sensitivity", "0.3", buf, sizeof buf, path);
    g_mouseSens = std::max((float)atof(buf), 0.02f);
    g_mouseInvert = GetPrivateProfileIntA("Settings", "Invert Mouse", 0, path) != 0;
}

// ---------------------------------------------------------------------------
// Controller
// ---------------------------------------------------------------------------

struct Pad {
    WORD buttons = 0;
    float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
};

// tests: SZM_TEST_PAD="from-to:buttons(hex):lx:ly:rx:ry:lt:rt;..." replaces the controller
// for those frames (sticks -1..1, triggers 0..1)
struct TestSeg { int from, to; Pad pad; };
TestSeg g_test[32];
int g_testCount = -1;
int g_frame = 0;

bool TestPad(Pad* out) {
    if (g_testCount < 0) {
        g_testCount = 0;
        char env[1024];
        if (GetEnvironmentVariableA("SZM_TEST_PAD", env, sizeof env)) {
            for (char* t = strtok(env, ";"); t && g_testCount < 32; t = strtok(nullptr, ";")) {
                TestSeg& s = g_test[g_testCount];
                unsigned b = 0;
                if (sscanf(t, "%d-%d:%x:%f:%f:%f:%f:%f:%f", &s.from, &s.to, &b, &s.pad.lx, &s.pad.ly, &s.pad.rx,
                           &s.pad.ry, &s.pad.lt, &s.pad.rt) >= 3) {
                    s.pad.buttons = (WORD)b;
                    ++g_testCount;
                }
            }
            if (g_testCount) Log("gamepad: %d test segment(s)", g_testCount);
        }
    }
    if (!g_testCount) return false;
    *out = Pad();
    for (int i = 0; i < g_testCount; ++i)
        if (g_frame >= g_test[i].from && g_frame <= g_test[i].to) *out = g_test[i].pad;
    return true;
}

// Aim assist while LT is held. Partial: aiming slows down over the target nearest the crosshair
// and is pulled gently towards it. Full: locks onto that target and keeps the crosshair on it; a
// flick of the right stick switches to the next target on that side. Rates are radians per second.
// The view's half angles (radians) in play, from the field of view setting.
void HalfFov(float* h, float* v) {
    float vfov = (g_cfg.fov > 0.0f ? g_cfg.fov : kDefaultVFov) * kPi / 180.0f;
    *v = vfov * 0.5f;
    *h = atanf(tanf(*v) * 4.0f / 3.0f * WideFactor());
}

// The target nearest the crosshair among those on screen (within `maxAngle` of the crosshair).
bool BestOnScreen(float maxAngle, aim::Target* out) {
    float h, v;
    HalfFov(&h, &v);
    aim::Target list[16];
    int n = aim::FindTargets(list, 16, std::min(maxAngle, h));
    for (int i = 0; i < n; ++i)
        if (fabsf(list[i].yaw) < h * 0.95f && fabsf(list[i].pitch) < v * 0.95f) {
            *out = list[i];
            return true;
        }
    return false;
}

// Aim assist while LT is held. Partial: pressing LT snaps towards the enemy nearest the crosshair
// (within 25 degrees); while held, aiming slows down over it and is pulled towards it. Full: locks
// onto the enemy nearest the crosshair anywhere on screen and keeps the crosshair on it; a flick of
// the right stick switches to the next target on that side. Rates are radians per second.
void AimAssist(const Pad& p, float rx, bool held, float dt, float* yaw, float* pitch) {
    static bool wasHeld = false, flicked = false;
    static float heldTime = 0;
    if (!held || g_cfg.padAssist <= 0) {
        g_lock = nullptr;
        wasHeld = false;
        return;
    }
    heldTime = wasHeld ? heldTime + dt : 0.0f;
    const float deg = kPi / 180.0f;
    aim::Target t;
    static int logOn = -1;
    if (logOn < 0) logOn = GetEnvironmentVariableA("SZM_AIM_LOG", nullptr, 0) ? 1 : 0;
    if (logOn && !wasHeld) aim::LogEnemies("LT pressed");
    auto follow = [&](float gain, float maxYaw, float maxPitch) {
        *yaw += std::min(std::max(t.yaw * gain, -maxYaw), maxYaw);
        *pitch += std::min(std::max(t.pitch * gain, -maxPitch), maxPitch);
    };
    if (g_cfg.padAssist >= 2) {
        // a locked target stays locked while briefly hidden (something passing in front)
        static float hidden = 0;
        bool have = g_lock && aim::Track(g_lock, &t);
        hidden = (have && !t.visible) ? hidden + dt : 0.0f;
        if (hidden > 0.6f) have = false;
        if (!wasHeld || !have) {  // acquire: the enemy nearest the crosshair, anywhere on screen
            have = BestOnScreen(kPi, &t);
            g_lock = have ? t.ctrl : nullptr;
        }
        // flick: the nearest other target on that side
        if (have && !flicked && fabsf(p.rx) > 0.85f) {
            float h, v;
            HalfFov(&h, &v);
            aim::Target list[16];
            int n = aim::FindTargets(list, 16, h * 1.5f);
            const aim::Target* best = nullptr;
            for (int i = 0; i < n; ++i)
                if (list[i].ctrl != g_lock && (list[i].yaw - t.yaw) * p.rx > 0 &&
                    (!best || fabsf(list[i].yaw - t.yaw) < fabsf(best->yaw - t.yaw)))
                    best = &list[i];
            if (best) { g_lock = best->ctrl; t = *best; }
            flicked = true;
        }
        if (fabsf(p.rx) < 0.4f) flicked = false;
        if (have) {
            // follow the target; the stick still nudges (for aiming at a part of a big target)
            *yaw *= 0.25f;
            *pitch *= 0.25f;
            follow(10.0f, 6.0f, 4.0f);
            g_aimTarget = t;
            g_aimHave = true;
            g_aimLocked = true;
        }
    } else if (BestOnScreen((heldTime < 0.3f ? 25.0f : 15.0f) * deg, &t)) {
        if (heldTime < 0.3f) {
            follow(9.0f, 5.0f, 3.5f);  // the snap when LT is pressed
        } else {
            // slow down over the target, and pull towards it (more while turning)
            if (t.angle < t.radius * 1.5f + 2.0f * deg) { *yaw *= 0.4f; *pitch *= 0.4f; }
            follow(4.0f * std::min(1.0f, 0.5f + fabsf(rx)), 1.5f, 1.0f);
        }
        g_aimTarget = t;
        g_aimHave = true;
    }
    wasHeld = true;
}

bool ReadPad(Pad* out) {
    if (TestPad(out)) return true;
    if (!g_loaded) {
        g_loaded = true;
        for (const char* name : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"})
            if (HMODULE m = LoadLibraryA(name))
                if ((g_getState = (GetStateFn)GetProcAddress(m, "XInputGetState"))) break;
    }
    if (!g_getState) return false;
    XINPUT_STATE st = {};
    if (g_pad >= 0 && g_getState(g_pad, &st) != ERROR_SUCCESS) {
        Log("gamepad: controller %d disconnected", g_pad);
        g_pad = -1;
    }
    if (g_pad < 0) {  // look for one now and then (polling absent slots is slow on some systems)
        DWORD now = GetTickCount();
        if (now - g_lastScan < 1500) return false;
        g_lastScan = now;
        for (int i = 0; i < 4 && g_pad < 0; ++i)
            if (g_getState(i, &st) == ERROR_SUCCESS) {
                g_pad = i;
                Log("gamepad: controller %d connected", i);
            }
        if (g_pad < 0) return false;
    }
    const XINPUT_GAMEPAD& g = st.Gamepad;
    out->buttons = g.wButtons;
    out->lx = std::max(-1.0f, g.sThumbLX / 32767.0f);
    out->ly = std::max(-1.0f, g.sThumbLY / 32767.0f);
    out->rx = std::max(-1.0f, g.sThumbRX / 32767.0f);
    out->ry = std::max(-1.0f, g.sThumbRY / 32767.0f);
    out->lt = g.bLeftTrigger / 255.0f;
    out->rt = g.bRightTrigger / 255.0f;
    return true;
}

// Radial deadzone, then the response curve: small deflections give fine control.
void Shape(float x, float y, float dead, float curve, float* ox, float* oy) {
    float mag = sqrtf(x * x + y * y);
    if (mag <= dead) { *ox = *oy = 0; return; }
    float n = std::min((mag - dead) / std::max(0.97f - dead, 0.05f), 1.0f);
    float s = powf(n, curve) / mag;
    *ox = x * s;
    *oy = y * s;
}

double Now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / g_freq.QuadPart;
}

}  // namespace

void ReloadBindings() { ReadBindings(); }

void Update(bool focused, bool blocked, bool frontEnd) {
    static bool init = false;
    if (!init) {
        init = true;
        QueryPerformanceFrequency(&g_freq);
        QueryPerformanceCounter(&g_lastTake);
        ReadBindings();
    }
    static double last = Now();
    double now = Now();
    float dt = (float)std::min(now - last, 0.1);
    last = now;
    ++g_frame;

    memset(g_keys, 0, sizeof g_keys);
    g_aimHave = g_aimLocked = false;
    g_rateX = g_rateY = 0;
    Pad p;
    g_connected = g_cfg.padEnabled && ReadPad(&p);
    if (!g_connected) {
        snprintf(g_status, sizeof g_status, g_cfg.padEnabled ? "No controller found (Steam Input set to keyboard?)"
                                                               : "Gamepad play is off");
        return;
    }
    snprintf(g_status, sizeof g_status, "Controller %d connected", g_pad < 0 ? 1 : g_pad + 1);
    int mode = ExeKnown() ? *(const int*)kGameMode : 2;
    if (frontEnd && mode == 2) mode = 3;
    static int lastMode = 0;
    if (mode != lastMode) {
        if (mode == 2) ReadBindings();  // the player may have changed them in the game's menu
        lastMode = mode;
    }
    if (!focused || blocked) return;

    float lx, ly;
    Shape(p.lx, p.ly, g_cfg.padDeadzone, 1.0f, &lx, &ly);
    const WORD b = p.buttons;
    bool src[SrcCount] = {};  // src[SrcNone] stays false
    src[LUp] = ly > 0.4f;
    src[LDown] = ly < -0.4f;
    src[LLeft] = lx < -0.4f;
    src[LRight] = lx > 0.4f;
    src[RT] = p.rt > 0.35f;
    src[LT] = p.lt > 0.35f;
    src[BtnA] = b & XINPUT_GAMEPAD_A;
    src[BtnB] = b & XINPUT_GAMEPAD_B;
    src[BtnX] = b & XINPUT_GAMEPAD_X;
    src[BtnY] = b & XINPUT_GAMEPAD_Y;
    src[LB] = b & XINPUT_GAMEPAD_LEFT_SHOULDER;
    src[RB] = b & XINPUT_GAMEPAD_RIGHT_SHOULDER;
    src[LS] = b & XINPUT_GAMEPAD_LEFT_THUMB;
    src[RS] = b & XINPUT_GAMEPAD_RIGHT_THUMB;
    src[DUp] = b & XINPUT_GAMEPAD_DPAD_UP;
    src[DDown] = b & XINPUT_GAMEPAD_DPAD_DOWN;
    src[DLeft] = b & XINPUT_GAMEPAD_DPAD_LEFT;
    src[DRight] = b & XINPUT_GAMEPAD_DPAD_RIGHT;
    // Start is Esc (the game's menu), unless Back is held: Back + Start opens our settings
    bool start = (b & XINPUT_GAMEPAD_START) && !(b & XINPUT_GAMEPAD_BACK);

    if (mode == 3) {
        // menus: arrows (repeating while held), A = Enter, B / Start = Esc
        static float held[4];
        const int arrows[4] = {VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
        bool dir[4] = {src[LUp] || src[DUp], src[LDown] || src[DDown], src[LLeft] || src[DLeft],
                       src[LRight] || src[DRight]};
        for (int i = 0; i < 4; ++i) {
            held[i] = dir[i] ? held[i] + dt : 0.0f;
            // pressed at once, then a release/press every 0.12 s after 0.4 s
            bool down = dir[i] && (held[i] < 0.4f || fmodf(held[i] - 0.4f, 0.12f) < 0.07f);
            g_keys[arrows[i]] = down;
        }
        g_keys[VK_RETURN] = src[BtnA];
        g_keys[VK_ESCAPE] = src[BtnB] || start;
        return;
    }
    if (mode != 2) return;

    for (const Binding& bd : g_play)
        if (src[bd.src] && bd.vk > 0 && bd.vk < 256) g_keys[bd.vk] = true;
    if (start) g_keys[VK_ESCAPE] = true;

    // look: response curve, then a turn boost while the stick is held all the way sideways
    float rx, ry;
    Shape(p.rx, p.ry, g_cfg.padDeadzone, g_cfg.padCurve, &rx, &ry);
    static float boostTime = 0;
    boostTime = (g_cfg.padBoost && fabsf(rx) > 0.95f) ? boostTime + dt : 0.0f;
    float boost = 1.0f + 0.6f * std::min(std::max((boostTime - 0.2f) / 0.4f, 0.0f), 1.0f);
    float yaw = rx * g_cfg.padLookSpeed * boost * kPi / 180.0f;               // radians per second
    float pitch = ry * g_cfg.padLookSpeed * g_cfg.padVertical * kPi / 180.0f;  // up is positive
    AimAssist(p, rx, src[g_play[kAssist].src], dt, &yaw, &pitch);
    g_rateX = yaw / kRadPerStep;
    // with the game's "Invert Mouse" on, mouse down (+y) looks down; off, it looks up (measured).
    // The pad has its own invert on top.
    bool downLooksDown = g_mouseInvert != (g_cfg.padInvertY != 0);
    g_rateY = (downLooksDown ? -pitch : pitch) / kRadPerStep;

    // tests: SZM_TEST_TELEPORT=<frame>:<x>:<y>:<z> moves the player's Slave there
    static int tpFrame = -1;
    static float tp[3];
    if (tpFrame < 0) {
        char env[96];
        tpFrame = GetEnvironmentVariableA("SZM_TEST_TELEPORT", env, sizeof env) &&
                          sscanf(env, "%d:%f:%f:%f", &tpFrame, &tp[0], &tp[1], &tp[2]) == 4 ? tpFrame : 0;
    }
    if (tpFrame > 0 && g_frame == tpFrame && ExeKnown()) {
        void* ctrl = ((void*(__cdecl*)())0x40dbe0)();  // GetLocalPlayerCtrl
        if (ctrl) ((void(__cdecl*)(void*, float*))0x4044e0)(ctrl, tp);  // SetPosition
        Log("test: teleported to %.0f %.0f %.0f", tp[0], tp[1], tp[2]);
    }
    // tests: log where the camera looks
    if (g_testCount > 0 && g_frame % 30 == 0 && ExeKnown()) {
        const float* c = ((const float*(__cdecl*)())kGetCamera)();
        if (g_aimHave)
            Log("gamepad test f%d rate %.1f %.1f target %p fl %x %s at %.1f %.1f deg (radius %.1f), %.0f away", g_frame, g_rateX, g_rateY,
                g_aimTarget.ctrl, *(const int*)((const char*)g_aimTarget.ctrl + 0x48), *(const char* const*)((const char*)g_aimTarget.ctrl + 0x4c),
                g_aimTarget.yaw * 180.0f / kPi, g_aimTarget.pitch * 180.0f / kPi, g_aimTarget.radius * 180.0f / kPi,
                g_aimTarget.dist);
        Log("gamepad test f%d counts %ld %ld yaw %.1f pitch %.1f pos %.0f %.0f %.0f keys%s%s%s%s%s", g_frame, g_totalX, g_totalY,
            atan2f(c[2], c[10]) * 180.0f / kPi, asinf(std::min(std::max(c[6], -1.0f), 1.0f)) * 180.0f / kPi, c[12],
            c[13], c[14], g_keys['W'] ? " W" : "", g_keys['E'] ? " E" : "", g_keys[VK_LBUTTON] ? " LMB" : "", g_keys[VK_RBUTTON] ? " RMB" : "",
            g_keys[VK_ESCAPE] ? " Esc" : "");
    }
}

bool Connected() { return g_connected; }
bool KeyHeld(int vk) { return vk >= 0 && vk < 256 && g_keys[vk]; }
bool MouseButton(int i) {
    static const int vk[3] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};
    return i >= 0 && i < 3 && g_keys[vk[i]];
}

void TakeMouse(long* dx, long* dy) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    float dt = g_freq.QuadPart ? (float)std::min(double(t.QuadPart - g_lastTake.QuadPart) / g_freq.QuadPart, 0.1) : 0.0f;
    g_lastTake = t;
    if (g_rateX == 0 && g_rateY == 0) {
        g_carryX = g_carryY = 0;
        *dx = *dy = 0;
        return;
    }
    g_carryX += g_rateX * dt;
    g_carryY += g_rateY * dt;
    float sens = GameSensitivity();
    g_carryX -= CountsFor((long)g_carryX, sens, dx);
    g_carryY -= CountsFor((long)g_carryY, sens, dy);
    g_totalX += *dx;
    g_totalY += *dy;
}

const char* Status() { return g_status; }

bool AimMarker(float* sx, float* sy, float* size, bool* locked) {
    if (!g_aimHave) return false;
    *sx = g_aimTarget.sx;
    *sy = g_aimTarget.sy;
    *size = tanf(g_aimTarget.radius);
    *locked = g_aimLocked;
    return true;
}

// --- button mapping ---
int MapCount() { return kPlayCount - kFixed; }
const char* MapLabel(int i) { return g_play[kFixed + i].label; }
int MapSource(int i) {
    for (int k = 0; k < kSrcNameCount; ++k)
        if (kSrcNames[k].src == g_play[kFixed + i].src) return k;
    return 0;
}
void SetMapSource(int i, int k) {
    if (i < 0 || i >= MapCount() || k < 0 || k >= kSrcNameCount) return;
    Src to = kSrcNames[k].src, from = g_play[kFixed + i].src;
    // a button does one thing: the action that had it takes this action's old button
    if (to != SrcNone)
        for (int j = kFixed; j < kPlayCount; ++j)
            if (j != kFixed + i && g_play[j].src == to) g_play[j].src = from;
    g_play[kFixed + i].src = to;
}
int SourceCount() { return kSrcNameCount; }
const char* SourceLabel(int k) { return k >= 0 && k < kSrcNameCount ? kSrcNames[k].label : ""; }
const char* AssistButton() { return kSrcNames[MapSource(kAssist - kFixed)].label; }
void ResetMap() {
    SaveDefaults();
    for (int i = 0; i < kPlayCount; ++i) g_play[i].src = g_default[i];
}
void LoadMap(const char* ini) {
    SaveDefaults();
    ResetMap();
    for (int i = kFixed; i < kPlayCount; ++i) {
        char key[48], val[32];
        snprintf(key, sizeof key, "Button_%s", g_play[i].action);
        GetPrivateProfileStringA("Gamepad", key, "", val, sizeof val, ini);
        for (const SrcName& n : kSrcNames)
            if (val[0] && _stricmp(val, n.ini) == 0) g_play[i].src = n.src;
    }
}
void SaveMap(const char* ini) {
    SaveDefaults();
    for (int i = kFixed; i < kPlayCount; ++i) {
        char key[48];
        snprintf(key, sizeof key, "Button_%s", g_play[i].action);
        const char* name = "NONE";
        for (const SrcName& n : kSrcNames)
            if (n.src == g_play[i].src) name = n.ini;
        // only what differs from the defaults is written
        WritePrivateProfileStringA("Gamepad", key, g_play[i].src == g_default[i] ? nullptr : name, ini);
    }
}

}  // namespace gamepad

