// Photo mode (see photo.h).
//
// Camera layout (camera 0 at 0x4e28c0, floats): [0..15] a 4x4 matrix whose columns 0, 1, 2 are the
// camera's right, up and forward vectors and whose [12..14] is the position; [18] is the map region
// the camera is in (used for visibility). Position is world x, y, z with z up; the rotation columns
// are in the engine's y-up order (world x, z, y). Worked out from the game's own chase camera.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "photo.h"

#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <vector>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBIW_WINDOWS_UTF8
#include "stb_image_write.h"

#include "config.h"

namespace photo {

bool hideHud = true;
bool filter = false;
float fov = kDefaultVFov;

namespace {

const uintptr_t kCamera0 = 0x4e28c0;
const uintptr_t kGetRegionAtPoint = 0x43b690;
const uintptr_t kGameMode = 0x4dbc0c;  // 2 = playing
const int kCameraFloats = 23, kRegion = 18;

bool g_active = false;
float g_pos[3], g_yaw = 0, g_pitch = 0;
float g_startPos[3], g_startYaw = 0, g_startPitch = 0;
int g_region = 0;
float g_saved[kCameraFloats];
bool g_savedValid = false;
volatile LONG g_shotRequested = 0;
char g_lastSaved[MAX_PATH] = "";
volatile double g_lastSavedTime = 0;
volatile LONG g_saving = 0;

float* Camera0() { return (float*)kCamera0; }

double Now() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / freq.QuadPart;
}

// Camera axes in the engine's rotation order (x, up, depth).
void Axes(float fwd[3], float right[3], float up[3]) {
    float sy = sinf(g_yaw), cy = cosf(g_yaw), sp = sinf(g_pitch), cp = cosf(g_pitch);
    fwd[0] = sy * cp; fwd[1] = sp; fwd[2] = cy * cp;
    right[0] = cy; right[1] = 0; right[2] = -sy;
    up[0] = fwd[1] * right[2] - fwd[2] * right[1];
    up[1] = fwd[2] * right[0] - fwd[0] * right[2];
    up[2] = fwd[0] * right[1] - fwd[1] * right[0];
}

}  // namespace

bool Available() { return ExeKnown() && *(const int*)kGameMode == 2; }
bool Active() { return g_active; }

void Start() {
    if (g_active || !Available()) return;
    const float* c = Camera0();
    g_pos[0] = c[12]; g_pos[1] = c[13]; g_pos[2] = c[14];
    g_yaw = atan2f(c[2], c[10]);
    g_pitch = asinf(fminf(fmaxf(c[6], -1.0f), 1.0f));
    memcpy(g_startPos, g_pos, sizeof g_pos);
    g_startYaw = g_yaw;
    g_startPitch = g_pitch;
    memcpy(&g_region, &c[kRegion], sizeof g_region);
    fov = g_cfg.fov > 0.0f ? g_cfg.fov : kDefaultVFov;
    g_active = true;
    Log("photo mode on (camera at %.0f %.0f %.0f)", g_pos[0], g_pos[1], g_pos[2]);
}

void Stop() {
    if (!g_active) return;
    g_active = false;
    Log("photo mode off");
}

void Reset() {
    memcpy(g_pos, g_startPos, sizeof g_pos);
    g_yaw = g_startYaw;
    g_pitch = g_startPitch;
}

void Move(float forward, float right, float up) {
    float f[3], r[3], u[3];
    Axes(f, r, u);
    // rotation order (x, up, depth) -> world (x, y, z-up)
    g_pos[0] += f[0] * forward + r[0] * right;
    g_pos[1] += f[2] * forward + r[2] * right;
    g_pos[2] += f[1] * forward + r[1] * right + up;
}

void Look(float yaw, float pitch) {
    g_yaw = fmodf(g_yaw + yaw, 6.2831853f);
    g_pitch = fminf(fmaxf(g_pitch + pitch, -1.55f), 1.55f);
}

