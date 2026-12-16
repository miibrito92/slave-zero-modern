// In-game settings overlay. See overlay.h.
//
// Input: the game reads the keyboard through DirectInput (Scripts/wInputKBM.dll) and also polls
// GetAsyncKeyState / GetKeyState / GetCursorPos. While the overlay is open those calls report
// nothing (hooked in the game's own modules and in dinput's device vtable), window input
// messages go to ImGui only, and the DirectInput devices are unacquired so the cursor is free.
// Pause: the engine's frame timer is redirected; while paused, frames have a time step of 0.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "overlay.h"

#include <windows.h>
#include <d3d11.h>
#include <psapi.h>
#include <shellapi.h>
#include <xinput.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <vector>

#include "config.h"
#include "photo.h"
#include "gamepad.h"
#include "aim.h"
#include "fonts.h"  // generated: kFontExo2 / kFontOrbitron
#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace overlay {
namespace {

HWND g_hwnd;
WNDPROC g_oldProc;
bool g_ready = false;
bool g_open = false;
bool g_releaseGuard = false;  // keep blocking game input until the closing keys are released
unsigned g_apply = 0;
float g_scale = 1.0f;
ImFont* g_body = nullptr;
ImFont* g_title = nullptr;
Config g_start;             // settings at startup, to show which changes need a restart
LARGE_INTEGER g_qpcFreq, g_initTime;
bool g_viaLauncher = false;  // started by our launcher (it relaunches the game for us)
bool g_viaRecompLauncher = false;  // started by RecompLauncher (RECOMPLAUNCHER=1)
const char* g_help = nullptr;

bool InputBlocked() { return g_open || g_releaseGuard || photo::Active(); }

// ---------------------------------------------------------------------------
// Import hooks in the game's modules
// ---------------------------------------------------------------------------

bool PatchImport(HMODULE mod, const char* dll, const char* fn, void* hook) {
    uint8_t* base = (uint8_t*)mod;
    auto* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    bool done = false;
    for (auto* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp((const char*)(base + imp->Name), dll) != 0) continue;
        auto* names = (IMAGE_THUNK_DATA*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto* iat = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto* byName = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((const char*)byName->Name, fn) != 0) continue;
            if ((void*)iat->u1.Function == hook) { done = true; continue; }
            DWORD old;
            if (VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                iat->u1.Function = (ULONG_PTR)hook;
                VirtualProtect(&iat->u1.Function, sizeof(void*), old, &old);
                done = true;
            }
        }
    }
    return done;
}

// Pause: the engine's per-frame timer (FUN_0042d310, called once per frame from 0x40a3e8)
// busy-waits for at least one 1/120 s tick and stores the frame's time step at 0x4e8494. While
// paused, the call is answered with a step of 0 and the game clock follows real time, so the
// game keeps rendering, nothing moves, and nothing jumps when it resumes.
bool g_paused = false;
const uintptr_t kFrameTimer = 0x42d310, kFrameTimerCall = 0x40a3e8, kClockTicks = 0x42d290;
void __cdecl FrameTimerHook() {
    if (!g_paused) {
        ((void(__cdecl*)())kFrameTimer)();
        return;
    }
    if (*(int*)0x4dbd00 == 0) {  // real-time mode (the others step by fixed amounts)
        float now = (float)((long double(__cdecl*)())kClockTicks)();
        *(float*)0x4e84b0 = now;  // game time
        *(float*)0x4e8490 = now;  // previous frame's game time
    }
    *(float*)0x4e8494 = 0.0f;  // this frame's step
}
bool InstallPauseHook() {
    static const uint8_t kProlog[] = {0xa1, 0x00, 0xbd, 0x4d, 0x00, 0x85, 0xc0};
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void*)kFrameTimer, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    if (memcmp((void*)kFrameTimer, kProlog, sizeof kProlog) != 0) return false;
    const uint8_t* b = (const uint8_t*)kFrameTimerCall;
    if (b[0] != 0xe8 || kFrameTimerCall + 5 + *(const int32_t*)(b + 1) != kFrameTimer) return false;
    DWORD old;
    VirtualProtect((void*)kFrameTimerCall, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int32_t*)(kFrameTimerCall + 1) = (int32_t)((uintptr_t)&FrameTimerHook - (kFrameTimerCall + 5));
    VirtualProtect((void*)kFrameTimerCall, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    return true;
}
bool g_canPause = false;
void SetPaused(bool on) { g_paused = on && g_canPause; }

// keyboard / mouse polling
POINT g_cursorFrozen;
// the controller's keys are added in (gamepad.cpp)
SHORT WINAPI HookGetAsyncKeyState(int vk) {
    if (InputBlocked()) return 0;
    SHORT r = GetAsyncKeyState(vk);
    return gamepad::KeyHeld(vk) ? (SHORT)(r | 0x8000) : r;
}
SHORT WINAPI HookGetKeyState(int vk) {
    if (InputBlocked()) return 0;
    SHORT r = GetKeyState(vk);
    return gamepad::KeyHeld(vk) ? (SHORT)(r | 0xff80) : r;
}
BOOL WINAPI HookGetCursorPos(POINT* p) {
    if (InputBlocked() && p) { *p = g_cursorFrozen; return TRUE; }
    return GetCursorPos(p);
}
BOOL WINAPI HookSetCursorPos(int x, int y) {
    if (InputBlocked()) return TRUE;
    return SetCursorPos(x, y);
}

// DirectInput devices: vtable hooks (Acquire 7, Unacquire 8, GetDeviceState 9, GetDeviceData 10)
typedef HRESULT(WINAPI* DevFn)(void*);
typedef HRESULT(WINAPI* GetStateFn)(void*, DWORD, void*);
typedef HRESULT(WINAPI* GetDataFn)(void*, DWORD, void*, DWORD*, DWORD);
struct VtblHooks {
    void** vtbl;
    DevFn acquire, unacquire;
    GetStateFn getState;
    GetDataFn getData;
};
std::vector<VtblHooks> g_vtbls;
std::vector<void*> g_devices;  // devices the game used, to unacquire / reacquire around the overlay

const VtblHooks* HooksFor(void* self) {
    void** v = *(void***)self;
    for (auto& h : g_vtbls)
        if (h.vtbl == v) return &h;
    return nullptr;
}
void Remember(void* self) {
    if (std::find(g_devices.begin(), g_devices.end(), self) == g_devices.end()) g_devices.push_back(self);
}
HRESULT WINAPI HookAcquire(void* self) {
    const VtblHooks* h = HooksFor(self);
    Remember(self);
    if (InputBlocked()) return S_OK;  // stay unacquired while the overlay is open
    return h ? h->acquire(self) : E_FAIL;
}
HRESULT WINAPI HookGetDeviceState(void* self, DWORD cb, void* data) {
    const VtblHooks* h = HooksFor(self);
    Remember(self);
    if (InputBlocked()) {
        if (data) memset(data, 0, cb);
        return S_OK;
    }
    HRESULT r = h ? h->getState(self, cb, data) : E_FAIL;
    // the mouse (DIMOUSESTATE / DIMOUSESTATE2): add the controller's look movement and buttons
    if (SUCCEEDED(r) && data && (cb == 16 || cb == 20) && gamepad::Connected()) {
        LONG* axes = (LONG*)data;
        long dx, dy;
        gamepad::TakeMouse(&dx, &dy);
        axes[0] += dx;
        axes[1] += dy;
        BYTE* buttons = (BYTE*)data + 12;
        for (int i = 0; i < 3; ++i)
            if (gamepad::MouseButton(i)) buttons[i] = 0x80;
    }
    return r;
}
HRESULT WINAPI HookGetDeviceData(void* self, DWORD cbObj, void* rgdod, DWORD* inOut, DWORD flags) {
    const VtblHooks* h = HooksFor(self);
    Remember(self);
    if (InputBlocked()) {
        if (inOut) *inOut = 0;
        return S_OK;
    }
    return h ? h->getData(self, cbObj, rgdod, inOut, flags) : E_FAIL;
}

void HookVtbl(void** v) {
    for (auto& h : g_vtbls)
        if (h.vtbl == v) return;
    VtblHooks h = {v, (DevFn)v[7], (DevFn)v[8], (GetStateFn)v[9], (GetDataFn)v[10]};
    DWORD old;
    if (!VirtualProtect(v + 7, 4 * sizeof(void*), PAGE_READWRITE, &old)) return;
    v[7] = (void*)&HookAcquire;
    v[9] = (void*)&HookGetDeviceState;
    v[10] = (void*)&HookGetDeviceData;
    VirtualProtect(v + 7, 4 * sizeof(void*), old, &old);
    g_vtbls.push_back(h);
}

