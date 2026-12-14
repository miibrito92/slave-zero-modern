// Fixes for bugs in the original game (see fixes.h).
#define WIN32_LEAN_AND_MEAN
#include "fixes.h"

#include <windows.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "config.h"

namespace fixes {
namespace {

bool PatchImport(HMODULE mod, const char* dll, const char* fn, void* hook, void** original) {
    uint8_t* base = (uint8_t*)mod;
    auto* dos = (IMAGE_DOS_HEADER*)base;
    if (!mod || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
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
            if (original && !*original) *original = (void*)iat->u1.Function;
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

// ---------------------------------------------------------------------------
// wHud.dll: the prologue and credits text files.
// It builds "<game folder>\<file>" with sprintf("%s\\%s") into a 64-byte stack buffer, so a long
// install path plus a translated file name ("GermanPrologue.txt") overruns it and the game crashes
// on the intro (the return address becomes ".txt"). When the path would not fit, only the file
// name goes into the buffer and fopen opens the full path, which we keep.
// ---------------------------------------------------------------------------
const size_t kHudPathBuffer = 64;
char g_longPath[MAX_PATH * 2];
char g_shortName[kHudPathBuffer];
typedef FILE*(__cdecl* FopenFn)(const char*, const char*);
FopenFn g_fopen = nullptr;  // wHud's own (msvcrt) fopen: its FILE* goes back to msvcrt's fgets

int __cdecl HudSprintf(char* out, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n >= (int)sizeof buf) n = sizeof buf - 1;
    if (strcmp(fmt, "%s\\%s") == 0 && (size_t)n >= kHudPathBuffer) {
        const char* name = strrchr(buf, '\\') + 1;
        if (strlen(name) < kHudPathBuffer) {
            snprintf(g_longPath, sizeof g_longPath, "%s", buf);
            snprintf(g_shortName, sizeof g_shortName, "%s", name);
            static bool logged = false;
            if (!logged) {
                logged = true;
                Log("fix: wHud text file path too long for the game (%d characters), loading %s from it", n, name);
            }
            memcpy(out, g_shortName, strlen(g_shortName) + 1);
            return (int)strlen(g_shortName);
        }
    }
    memcpy(out, buf, (size_t)n + 1);  // as the game expects: no bound
    return n;
}

FILE* __cdecl HudFopen(const char* path, const char* mode) {
    if (g_shortName[0] && path && strcmp(path, g_shortName) == 0) path = g_longPath;
    return g_fopen ? g_fopen(path, mode) : nullptr;
}

void PatchHud(HMODULE hud) {
    if (!hud) return;
    PatchImport(hud, "msvcrt.dll", "fopen", (void*)&HudFopen, (void**)&g_fopen);
    if (g_fopen) PatchImport(hud, "msvcrt.dll", "sprintf", (void*)&HudSprintf, nullptr);
}

bool IsHud(const char* name) {
    if (!name) return false;
    const char* base = strrchr(name, '\\');
    const char* slash = strrchr(name, '/');
    if (slash > base) base = slash;
    base = base ? base + 1 : name;
    return _stricmp(base, "wHud.dll") == 0 || _stricmp(base, "wHud") == 0;
}

// The game loads its scripts (Scripts\*.dll) per level with LoadLibraryA.
typedef HMODULE(WINAPI* LoadLibraryFn)(const char*);
LoadLibraryFn g_loadLibrary = nullptr;
HMODULE WINAPI HookLoadLibraryA(const char* name) {
    HMODULE m = g_loadLibrary ? g_loadLibrary(name) : LoadLibraryA(name);
    if (m && IsHud(name)) PatchHud(m);
    return m;
}

}  // namespace

void Install() {
    if (!ExeKnown()) return;
    PatchImport(GetModuleHandleA(nullptr), "kernel32.dll", "LoadLibraryA", (void*)&HookLoadLibraryA,
                (void**)&g_loadLibrary);
    PatchHud(GetModuleHandleA("wHud.dll"));  // already loaded
}

}  // namespace fixes
