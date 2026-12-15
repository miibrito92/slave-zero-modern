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

// ---------------------------------------------------------------------------
// Saved games and stale script pointers.
// A saved game stores the script objects' memory as it is, pointers included. The boss of the last
// mission (zBoss5) keeps the name of its path animation as a pointer into its own DLL, and that
// pointer goes back to InitInternalPathFollowing when its death walk starts. Script DLLs all ask for
// 0x10000000, which MRGPlay.dll already has, so Windows puts them wherever there is room and that
// can change from one run to the next: restore the game in a run where zBoss5 landed elsewhere and
// the name points at nothing (or at another DLL), and the game crashes. A script only passes its own
// strings there, so a name that is outside the caller's DLL is moved back into it: DLLs are 64 KB
// aligned, so the low 16 bits of the address are still the offset inside the image.
// ---------------------------------------------------------------------------
const uintptr_t kInitInternalPathFollowing = 0x0042bb50;  // export 205, prologue: sub esp,0xc; push ebx; push ebp
typedef void(__cdecl* PathFollowFn)(int, float*, const char*, const char*, float, float);
PathFollowFn g_pathFollow = nullptr;  // trampoline: the 5 moved bytes, then back to the game

bool Readable(const void* p) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!p || !VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    return !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

HMODULE ModuleAt(const void* p) {
    HMODULE m = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (const char*)p, &m);
    return m;
}

// A plain string (an animation name) in one of the module's data sections.
bool IsDataString(HMODULE mod, uint32_t rva) {
    uint8_t* base = (uint8_t*)mod;
    auto* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        uint32_t size = sec->Misc.VirtualSize ? sec->Misc.VirtualSize : sec->SizeOfRawData;
        if (rva < sec->VirtualAddress || rva >= sec->VirtualAddress + size) continue;
        if (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) return false;
        const char* s = (const char*)base + rva;
        size_t left = sec->VirtualAddress + size - rva, n = 0;
        while (n < left && n < 128 && s[n] >= 0x20 && s[n] < 0x7f) ++n;
        return n > 0 && n < left && s[n] == 0;
    }
    return false;
}

const char* FixScriptString(const char* s, const void* caller) {
    HMODULE exe = GetModuleHandleA(nullptr), from = ModuleAt(caller);
    if (!from || from == exe) return s;
    if (Readable(s)) {
        HMODULE owner = ModuleAt(s);
        if (!owner || owner == from || owner == exe) return s;  // a heap, game or own string: fine
    }
    uint8_t* base = (uint8_t*)from;
    auto* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    for (uint32_t rva = (uintptr_t)s & 0xffff; rva < nt->OptionalHeader.SizeOfImage; rva += 0x10000) {
        if (!IsDataString(from, rva)) continue;
        const char* fixed = (const char*)base + rva;
        char name[MAX_PATH] = "";
        GetModuleFileNameA(from, name, sizeof name);
        const char* file = strrchr(name, '\\');
        Log("fix: stale pointer from a saved game in %s (%p), using \"%s\"", file ? file + 1 : name, (const void*)s,
            fixed);
        return fixed;
    }
    return s;
}

void __cdecl HookPathFollow(int obj, float* path, const char* instance, const char* anim, float a, float b) {
    anim = FixScriptString(anim, __builtin_return_address(0));
    g_pathFollow(obj, path, instance, anim, a, b);
}

void InstallPathFollowFix() {
    static const uint8_t kPrologue[5] = {0x83, 0xec, 0x0c, 0x53, 0x55};
    uint8_t* site = (uint8_t*)kInitInternalPathFollowing;
    if (memcmp(site, kPrologue, sizeof kPrologue) != 0) {
        Log("fix: InitInternalPathFollowing is not the expected code, saved-game pointer fix off");
        return;
    }
    auto* tramp = (uint8_t*)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return;
    memcpy(tramp, kPrologue, 5);
    tramp[5] = 0xe9;
    int32_t back = (int32_t)((site + 5) - (tramp + 10));
    memcpy(tramp + 6, &back, 4);
    g_pathFollow = (PathFollowFn)tramp;
    DWORD old;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return;
    int32_t jump = (int32_t)((uint8_t*)&HookPathFollow - (site + 5));
    site[0] = 0xe9;
    memcpy(site + 1, &jump, 4);
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
}

}  // namespace

void Install() {
    if (!ExeKnown()) return;
    InstallPathFollowFix();
    PatchImport(GetModuleHandleA(nullptr), "kernel32.dll", "LoadLibraryA", (void*)&HookLoadLibraryA,
                (void**)&g_loadLibrary);
    PatchHud(GetModuleHandleA("wHud.dll"));  // already loaded
}

}  // namespace fixes