// Device vtables live in dinput.dll, so hooking our own throwaway devices covers the game's.
void HookDirectInput() {
    HMODULE di = LoadLibraryA("dinput.dll");
    if (!di) return;
    typedef HRESULT(WINAPI * CreateFn)(HINSTANCE, DWORD, void**, void*);
    auto create = (CreateFn)GetProcAddress(di, "DirectInputCreateA");
    if (!create) return;
    void* dinput = nullptr;
    if (FAILED(create(GetModuleHandleA(nullptr), 0x0500, &dinput, nullptr)) || !dinput) return;
    static const GUID kSysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    static const GUID kSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    static const GUID kDevice2A = {0x5944E682, 0xC92E, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    typedef HRESULT(WINAPI * CreateDeviceFn)(void*, const GUID&, void**, void*);
    typedef HRESULT(WINAPI * QiFn)(void*, const GUID&, void**);
    typedef ULONG(WINAPI * ReleaseFn)(void*);
    void** div = *(void***)dinput;
    for (const GUID* g : {&kSysKeyboard, &kSysMouse}) {
        void* dev = nullptr;
        if (FAILED(((CreateDeviceFn)div[3])(dinput, *g, &dev, nullptr)) || !dev) continue;
        HookVtbl(*(void***)dev);
        void* dev2 = nullptr;
        if (SUCCEEDED(((QiFn)(*(void***)dev)[0])(dev, kDevice2A, &dev2)) && dev2) {
            HookVtbl(*(void***)dev2);
            ((ReleaseFn)(*(void***)dev2)[2])(dev2);
        }
        ((ReleaseFn)(*(void***)dev)[2])(dev);
    }
    ((ReleaseFn)div[2])(dinput);
    Log("overlay: hooked %u DirectInput device vtable(s)", (unsigned)g_vtbls.size());
}

// Hooks every module loaded from the game folder (the exe, MRGPlay.dll, Scripts/*.dll), except
// ourselves. Scripts load per level, so this runs again whenever the overlay opens.
void HookGameModules() {
    HMODULE mods[512];
    DWORD need = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) return;
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&HookGameModules, &self);
    size_t dirLen = strlen(g_gameDir);
    for (DWORD i = 0; i < std::min<DWORD>(need / sizeof(HMODULE), 512); ++i) {
        char path[MAX_PATH];
        if (mods[i] == self || !GetModuleFileNameA(mods[i], path, sizeof path)) continue;
        if (_strnicmp(path, g_gameDir, dirLen) != 0 || path[dirLen] != '\\') continue;
        PatchImport(mods[i], "user32.dll", "GetAsyncKeyState", (void*)&HookGetAsyncKeyState);
        PatchImport(mods[i], "user32.dll", "GetKeyState", (void*)&HookGetKeyState);
        PatchImport(mods[i], "user32.dll", "GetCursorPos", (void*)&HookGetCursorPos);
        PatchImport(mods[i], "user32.dll", "SetCursorPos", (void*)&HookSetCursorPos);
    }
}

// ---------------------------------------------------------------------------
// Window messages and the open/close state
// ---------------------------------------------------------------------------

bool IsInputMessage(UINT m) {
    return (m >= WM_KEYFIRST && m <= WM_KEYLAST) || (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) || m == WM_INPUT;
}

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_KEYUP || m == WM_SYSKEYUP) && (int)w == g_cfg.overlayKey)
        return 0;  // ours (and F10 would otherwise open the window menu)
    if (g_open || photo::Active()) {
        ImGui_ImplWin32_WndProcHandler(h, m, w, l);
        if (IsInputMessage(m)) return 0;
    } else if (g_releaseGuard && IsInputMessage(m)) {
        return 0;
    }
    return CallWindowProcA(g_oldProc, h, m, w, l);
}

void SetOpen(bool on) {
    if (on == g_open) return;
    if (on) {
        HookGameModules();
        GetCursorPos(&g_cursorFrozen);
        for (void* d : g_devices)
            if (const VtblHooks* h = HooksFor(d)) h->unacquire(d);
        if (g_cfg.pauseInOverlay) SetPaused(true);
        // start with the cursor in the middle of the window, where the panel is
        RECT r;
        GetClientRect(g_hwnd, &r);
        POINT c = {(r.right - r.left) / 2, (r.bottom - r.top) / 2};
        ClientToScreen(g_hwnd, &c);
        SetCursorPos(c.x, c.y);
        ImGui::GetIO().AddMousePosEvent((float)((r.right - r.left) / 2), (float)((r.bottom - r.top) / 2));
        Log("overlay opened");
    } else {
        g_releaseGuard = true;
        SetCursorPos(g_cursorFrozen.x, g_cursorFrozen.y);
        Log("overlay closed");
    }
    g_open = on;
}

// XInput, for the Back+Start chord when the overlay is closed
typedef DWORD(WINAPI* XInputGetStateFn)(DWORD, XINPUT_STATE*);
XInputGetStateFn g_xinput;
WORD PadButtons() {
    static DWORD lastScan = 0;
    static bool connected[4];
    if (!g_xinput) return 0;
    DWORD now = GetTickCount();
    bool rescan = now - lastScan > 2000;
    if (rescan) lastScan = now;
    WORD b = 0;
    for (DWORD i = 0; i < 4; ++i) {
        if (!connected[i] && !rescan) continue;
        XINPUT_STATE st = {};
        connected[i] = g_xinput(i, &st) == ERROR_SUCCESS;
        if (connected[i]) b |= st.Gamepad.wButtons;
    }
    return b;
}

// first connected gamepad, for the photo camera
bool PadState(XINPUT_GAMEPAD* out) {
    if (!g_xinput) return false;
    for (DWORD i = 0; i < 4; ++i) {
        XINPUT_STATE st = {};
        if (g_xinput(i, &st) == ERROR_SUCCESS) {
            *out = st.Gamepad;
            return true;
        }
    }
    return false;
}

bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

// ---------------------------------------------------------------------------
// Leaving the game
// ---------------------------------------------------------------------------

void TouchFlag(const char* name) {
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\%s", g_gameDir, name);
    if (FILE* f = fopen(path, "w")) fclose(f);
}

DWORD WINAPI ExitWatchdog(LPVOID) {
    Sleep(3000);
    ExitProcess(0);
}

// Asks the game to close; if it has not gone a few seconds later, ends the process.
void ExitGame() {
    SaveConfig();
    Log("overlay: leaving the game");
    PostMessageA(g_hwnd, WM_CLOSE, 0, 0);
    CreateThread(nullptr, 0, &ExitWatchdog, nullptr, 0, nullptr);
}

void RestartGame() {
    if (g_viaLauncher) {
        TouchFlag("szmodern.restart");  // the launcher starts the game again once this one exits
    } else {
        // no launcher waiting: a helper process waits for us to exit and starts the game again
        char cmd[MAX_PATH * 2 + 64];
        snprintf(cmd, sizeof cmd, "rundll32.exe \"%s\",SzmRestartGame %lu", g_dllPath, GetCurrentProcessId());
        STARTUPINFOA si = {sizeof si};
        PROCESS_INFORMATION pi = {};
        if (CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, g_gameDir, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            Log("overlay: could not start the restart helper (%lu)", GetLastError());
        }
    }
    ExitGame();
}

// ---------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------

const ImVec4 kAccent(0.44f, 0.88f, 0.29f, 1.0f), kMuted(0.55f, 0.63f, 0.56f, 1.0f), kWarn(0.95f, 0.75f, 0.30f, 1.0f);

