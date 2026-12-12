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
enum Src { LUp, LDown, LLeft, LRight, RT, LT, BtnA, BtnB, BtnX, BtnY, LB, RB, LS, RS, DUp, DDown, DLeft, DRight, SrcCount };

struct Binding { const char* action; Src src; int vk; };
Binding g_play[] = {
    {"FORWARD", LUp, 'W'},          {"BACKWARD", LDown, 'S'},     {"STRAFE_LEFT", LLeft, 'A'},
    {"STRAFE_RIGHT", LRight, 'D'},  {"FIRE1", RT, VK_LBUTTON},    {"FIRE2", LT, VK_RBUTTON},
    {"JUMP", BtnA, 'E'},            {"STOMP", BtnB, 'F'},         {"PICKUP", BtnX, VK_CONTROL},
    {"SWITCH_WEAPON", BtnY, 'C'},   {"ROAR", LB, 'Q'},            {"SUPER_JUMP", RB, 'R'},
    {"CENTER_LOOK", RS, VK_END},    {"TURN_LEFT", DLeft, VK_LEFT}, {"TURN_RIGHT", DRight, VK_RIGHT},
    {"LOOK_UP", DUp, VK_UP},        {"LOOK_DOWN", DDown, VK_DOWN},
};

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
    bool src[SrcCount] = {};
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
    g_rateX = yaw / kRadPerStep;
    // with the game's "Invert Mouse" on, mouse down (+y) looks down; off, it looks up (measured).
    // The pad has its own invert on top.
    bool downLooksDown = g_mouseInvert != (g_cfg.padInvertY != 0);
    g_rateY = (downLooksDown ? -pitch : pitch) / kRadPerStep;

    // tests: log where the camera looks
    if (g_testCount > 0 && g_frame % 30 == 0 && ExeKnown()) {
        const float* c = ((const float*(__cdecl*)())kGetCamera)();
        Log("gamepad test f%d counts %ld %ld yaw %.1f pitch %.1f pos %.0f %.0f %.0f keys%s%s%s%s", g_frame, g_totalX, g_totalY,
            atan2f(c[2], c[10]) * 180.0f / kPi, asinf(std::min(std::max(c[6], -1.0f), 1.0f)) * 180.0f / kPi, c[12],
            c[13], c[14], g_keys['W'] ? " W" : "", g_keys['E'] ? " E" : "", g_keys[VK_LBUTTON] ? " LMB" : "",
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

}  // namespace gamepad