void BeginFrame() {
    if (!g_active) return;
    float* c = Camera0();
    if (!g_savedValid) {  // the game's camera, put back in EndFrame
        memcpy(g_saved, c, sizeof g_saved);
        g_savedValid = true;
    }
    float f[3], r[3], u[3];
    Axes(f, r, u);
    c[0] = r[0]; c[4] = r[1]; c[8] = r[2];
    c[1] = u[0]; c[5] = u[1]; c[9] = u[2];
    c[2] = f[0]; c[6] = f[1]; c[10] = f[2];
    c[3] = c[7] = c[11] = 0.0f;
    c[12] = g_pos[0]; c[13] = g_pos[1]; c[14] = g_pos[2];
    c[15] = 1.0f;
    // visibility comes from the region the camera is in; outside the map keep the last one
    int region = ((int(__cdecl*)(float, float, float))kGetRegionAtPoint)(g_pos[0], g_pos[1], g_pos[2]);
    if (region) g_region = region;
    memcpy(&c[kRegion], &g_region, sizeof g_region);
}

void EndFrame() {
    if (!g_savedValid) return;
    memcpy(Camera0(), g_saved, sizeof g_saved);
    g_savedValid = false;
}

void RequestShot() { InterlockedExchange(&g_shotRequested, 1); }
bool TakeShotRequest() { return InterlockedExchange(&g_shotRequested, 0) != 0; }

namespace {
struct ShotJob {
    std::vector<unsigned char> rgba;
    int w, h;
    char path[MAX_PATH];
    char name[64];
};
DWORD WINAPI SaveThread(LPVOID p) {
    ShotJob* job = (ShotJob*)p;
    double t0 = Now();
    // RGBA -> RGB in place (smaller file; the alpha channel is always opaque)
    unsigned char* px = job->rgba.data();
    for (size_t i = 0, n = (size_t)job->w * job->h; i < n; ++i) {
        px[i * 3 + 0] = px[i * 4 + 0];
        px[i * 3 + 1] = px[i * 4 + 1];
        px[i * 3 + 2] = px[i * 4 + 2];
    }
    if (stbi_write_png(job->path, job->w, job->h, 3, px, job->w * 3)) {
        snprintf(g_lastSaved, sizeof g_lastSaved, "%s", job->name);
        g_lastSavedTime = Now();
        Log("photo saved: %s (%dx%d, %.1f s)", job->path, job->w, job->h, Now() - t0);
    } else {
        Log("photo: could not write %s", job->path);
    }
    delete job;
    InterlockedDecrement(&g_saving);
    return 0;
}
}  // namespace

void SaveShot(const unsigned char* rgba, int width, int height) {
    ShotJob* job = new ShotJob;
    job->rgba.assign(rgba, rgba + (size_t)width * height * 4);
    job->w = width;
    job->h = height;
    char dir[MAX_PATH];
    snprintf(dir, sizeof dir, "%s\\screenshots", g_gameDir);
    CreateDirectoryA(dir, nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    snprintf(job->name, sizeof job->name, "SlaveZero_%04d-%02d-%02d_%02d-%02d-%02d.png", t.wYear, t.wMonth, t.wDay,
             t.wHour, t.wMinute, t.wSecond);
    snprintf(job->path, sizeof job->path, "%s\\%s", dir, job->name);
    // two photos in the same second get a suffix
    for (int i = 2; GetFileAttributesA(job->path) != INVALID_FILE_ATTRIBUTES && i < 100; ++i) {
        snprintf(job->name, sizeof job->name, "SlaveZero_%04d-%02d-%02d_%02d-%02d-%02d_%d.png", t.wYear, t.wMonth,
                 t.wDay, t.wHour, t.wMinute, t.wSecond, i);
        snprintf(job->path, sizeof job->path, "%s\\%s", dir, job->name);
    }
    InterlockedIncrement(&g_saving);
    if (HANDLE th = CreateThread(nullptr, 0, &SaveThread, job, 0, nullptr)) CloseHandle(th);
    else SaveThread(job);
}

const char* LastSaved() { return g_lastSaved; }
double SinceSaved() { return g_lastSavedTime > 0 ? Now() - g_lastSavedTime : 1e9; }
bool Saving() { return g_saving > 0; }

}  // namespace photo