void SetupStyle() {
    ImGuiStyle& st = ImGui::GetStyle();
    ImGui::StyleColorsDark(&st);
    st.WindowPadding = ImVec2(24, 20);
    st.FramePadding = ImVec2(12, 7);
    st.ItemSpacing = ImVec2(10, 9);
    st.CellPadding = ImVec2(8, 6);
    st.FrameRounding = 4;
    st.GrabRounding = 4;
    st.TabRounding = 4;
    st.WindowRounding = 8;
    st.ChildRounding = 6;
    st.PopupRounding = 4;
    st.ScrollbarRounding = 4;
    st.WindowBorderSize = 1;
    st.FrameBorderSize = 1;
    st.ScaleAllSizes(g_scale);
    ImVec4* c = st.Colors;
    const ImVec4 bg(0.035f, 0.05f, 0.04f, 0.97f), panel(0.08f, 0.11f, 0.09f, 1.0f), edge(0.18f, 0.28f, 0.19f, 1.0f);
    const ImVec4 accDim(0.22f, 0.45f, 0.15f, 1.0f), accLow(0.14f, 0.27f, 0.11f, 1.0f);
    c[ImGuiCol_Text] = ImVec4(0.86f, 0.94f, 0.85f, 1.0f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.42f, 0.49f, 0.43f, 1.0f);
    c[ImGuiCol_WindowBg] = bg;
    c[ImGuiCol_ChildBg] = ImVec4(0.05f, 0.07f, 0.06f, 1.0f);
    c[ImGuiCol_PopupBg] = panel;
    c[ImGuiCol_Border] = edge;
    c[ImGuiCol_FrameBg] = panel;
    c[ImGuiCol_FrameBgHovered] = accLow;
    c[ImGuiCol_FrameBgActive] = accDim;
    c[ImGuiCol_CheckMark] = kAccent;
    c[ImGuiCol_SliderGrab] = accDim;
    c[ImGuiCol_SliderGrabActive] = kAccent;
    c[ImGuiCol_Button] = accLow;
    c[ImGuiCol_ButtonHovered] = accDim;
    c[ImGuiCol_ButtonActive] = kAccent;
    c[ImGuiCol_Header] = accLow;
    c[ImGuiCol_HeaderHovered] = accDim;
    c[ImGuiCol_HeaderActive] = accDim;
    c[ImGuiCol_Separator] = edge;
    c[ImGuiCol_Tab] = panel;
    c[ImGuiCol_TabHovered] = accDim;
    c[ImGuiCol_TabSelected] = accLow;
    c[ImGuiCol_TabSelectedOverline] = kAccent;
    c[ImGuiCol_NavCursor] = kAccent;
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.025f);
}

// Two-column settings table; the hovered or focused setting's description shows on the right.
bool g_changed = false;
void Label(const char* text, bool needsRestart = false) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text);
    if (needsRestart) {
        ImGui::SameLine();
        ImGui::TextColored(kWarn, "*");
    }
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-FLT_MIN);
}
void Help(const char* text) {
    if (ImGui::IsItemHovered() || ImGui::IsItemFocused() || ImGui::IsItemActive()) g_help = text;
}
void Section(const char* text) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::Dummy(ImVec2(0, 4 * g_scale));
    ImGui::TextColored(kAccent, "%s", text);
}
bool BeginForm(const char* id) {
    return ImGui::BeginTable(id, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp);
}
bool Combo(const char* id, int* v, const char* const* names, int n) {
    bool r = ImGui::Combo(id, v, names, n);
    g_changed |= r;
    return r;
}
bool Check(const char* id, int* v) {
    bool b = *v != 0;
    bool r = ImGui::Checkbox(id, &b);
    if (r) { *v = b ? 1 : 0; g_changed = true; }
    return r;
}
template <class T> int IndexOf(const T* arr, int n, T v) {
    for (int i = 0; i < n; ++i)
        if (arr[i] == v) return i;
    return 0;
}

void DrawDisplay() {
    if (!BeginForm("display")) return;
    Config& c = g_cfg;
    Section("Screen");
    Label("Display mode", true);
    {
        const char* n[] = {"Fullscreen (borderless)", "Windowed"};
        Combo("##mode", &c.windowed, n, 2);
        Help("Borderless fullscreen covers the monitor at its native resolution. Windowed uses the size below.");
    }
    if (c.windowed) {
        Label("Window size", true);
        static const int sizes[][2] = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3200, 1800}, {3840, 2160}};
        int mw = GetSystemMetrics(SM_CXSCREEN), mh = GetSystemMetrics(SM_CYSCREEN);
        char cur[48];
        snprintf(cur, sizeof cur, "%d x %d", c.width > 0 ? c.width : 1920, c.height > 0 ? c.height : 1080);
        if (ImGui::BeginCombo("##winsize", cur)) {
            for (auto& sz : sizes) {
                if (sz[0] > mw || sz[1] > mh) continue;
                char l[48];
                snprintf(l, sizeof l, "%d x %d", sz[0], sz[1]);
                if (ImGui::Selectable(l, c.width == sz[0] && c.height == sz[1])) { c.width = sz[0]; c.height = sz[1]; g_changed = true; }
            }
            ImGui::EndCombo();
        }
        Help("Size of the game window.");
    }
    Label("Aspect ratio", true);
    {
        int v = c.widescreen ? 0 : 1;
        const char* n[] = {"Widescreen  (wider field of view)", "Original 4:3  (side bars)"};
        if (Combo("##aspect", &v, n, 2)) c.widescreen = v == 0;
        Help("Widescreen shows more to the left and right (Hor+). 4:3 is the original view with black bars.");
    }
    Label("Field of view");
    {
        // Shown as the horizontal angle on this screen, stored as a vertical angle (aspect-independent).
        const float aspect = 4.0f / 3.0f * WideFactor();
        auto toH = [&](float v) { return 2.0f * atanf(tanf(v * 0.5f * kPi / 180.0f) * aspect) * 180.0f / kPi; };
        auto toV = [&](float h) { return 2.0f * atanf(tanf(h * 0.5f * kPi / 180.0f) / aspect) * 180.0f / kPi; };
        float vfov = c.fov > 0.0f ? c.fov : kDefaultVFov;
        float h = toH(vfov);
        float bw = ImGui::CalcTextSize("Default").x + ImGui::GetStyle().FramePadding.x * 2;
        ImGui::SetNextItemWidth(-(bw + ImGui::GetStyle().ItemSpacing.x));
        const char* fmt = c.fov > 0.0f ? "%.0f\xc2\xb0" : "%.0f\xc2\xb0  (original)";
        if (ImGui::SliderFloat("##fov", &h, toH(kMinVFov), toH(kMaxVFov), fmt)) {
            float v = toV(floorf(h + 0.5f));
            c.fov = fabsf(v - kDefaultVFov) < 0.3f ? 0.0f : v;
            g_changed = true;
            g_apply |= ApplyFov;
        }
        Help("How much of the world you see horizontally. Wider shows more around the Slave; narrower looks "
             "closer. The original is 90 degrees at 4:3. Takes effect immediately.");
        ImGui::SameLine();
        ImGui::BeginDisabled(c.fov <= 0.0f);
        if (ImGui::Button("Default")) { c.fov = 0.0f; g_changed = true; g_apply |= ApplyFov; }
        Help("Back to the game's original field of view.");
        ImGui::EndDisabled();
    }
    ImGui::BeginDisabled(!c.widescreen);
    Label("HUD position");
    {
        const char* n[] = {"Original  (4:3 area)", "Screen edges"};
        Combo("##hud", &c.hudEdges, n, 2);
        Help("Moves the health and ammo gauges to the corners of a widescreen display. The crosshair and "
             "lock-on markers are unaffected.");
    }
    Label("Menus in 4:3");
    Check("##menus43", &c.menuPillarbox);
    Help("The main menu and intro were only built for a 4:3 view; this shows them with side bars instead of empty space.");
    ImGui::EndDisabled();

    Section("Frame rate");
    Label("VSync");
    Check("##vsync", &c.vsync);
    Help("Waits for the display's refresh so the picture never tears.");
    Label("Frame rate limit");
    {
        static const int caps[] = {0, 30, 60, 75, 90, 120, 144, 165, 240};
        char cur[32];
        if (c.frameLimit > 0) snprintf(cur, sizeof cur, "%d fps", c.frameLimit);
        else snprintf(cur, sizeof cur, "Unlimited");
        if (ImGui::BeginCombo("##fps", cur)) {
            for (int cap : caps) {
                char l[32];
                if (cap) snprintf(l, sizeof l, "%d fps", cap);
                else snprintf(l, sizeof l, "Unlimited");
                if (ImGui::Selectable(l, c.frameLimit == cap)) { c.frameLimit = cap; g_changed = true; }
            }
            ImGui::EndCombo();
        }
        Help("Use 60 if anything in the game feels too fast at high refresh rates.");
    }
    ImGui::EndTable();
}

void DrawGraphics(float* gamma) {
    if (!BeginForm("graphics")) return;
    Config& c = g_cfg;
    Section("Image quality");
    Label("Render resolution");
    {
        static const float scales[] = {0.5f, 2.0f / 3.0f, 0.75f, 1.0f, 1.5f, 2.0f};
        static const char* names[] = {"50%", "67%", "75%", "100%  (native)", "150%  (supersampled)", "200%  (supersampled)"};
        int i = 3;
        for (int k = 0; k < 6; ++k)
            if (fabsf(c.renderScale - scales[k]) < 0.01f) i = k;
        if (Combo("##rscale", &i, names, 6)) { c.renderScale = scales[i]; g_apply |= ApplyTargets; }
        Help("Resolution the 3D scene is drawn at before it is scaled to the screen. Above 100% is supersampling: "
             "sharper edges and textures at a GPU cost.");
    }
    Label("Anti-aliasing");
    {
        static const int v[] = {1, 2, 4, 8};
        const char* n[] = {"Off", "2x MSAA", "4x MSAA", "8x MSAA"};
        int i = IndexOf(v, 4, c.msaa);
        if (Combo("##msaa", &i, n, 4)) { c.msaa = v[i]; g_apply |= ApplyTargets; }
        Help("Smooths the edges of 3D geometry.");
    }
    Label("Texture filtering");
    {
        static const int v[] = {1, 2, 4, 8, 16};
        const char* n[] = {"Trilinear", "2x anisotropic", "4x anisotropic", "8x anisotropic", "16x anisotropic"};
        int i = IndexOf(v, 5, c.anisotropy);
        if (Combo("##aniso", &i, n, 5)) { c.anisotropy = v[i]; g_apply |= ApplySamplers; }
        Help("Keeps floors and walls sharp at shallow angles.");
    }
    Label("Sharpening");
    if (ImGui::SliderFloat("##sharpen", &c.sharpen, 0.0f, 1.0f, c.sharpen <= 0.001f ? "Off" : "%.2f")) g_changed = true;
    Help("Contrast-adaptive sharpening of the final image.");

    Section("Textures and lighting");
    Label("HD texture pack", true);
    Check("##pack", &c.texturePack);
    Help("Uses the AI-upscaled textures in szmodern/textures (build them from the launcher).");
    Label("Per-pixel lighting", true);
    Check("##nrm", &c.normalMaps);
    Help("Lights surfaces that have normal maps in the texture pack (the player's mech) per pixel.");
    Label("True-colour textures", true);
    Check("##tc", &c.trueColor);
    Help("Keeps the game's 32-bit textures (effects, glows) at full precision instead of 16-bit.");
    Label("Generate mipmaps", true);
    Check("##mips", &c.generateMips);
    Help("Builds smaller texture levels so distant surfaces do not shimmer.");
    Label("See-through details");
    Check("##cutout", &c.opaqueCutout);
    Help("Draws fences, grates and railings with their holes, as on period hardware.");
    Label("Lightmap intensity");
    if (ImGui::SliderFloat("##lm", &c.lightmapScale, 1.0f, 2.0f, "%.2f")) g_changed = true;
    Help("2.0 matches the original Direct3D renderer. 1.0 matches Voodoo2-class Glide cards (darker).");
    Label("Brightness (gamma)");
    if (gamma) ImGui::SliderFloat("##gamma", gamma, 0.5f, 3.0f, "%.2f");
    Help("Same as the in-game gamma slider; the game saves it with its own options. The default is 1.87.");
    ImGui::EndTable();
}

void DrawFilter() {
    if (!BeginForm("filter")) return;
    Config& c = g_cfg;
    Section("Screen filter");
    Label("Filter");
    {
        const char* n[] = {"Off", "Scanlines", "CRT (aperture grille)", "CRT (curved screen)", "Retro 640x480 pixels", "VHS tape"};
        Combo("##filter", &c.filter, n, 6);
        Help("A period look for the final image. F9 cycles through the filters while you play.");
    }
    ImGui::BeginDisabled(c.filter == 0);
    Label("Strength");
    if (ImGui::SliderFloat("##fstr", &c.filterStrength, 0.1f, 1.0f, "%.2f")) g_changed = true;
    Help("How strongly the filter is applied.");
    ImGui::EndDisabled();
    ImGui::BeginDisabled(c.filter < 1 || c.filter > 3);
    Label("Scanline count");
    {
        static const int v[] = {240, 360, 480, 540, 720};
        const char* n[] = {"240  (arcade / low-res)", "360", "480  (original VGA)", "540", "720"};
        int i = IndexOf(v, 5, c.scanlines);
        if (Combo("##lines", &i, n, 5)) c.scanlines = v[i];
        Help("Number of scanlines across the screen height.");
    }
    ImGui::EndDisabled();
    ImGui::EndTable();
}

void DrawGamepadTab() {
    if (!BeginForm("gamepad")) return;
    Config& c = g_cfg;
    Section("Gamepad");
    Label("Play with a gamepad");
    Check("##padon", &c.padEnabled);
    Help("Play with an Xbox-style (XInput) controller. On Linux / Steam Deck any controller works; on "
         "Windows, PlayStation and Switch controllers work through Steam Input (set to a gamepad layout, "
         "not keyboard and mouse).");
    ImGui::SameLine();
    ImGui::TextColored(gamepad::Connected() ? kAccent : kMuted, "  %s", gamepad::Status());
    ImGui::BeginDisabled(!c.padEnabled);
    Section("Aiming (right stick)");
    Label("Look speed");
    if (ImGui::SliderFloat("##plook", &c.padLookSpeed, 40.0f, 600.0f, "%.0f\xc2\xb0 per second", ImGuiSliderFlags_Logarithmic)) g_changed = true;
    Help("How fast you turn with the right stick pushed all the way.");
    Label("Vertical speed");
    {
        float pct = c.padVertical * 100.0f;
        if (ImGui::SliderFloat("##pvert", &pct, 20.0f, 150.0f, "%.0f%%")) { c.padVertical = pct / 100.0f; g_changed = true; }
        Help("Up and down look speed, relative to turning.");
    }
    Label("Response curve");
    if (ImGui::SliderFloat("##pcurve", &c.padCurve, 1.0f, 3.0f, "%.1f")) g_changed = true;
    Help("1 is linear. Higher values make small stick movements slower, for precise aiming, while "
         "a full push still turns at full speed.");
    Label("Deadzone");
    {
        float pct = c.padDeadzone * 100.0f;
        if (ImGui::SliderFloat("##pdead", &pct, 0.0f, 40.0f, "%.0f%%")) { c.padDeadzone = pct / 100.0f; g_changed = true; }
        Help("How far the sticks must move before anything happens. Raise it if the view drifts on its own.");
    }
    Label("Turn boost");
    Check("##pboost", &c.padBoost);
    Help("Holding the right stick all the way sideways turns faster after a moment, for quick about-turns.");
    char assistLabel[64];
    snprintf(assistLabel, sizeof assistLabel, "Aim assist (hold %s)", gamepad::AssistButton());
    Label(assistLabel);
    {
        ImGui::TextColored(kWarn, "EXPERIMENTAL");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-FLT_MIN);
        const char* n[] = {"Off", "Partial: snap and pull towards the enemy you aim at", "Full: lock on"};
        Combo("##passist", &c.padAssist, n, 3);
        Help("EXPERIMENTAL: it may miss some enemies or pick the wrong one.\n"
             "Hold the aim assist button (LT by default) to aim at enemies; brackets show the enemy it is aiming at (red when locked on).\n"
             "Partial: pressing it snaps to an enemy near the crosshair; while you hold it, aiming slows down "
             "over the enemy and is pulled towards it, but you still do the aiming.\n"
             "Full: locks onto the enemy nearest the crosshair anywhere on screen and keeps it there; flick "
             "the right stick to switch to the next enemy on that side. When it is destroyed the lock moves on.\n"
             "Only enemies in plain view count.");
    }
    Label("Invert up / down");
    Check("##pinv", &c.padInvertY);
    Help("Pushing the right stick up looks down. Independent of the game's own Invert Mouse setting.");
    ImGui::EndDisabled();
    Section("Buttons");
    {
        static const char* const kFixed[][2] = {
            {"Left stick", "move and strafe"},
            {"Right stick", "aim"},
        };
        for (const auto& b : kFixed) {
            Label(b[0]);
            ImGui::TextColored(kMuted, "%s", b[1]);
        }
        const char* names[32];
        int nn = std::min(gamepad::SourceCount(), 32);
        for (int k = 0; k < nn; ++k) names[k] = gamepad::SourceLabel(k);
        for (int i = 0; i < gamepad::MapCount(); ++i) {
            Label(gamepad::MapLabel(i));
            int v = gamepad::MapSource(i);
            char id[16];
            snprintf(id, sizeof id, "##map%d", i);
            if (Combo(id, &v, names, nn)) gamepad::SetMapSource(i, v);
            Help("The controller button for this action. Picking a button another action uses swaps "
                 "the two.");
        }
        Label("");
        if (ImGui::Button("Default buttons")) { gamepad::ResetMap(); g_changed = true; }
        static const char* const kSystem[][2] = {
            {"Start", "the game's menu"},
            {"Back + Start", "this settings menu"},
            {"In menus", "D-pad or left stick to choose, A to select, B to go back"},
        };
        for (const auto& b : kSystem) {
            Label(b[0]);
            ImGui::TextColored(kMuted, "%s", b[1]);
        }
    }
    ImGui::EndTable();
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kMuted, "Buttons press the keys bound in the game's own Controls menu, so changing a key "
                               "there still works with the controller.");
    ImGui::PopTextWrapPos();
}

void DrawOverlayTab() {
    if (!BeginForm("overlay")) return;
    Config& c = g_cfg;
    Section("This menu");
    Label("Open with");
    {
        const char* n[] = {"F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12"};
        int i = std::min(std::max(c.overlayKey - VK_F1, 0), 11);
        if (Combo("##key", &i, n, 12)) c.overlayKey = VK_F1 + i;
        Help("Key that opens and closes this menu. On a gamepad, press Back and Start together.");
    }
    Label("Pause the game");
    Check("##pause", &c.pauseInOverlay);
    Help("Stops the game while this menu is open.");
    Label("Show the hint at startup");
    Check("##hint", &c.overlayHint);
    Help("Shows which key opens this menu for a few seconds after the game starts.");
    Section("Launcher");
    Label("Start the game directly");
    Check("##direct", &c.startDirectly);
    Help("Skips the launcher window when you start the game; everything is adjustable here instead. "
         "To see the launcher again, untick this, use \"Open launcher\" below, or start it with --launcher.");
    ImGui::EndTable();
}

bool RestartPending() {
    const Config& a = g_cfg;
    const Config& b = g_start;
    return a.windowed != b.windowed || (a.windowed && (a.width != b.width || a.height != b.height)) ||
           a.widescreen != b.widescreen || a.texturePack != b.texturePack || a.normalMaps != b.normalMaps ||
           a.trueColor != b.trueColor || a.generateMips != b.generateMips;
}

// ---------------------------------------------------------------------------
// Photo mode: free camera, hidden HUD, PNG capture (photo.cpp does the camera itself)
// ---------------------------------------------------------------------------

bool g_photoPanel = true;     // the photo mode controls are shown
float g_photoSpeed = 150.0f;  // world units per second
bool g_looking = false;       // mouse look in progress (right button, or left button off the panel)
bool g_lookLock = false;      // mouse look stays on without holding a button (Tab / middle click)
POINT g_lookAnchor;

void StartLooking() {
    if (g_looking) return;
    g_looking = true;
    GetCursorPos(&g_lookAnchor);
    ShowCursor(FALSE);
}

void StopLooking() {
    if (!g_looking) return;
    g_looking = false;
    SetCursorPos(g_lookAnchor.x, g_lookAnchor.y);
    ShowCursor(TRUE);
}

void SetLookLock(bool on) {
    g_lookLock = on;
    if (on) StartLooking();
    else if (!KeyDown(VK_RBUTTON) && !KeyDown(VK_LBUTTON)) StopLooking();
}

void ScreenshotDir(char* out, size_t n) { snprintf(out, n, "%s\\screenshots", g_gameDir); }

// opens Explorer on the folder (on its own thread: ShellExecute can take a moment)
char g_openDir[MAX_PATH];
DWORD WINAPI OpenFolderThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ShellExecuteA(nullptr, "open", g_openDir, nullptr, nullptr, SW_SHOWNORMAL);
    CoUninitialize();
    return 0;
}

void OpenScreenshotFolder() {
    ScreenshotDir(g_openDir, sizeof g_openDir);
    CreateDirectoryA(g_openDir, nullptr);
    if (HANDLE th = CreateThread(nullptr, 0, &OpenFolderThread, nullptr, 0, nullptr)) CloseHandle(th);
}

void SetNav(bool on) {
    ImGuiIO& io = ImGui::GetIO();
    if (on) io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    else io.ConfigFlags &= ~(ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad);
}

void EnterPhoto() {
    if (!photo::Available() || !g_canPause) return;
    SetPaused(true);
    g_open = false;  // the settings panel closes; input stays blocked and the game stays paused
    photo::Start();
    g_photoPanel = true;
    g_looking = false;
    g_lookLock = false;
    SetNav(false);
}

void ExitPhoto() {
    if (!photo::Active()) return;
    g_lookLock = false;
    StopLooking();
    photo::Stop();
    SetNav(true);
    SetOpen(true);  // back to the settings panel
    SetPaused(g_cfg.pauseInOverlay != 0);
}

// Camera control. Keyboard and mouse: WASD move, Space/E up, Ctrl/Q down, Shift faster, Alt slower,
// hold the right mouse button (or the left one away from the panel) to look, or Tab / middle click
// to keep looking without a button, arrow keys turn, mouse wheel changes speed (orbit: distance).
// Gamepad: left stick move, right stick look, triggers down/up. In orbit mode the same controls
// circle the Slave (photo.cpp).
void UpdatePhotoCamera(bool focused) {
    static LARGE_INTEGER last = {};
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = last.QuadPart ? (float)(double(now.QuadPart - last.QuadPart) / g_qpcFreq.QuadPart) : 0.0f;
    last = now;
    dt = std::min(dt, 0.1f);
    if (!focused) {
        g_lookLock = false;
        if (g_looking) { g_looking = false; ShowCursor(TRUE); }
        return;
    }
    ImGuiIO& io = ImGui::GetIO();
    float speed = g_photoSpeed * (KeyDown(VK_SHIFT) ? 4.0f : 1.0f) * (KeyDown(VK_MENU) ? 0.25f : 1.0f);
    float fwd = 0, right = 0, up = 0, yaw = 0, pitch = 0;
    if (KeyDown('W')) fwd += 1;
    if (KeyDown('S')) fwd -= 1;
    if (KeyDown('D')) right += 1;
    if (KeyDown('A')) right -= 1;
    if (KeyDown(VK_SPACE) || KeyDown('E')) up += 1;
    if (KeyDown(VK_CONTROL) || KeyDown('Q')) up -= 1;
    if (KeyDown(VK_RIGHT)) yaw += 1.2f * dt;
    if (KeyDown(VK_LEFT)) yaw -= 1.2f * dt;
    if (KeyDown(VK_UP)) pitch += 1.0f * dt;
    if (KeyDown(VK_DOWN)) pitch -= 1.0f * dt;

    // mouse look: the cursor is hidden and kept in place while a button is held
    bool rmb = KeyDown(VK_RBUTTON), lmb = KeyDown(VK_LBUTTON);
    static bool rmbWas = true, lmbWas = true;  // a press must start inside photo mode
    if (!g_looking && ((rmb && !rmbWas) || (lmb && !lmbWas && !io.WantCaptureMouse))) StartLooking();
    if (g_looking) {
        if (!rmb && !lmb && !g_lookLock) {
            StopLooking();
        } else {
            POINT p;
            GetCursorPos(&p);
            const float sens = 0.0022f;
            yaw += (p.x - g_lookAnchor.x) * sens;
            pitch -= (p.y - g_lookAnchor.y) * sens;
            SetCursorPos(g_lookAnchor.x, g_lookAnchor.y);
        }
    }
    rmbWas = rmb;
    lmbWas = lmb;
    // the wheel changes the speed; in orbit mode it zooms (closer / further)
    float wheel = (!io.WantCaptureMouse || g_looking) ? io.MouseWheel : 0.0f;
    if (wheel != 0.0f && !photo::Orbiting())
        g_photoSpeed = std::min(std::max(g_photoSpeed * powf(1.25f, wheel), 10.0f), 2000.0f);

    XINPUT_GAMEPAD pad;
    if (PadState(&pad)) {
        auto axis = [](SHORT v, SHORT dead) {
            if (v > -dead && v < dead) return 0.0f;
            return std::max(-1.0f, v / 32767.0f);
        };
        fwd += axis(pad.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
        right += axis(pad.sThumbLX, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
        yaw += axis(pad.sThumbRX, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE) * 2.0f * dt;
        pitch += axis(pad.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE) * 1.6f * dt;
        up += (pad.bRightTrigger - pad.bLeftTrigger) / 255.0f;
        if (pad.wButtons & XINPUT_GAMEPAD_LEFT_THUMB) speed *= 4.0f;
    }
    photo::Look(yaw, pitch);
    photo::Move(fwd * speed * dt, right * speed * dt, up * speed * dt);
    if (wheel != 0.0f && photo::Orbiting()) photo::Move(wheel * std::max(g_photoSpeed * 0.15f, 8.0f), 0, 0);
}

// Edge-triggered actions (take photo, hide panel, leave).
void PhotoActions(bool focused) {
    static bool enterWas = true, f12Was = true, hWas = true, escWas = true, tabWas = true, mmbWas = true, oWas = true;
    static WORD padWas = 0xffff;
    XINPUT_GAMEPAD pad = {};
    PadState(&pad);
    bool enter = focused && KeyDown(VK_RETURN), f12 = focused && KeyDown(VK_F12), h = focused && KeyDown('H');
    bool esc = focused && KeyDown(VK_ESCAPE), tab = focused && KeyDown(VK_TAB), mmb = focused && KeyDown(VK_MBUTTON);
    bool o = focused && KeyDown('O');
    WORD pressed = pad.wButtons & ~padWas;
    bool typing = ImGui::GetIO().WantTextInput;
    if ((enter && !enterWas && !typing) || (f12 && !f12Was) || (pressed & XINPUT_GAMEPAD_A)) photo::RequestShot();
    if ((h && !hWas) || (pressed & XINPUT_GAMEPAD_Y)) g_photoPanel = !g_photoPanel;
    if ((tab && !tabWas) || (mmb && !mmbWas)) SetLookLock(!g_lookLock);
    if ((o && !oWas) || (pressed & XINPUT_GAMEPAD_X)) photo::SetOrbit(!photo::Orbiting());
    bool leave = ((esc && !escWas) || (pressed & XINPUT_GAMEPAD_B)) && !ImGui::IsAnyItemActive();
    if (leave && g_lookLock && !(pressed & XINPUT_GAMEPAD_B)) {  // Esc first lets go of the mouse
        SetLookLock(false);
        leave = false;
    }
    enterWas = enter;
    f12Was = f12;
    hWas = h;
    escWas = esc;
    tabWas = tab;
    mmbWas = mmb;
    oWas = o;
    padWas = pad.wButtons;
    if (leave) ExitPhoto();
}

void DrawPhotoUi(int outW, int outH) {
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    // notice after a photo was saved (never part of the photo: capture happens before this)
    if (photo::Saving() || photo::SinceSaved() < 4.0) {
        char text[2 * MAX_PATH + 32], dir[MAX_PATH];
        ScreenshotDir(dir, sizeof dir);
        if (photo::Saving()) snprintf(text, sizeof text, "Saving photo...");
        else snprintf(text, sizeof text, "Saved  %s\\%s", dir, photo::LastSaved());
        ImVec2 ts = ImGui::CalcTextSize(text);
        float pad = 14 * g_scale;
        ImVec2 p0(outW * 0.5f - ts.x * 0.5f - pad, 40 * g_scale);
        ImVec2 p1(p0.x + ts.x + pad * 2, p0.y + ts.y + pad * 1.4f);
        fg->AddRectFilled(p0, p1, IM_COL32(8, 14, 10, 215), 18 * g_scale);
        fg->AddRect(p0, p1, IM_COL32(90, 170, 70, 220), 18 * g_scale, 0, 1.5f * g_scale);
        fg->AddText(ImVec2(p0.x + pad, p0.y + pad * 0.7f), IM_COL32(200, 235, 195, 255), text);
    }
    if (!g_photoPanel) {
        fg->AddText(ImVec2(24 * g_scale, outH - 40 * g_scale), IM_COL32(200, 235, 195, 110),
                    photo::Orbiting() ? "H   show photo controls      (orbit)" : "H   show photo controls");
        return;
    }
    ImGui::SetNextWindowPos(ImVec2(24 * g_scale, outH - 24 * g_scale), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(std::min(560.0f * g_scale, outW * 0.45f), 0), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.82f);
    ImGui::Begin("##photo", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_title, g_title->LegacySize * 0.8f);
    ImGui::TextColored(kAccent, "PHOTO MODE");
    ImGui::PopFont();
    ImGui::PushTextWrapPos(0.0f);
    if (g_lookLock)
        ImGui::TextColored(kAccent, "Mouse look is on: move the mouse to look.  Tab / Esc: get the cursor back");
    else
        ImGui::TextColored(kMuted, "Hold right mouse: look    Tab / middle click: look without holding");
    if (photo::Orbiting()) {
        ImGui::TextColored(kMuted, "Orbit: mouse / A D circle the Slave    W S / wheel: closer / further");
        ImGui::TextColored(kMuted, "Space / Ctrl: aim higher / lower    O: free camera");
    } else {
        ImGui::TextColored(kMuted, "WASD: move    Space / Ctrl: up / down    Shift: faster    Wheel: speed");
        ImGui::TextColored(kMuted, "O: orbit around the Slave");
    }
    ImGui::TextColored(kMuted, "Enter / F12: take photo    H: hide this panel    Esc: back to settings");
    ImGui::TextColored(kMuted, "Gamepad: sticks move / look, LT / RT down / up, A photo, X orbit, Y hide, B back");
    ImGui::PopTextWrapPos();
    ImGui::Separator();
    if (ImGui::BeginTable("##photoform", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("l", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
        auto label = [](const char* t) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(t);
            ImGui::TableSetColumnIndex(1);
            ImGui::SetNextItemWidth(-FLT_MIN);
        };
        label("Field of view");
        {
            const float aspect = 4.0f / 3.0f * WideFactor();
            auto toH = [&](float v) { return 2.0f * atanf(tanf(v * 0.5f * kPi / 180.0f) * aspect) * 180.0f / kPi; };
            auto toV = [&](float h) { return 2.0f * atanf(tanf(h * 0.5f * kPi / 180.0f) / aspect) * 180.0f / kPi; };
            float h = toH(photo::fov);
            if (ImGui::SliderFloat("##pfov", &h, toH(20.0f), toH(kMaxVFov), "%.0f\xc2\xb0")) photo::fov = toV(floorf(h + 0.5f));
        }
        label("Camera speed");
        ImGui::SliderFloat("##pspeed", &g_photoSpeed, 10.0f, 2000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
        label("Orbit the Slave");
        {
            bool orbit = photo::Orbiting();
            if (ImGui::Checkbox("##porbit", &orbit)) photo::SetOrbit(orbit);
        }
        label("Mouse look");
        {
            bool lock = g_lookLock;
            if (ImGui::Checkbox("##plock", &lock)) SetLookLock(lock);
            ImGui::SameLine();
            ImGui::TextColored(kMuted, "without holding a button");
        }
        label("Hide HUD");
        ImGui::Checkbox("##phud", &photo::hideHud);
        label("Screen filter");
        ImGui::Checkbox("##pfilter", &photo::filter);
        ImGui::EndTable();
    }
    if (ImGui::Button("Take photo")) photo::RequestShot();
    ImGui::SameLine();
    if (ImGui::Button("Reset camera")) photo::Reset();
    ImGui::SameLine();
    if (ImGui::Button("Open folder")) OpenScreenshotFolder();
    if (ImGui::IsItemHovered()) {
        char dir[MAX_PATH];
        ScreenshotDir(dir, sizeof dir);
        ImGui::SetTooltip("Photos are saved to %s", dir);
    }
    ImGui::SameLine();
    if (ImGui::Button("Back")) {
        ImGui::End();
        ExitPhoto();
        return;
    }
    ImGui::End();
}

// Corner brackets around the aim assist target (green; red when locked on).
void DrawAimMarker(int outW, int outH, float sx, float sy, float size, bool locked) {
    float vHalf = (g_cfg.fov > 0.0f ? g_cfg.fov : kDefaultVFov) * 0.5f * kPi / 180.0f;
    float focal = outH * 0.5f / tanf(vHalf);
    ImVec2 c(outW * 0.5f + sx * focal, outH * 0.5f - sy * focal);
    float r = std::max(size * focal * 1.15f, 18.0f * g_scale);
    float len = r * 0.45f, th = 2.5f * g_scale;
    ImU32 col = locked ? IM_COL32(235, 70, 55, 230) : IM_COL32(120, 230, 90, 200);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    for (int i = 0; i < 4; ++i) {
        float dx = (i & 1) ? 1.0f : -1.0f, dy = (i & 2) ? 1.0f : -1.0f;
        ImVec2 corner(c.x + dx * r, c.y + dy * r);
        dl->AddLine(corner, ImVec2(corner.x - dx * len, corner.y), col, th);
        dl->AddLine(corner, ImVec2(corner.x, corner.y - dy * len), col, th);
    }
}

void DrawPanel(int outW, int outH, float* gamma, bool inMenu) {
    ImGuiIO& io = ImGui::GetIO();
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 150));
    ImVec2 size(std::min(1500.0f * g_scale, outW * 0.94f), std::min(780.0f * g_scale, outH * 0.92f));
    ImGui::SetNextWindowPos(ImVec2(outW * 0.5f, outH * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    ImGui::Begin("##szoverlay", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    // header
    ImGui::PushFont(g_title, g_title->LegacySize);
    ImGui::TextColored(kAccent, "SLAVE ZERO");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(kMuted, "  settings%s", g_paused ? "   (game paused)" : "");
    {
        char keyName[8];
        snprintf(keyName, sizeof keyName, "F%d", g_cfg.overlayKey - VK_F1 + 1);
        char hint[64];
        snprintf(hint, sizeof hint, "%s / Esc  close", keyName);
        float w = ImGui::CalcTextSize(hint).x;
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - w);
        ImGui::TextColored(kMuted, "%s", hint);
    }
    ImGui::Separator();

    // body: settings on the left, description on the right
    float footerH = ImGui::GetFrameHeightWithSpacing() * 2.0f + ImGui::GetStyle().ItemSpacing.y * 2;
    float bodyH = ImGui::GetContentRegionAvail().y - footerH;
    float helpW = ImGui::GetContentRegionAvail().x * 0.34f;
    g_help = nullptr;
    ImGui::BeginChild("##settings", ImVec2(ImGui::GetContentRegionAvail().x - helpW - ImGui::GetStyle().ItemSpacing.x, bodyH),
                      ImGuiChildFlags_NavFlattened);
    if (ImGui::BeginTabBar("##tabs")) {
        // tests: SZM_TEST_TAB=<tab name> selects that tab the first time the panel opens
        static char testTab[32] = "?";
        if (testTab[0] == '?' && !GetEnvironmentVariableA("SZM_TEST_TAB", testTab, sizeof testTab)) testTab[0] = 0;
        auto tab = [&](const char* name) {
            ImGuiTabItemFlags f = 0;
            if (testTab[0] && strcmp(testTab, name) == 0) { f = ImGuiTabItemFlags_SetSelected; testTab[0] = 0; }
            return ImGui::BeginTabItem(name, nullptr, f);
        };
        if (tab("Display")) { DrawDisplay(); ImGui::EndTabItem(); }
        if (tab("Graphics")) { DrawGraphics(gamma); ImGui::EndTabItem(); }
        if (tab("Screen filter")) { DrawFilter(); ImGui::EndTabItem(); }
        if (tab("Gamepad")) { DrawGamepadTab(); ImGui::EndTabItem(); }
        if (tab("Menu & launcher")) { DrawOverlayTab(); ImGui::EndTabItem(); }
        ImGui::EndTabBar();
    }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##help", ImVec2(helpW, bodyH), ImGuiChildFlags_Borders);
    if (g_help) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(g_help);
        ImGui::PopTextWrapPos();
    } else {
        ImGui::TextColored(kMuted, "Point at a setting to see what it does.");
    }
    ImGui::Dummy(ImVec2(0, 10 * g_scale));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kMuted, "Changes are saved as you make them and apply at once.");
    ImGui::TextColored(kWarn, "* applies when the game restarts.");
    ImGui::PopTextWrapPos();
    ImGui::EndChild();

    // footer
    ImGui::Separator();
    bool pending = RestartPending();
    if (pending) ImGui::TextColored(kWarn, "Restart the game to apply the changes marked *.");
    else ImGui::TextColored(kMuted, inMenu ? "Restarting returns to the main menu." : "Restarting returns to the main menu; save your progress first.");
    if (ImGui::Button("Resume")) SetOpen(false);
    ImGui::SameLine();
    ImGui::BeginDisabled(!photo::Available() || !g_canPause);
    if (ImGui::Button("Photo mode")) {
        ImGui::EndDisabled();
        ImGui::End();
        EnterPhoto();
        return;
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip(photo::Available() ? "Freeze the game and move a free camera around to take pictures."
                                             : "Available during a mission.");
    ImGui::SameLine();
    if (pending) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.45f, 0.36f, 0.08f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.62f, 0.49f, 0.12f, 1.0f));
    }
    if (ImGui::Button("Restart game")) RestartGame();
    if (pending) ImGui::PopStyleColor(2);
    if (g_viaLauncher && !g_viaRecompLauncher) {  // RecompLauncher's own window is the launcher there
        ImGui::SameLine();
        if (ImGui::Button("Open launcher")) {
            TouchFlag("szmodern.launcher");
            ExitGame();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Quit game")) ExitGame();
    ImGui::End();

    // Esc or gamepad B (with nothing being edited) closes the menu
    bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
    if (!popup && !ImGui::IsAnyItemActive() &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        SetOpen(false);
}

void DrawHint(int outW, int outH) {
    char text[64];
    snprintf(text, sizeof text, "F%d   Settings", g_cfg.overlayKey - VK_F1 + 1);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImVec2 ts = ImGui::CalcTextSize(text);
    float pad = 14 * g_scale;
    ImVec2 p0(outW * 0.5f - ts.x * 0.5f - pad, outH - ts.y - pad * 2 - 40 * g_scale);
    ImVec2 p1(p0.x + ts.x + pad * 2, p0.y + ts.y + pad * 1.4f);
    dl->AddRectFilled(p0, p1, IM_COL32(8, 14, 10, 200), 18 * g_scale);
    dl->AddRect(p0, p1, IM_COL32(60, 110, 50, 200), 18 * g_scale, 0, 1.5f * g_scale);
    dl->AddText(ImVec2(p0.x + pad, p0.y + pad * 0.7f), IM_COL32(200, 235, 195, 255), text);
}

}  // namespace

// ---------------------------------------------------------------------------

void Init(HWND hwnd, ID3D11Device* dev, ID3D11DeviceContext* ctx, int outH) {
    if (g_ready) return;
    g_hwnd = hwnd;
    g_start = g_cfg;
    char env[8];
    g_viaLauncher = GetEnvironmentVariableA("SZM_LAUNCHER", env, sizeof env) > 0;
    g_viaRecompLauncher = GetEnvironmentVariableA("RECOMPLAUNCHER", env, sizeof env) > 0;
    QueryPerformanceFrequency(&g_qpcFreq);
    QueryPerformanceCounter(&g_initTime);
    g_scale = std::min(std::max(outH / 1080.0f, 1.0f), 3.0f);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.MouseDrawCursor = true;  // the renderer hides the system cursor
    ImFontConfig fc;
    fc.FontDataOwnedByAtlas = false;
    g_body = io.Fonts->AddFontFromMemoryTTF((void*)kFontExo2, (int)kFontExo2Size, 21.0f * g_scale, &fc);
    g_title = io.Fonts->AddFontFromMemoryTTF((void*)kFontOrbitron, (int)kFontOrbitronSize, 30.0f * g_scale, &fc);
    io.FontDefault = g_body;
    SetupStyle();
    if (!ImGui_ImplWin32_Init(hwnd) || !ImGui_ImplDX11_Init(dev, ctx)) {
        Log("overlay: ImGui initialisation failed");
        ImGui::DestroyContext();
        return;
    }
    for (const char* name : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"})
        if (HMODULE m = LoadLibraryA(name)) {
            g_xinput = (XInputGetStateFn)GetProcAddress(m, "XInputGetState");
            if (g_xinput) break;
        }
    HookDirectInput();
    HookGameModules();
    g_canPause = InstallPauseHook();
    g_oldProc = (WNDPROC)SetWindowLongPtrA(hwnd, GWLP_WNDPROC, (LONG_PTR)&WndProc);
    g_ready = true;
    Log("overlay ready (key F%d%s%s)", g_cfg.overlayKey - VK_F1 + 1, g_canPause ? "" : ", pause unavailable",
        g_viaLauncher ? ", started by the launcher" : "");
}

void Shutdown() {
    if (!g_ready) return;
    SetPaused(false);
    if (g_oldProc && IsWindow(g_hwnd)) SetWindowLongPtrA(g_hwnd, GWLP_WNDPROC, (LONG_PTR)g_oldProc);
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_ready = false;
    g_open = false;
}

bool IsOpen() { return g_open; }

unsigned TakeApply() {
    unsigned a = g_apply;
    g_apply = 0;
    return a;
}

void Render(ID3D11RenderTargetView* rtv, int outW, int outH, float* gamma, bool inMenu) {
    if (!g_ready) return;
    // toggle: the hotkey (edge) or Back+Start on a gamepad
    bool focused = GetForegroundWindow() == g_hwnd;
    static bool keyWas = false, padWas = false;
    bool key = focused && KeyDown(g_cfg.overlayKey);
    WORD pad = focused ? PadButtons() : 0;
    gamepad::Update(focused, InputBlocked(), inMenu);
    if (gamepad::Connected()) {  // the game loads its input plugin after we start: hook it once it is there
        static DWORD lastHook = 0;
        if (GetTickCount() - lastHook > 2000) {
            lastHook = GetTickCount();
            HookGameModules();
        }
    }
    bool chord = (pad & XINPUT_GAMEPAD_BACK) && (pad & XINPUT_GAMEPAD_START);
    if ((key && !keyWas) || (chord && !padWas)) {
        if (photo::Active()) ExitPhoto();
        else SetOpen(!g_open);
    }
    keyWas = key;
    padWas = chord;
    if (g_releaseGuard && !g_open) {
        bool held = KeyDown(VK_ESCAPE) || KeyDown(VK_RETURN) || KeyDown(VK_SPACE) || KeyDown(VK_LBUTTON) ||
                    KeyDown(VK_RBUTTON) || KeyDown(g_cfg.overlayKey) ||
                    (pad & (XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_START | XINPUT_GAMEPAD_BACK));
        if (!held) {
            g_releaseGuard = false;
            SetPaused(false);
            for (void* d : g_devices)
                if (const VtblHooks* h = HooksFor(d)) h->acquire(d);
        }
    }

    static int testFrame = -1, frameNo = 0;  // tests: SZM_TEST_RESTART=<frame> presses "Restart game"
    if (testFrame < 0) {
        char env[16];
        testFrame = GetEnvironmentVariableA("SZM_TEST_RESTART", env, sizeof env) ? atoi(env) : 0;
    }
    static int applyFrame = -1;  // tests: SZM_TEST_APPLY=<frame> changes MSAA, render scale and filtering live
    if (applyFrame < 0) {
        char env[16];
        applyFrame = GetEnvironmentVariableA("SZM_TEST_APPLY", env, sizeof env) ? atoi(env) : 0;
    }
    static int fovFrame = -1;  // tests: SZM_TEST_FOV=<frame>:<vertical degrees> changes the field of view live
    static float fovValue = 0.0f;
    if (fovFrame < 0) {
        char env[32];
        fovFrame = GetEnvironmentVariableA("SZM_TEST_FOV", env, sizeof env) ? atoi(env) : 0;
        if (const char* colon = strchr(env, ':'); fovFrame > 0 && colon) fovValue = (float)atof(colon + 1);
    }
    // tests: SZM_TEST_PHOTO=<frame>:<forward>:<yaw degrees>[:<up>] enters photo mode, moves the
    // camera and takes a photo 20 frames later, then leaves at +40 (SZM_TEST_ORBIT=1: in orbit mode)
    static int photoFrame = -1;
    static float photoArgs[3] = {};
    if (photoFrame < 0) {
        char env[64];
        photoFrame = GetEnvironmentVariableA("SZM_TEST_PHOTO", env, sizeof env) ? atoi(env) : 0;
        const char* c = env;
        for (int i = 0; photoFrame > 0 && i < 3 && (c = strchr(c, ':')); ++i) photoArgs[i] = (float)atof(++c);
    }
    if (photoFrame > 0 && frameNo + 1 == photoFrame) {
        EnterPhoto();
        if (GetEnvironmentVariableA("SZM_TEST_ORBIT", nullptr, 0)) photo::SetOrbit(true);
        photo::Move(photoArgs[0], 0, photoArgs[2]);
        photo::Look(photoArgs[1] * kPi / 180.0f, 0);
    }
    if (photoFrame > 0 && frameNo + 1 == photoFrame + 20) photo::RequestShot();
    if (photoFrame > 0 && frameNo + 1 == photoFrame + 40) { ExitPhoto(); SetOpen(false); }
    ++frameNo;
    if (fovFrame > 0 && frameNo == fovFrame) {
        g_cfg.fov = fovValue;
        g_apply |= ApplyFov;
    }
    if (testFrame > 0 && frameNo == testFrame) RestartGame();
    if (applyFrame > 0 && frameNo == applyFrame) {
        g_cfg.msaa = 2;
        g_cfg.renderScale = 1.5f;
        g_cfg.anisotropy = 4;
        g_apply |= ApplyTargets | ApplySamplers;
    }

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double since = double(now.QuadPart - g_initTime.QuadPart) / g_qpcFreq.QuadPart;
    bool photoMode = photo::Active();
    if (photoMode) {
        UpdatePhotoCamera(focused);
        PhotoActions(focused);
        photoMode = photo::Active();
    }
    bool hint = g_cfg.overlayHint && !g_open && !photoMode && since > 1.0 && since < 9.0;
    float mx, my, msize;
    bool mlocked;
    bool marker = !g_open && !photoMode && gamepad::AimMarker(&mx, &my, &msize, &mlocked);
    static int aimDebug = -1;  // SZM_AIM_DEBUG: label every enemy candidate on screen
    if (aimDebug < 0) aimDebug = GetEnvironmentVariableA("SZM_AIM_DEBUG", nullptr, 0) ? 1 : 0;
    if (!g_open && !hint && !photoMode && !marker && !aimDebug) return;

    g_changed = false;
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    ImGui::GetIO().MouseDrawCursor = g_open || (photoMode && g_photoPanel && !g_looking);
    if (marker) DrawAimMarker(outW, outH, mx, my, msize, mlocked);
    if (aimDebug && !g_open && !photoMode) {
        aim::Target list[48];
        int n = aim::FindTargets(list, 48, 1.4f, false);
        float vHalf = (g_cfg.fov > 0.0f ? g_cfg.fov : kDefaultVFov) * 0.5f * kPi / 180.0f;
        float focal = outH * 0.5f / tanf(vHalf);
        for (int i = 0; i < n; ++i) {
            ImVec2 c(outW * 0.5f + list[i].sx * focal, outH * 0.5f - list[i].sy * focal);
            char label[96];
            snprintf(label, sizeof label, "%s %x/%x %s %.0f", list[i].name, list[i].flags, list[i].instFlags,
                     list[i].visible ? "vis" : "hid", list[i].dist);
            ImU32 col = list[i].visible ? IM_COL32(120, 255, 120, 255) : IM_COL32(255, 200, 80, 255);
            ImGui::GetForegroundDrawList()->AddCircle(c, 10.0f * g_scale, col, 0, 2.0f);
            ImGui::GetForegroundDrawList()->AddText(ImVec2(c.x + 12 * g_scale, c.y - 10 * g_scale), col, label);
        }
    }
    if (g_open) DrawPanel(outW, outH, gamma, inMenu);
    else if (photo::Active()) DrawPhotoUi(outW, outH);
    else DrawHint(outW, outH);
    ImGui::Render();
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Device* dev = nullptr;
    rtv->GetDevice(&dev);
    dev->GetImmediateContext(&ctx);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    ctx->Release();
    dev->Release();
    if (g_changed || g_apply) SaveConfig();
}

}  // namespace overlay

// rundll32 entry: waits for the given game process to exit, then starts the game again.
extern "C" __declspec(dllexport) void CALLBACK SzmRestartGame(HWND, HINSTANCE, LPSTR cmdLine, int) {
    DWORD pid = (DWORD)strtoul(cmdLine ? cmdLine : "0", nullptr, 10);
    if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
        WaitForSingleObject(h, 20000);
        CloseHandle(h);
    }
    char exe[MAX_PATH];
    snprintf(exe, sizeof exe, "%s\\SlaveZero.exe", g_gameDir);
    STARTUPINFOA si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    char cmd[MAX_PATH + 4];
    snprintf(cmd, sizeof cmd, "\"%s\"", exe);
    if (CreateProcessA(exe, cmd, nullptr, nullptr, FALSE, 0, nullptr, g_gameDir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}
