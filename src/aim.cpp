// Aim assist targets (see aim.h).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "aim.h"

#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include "config.h"

namespace aim {
namespace {

const uintptr_t kListAll = 0x4e2e58 + 10 * 0x68;  // controller tree with every controller
const uintptr_t kGetCamera = 0x40cac0;            // float* camera matrix (see photo.cpp)
const uintptr_t kGetBoundingBox = 0x4062a0;       // (ctrl, float[6])
const uintptr_t kClearLine = 0x423bd0;            // bool (from[3], to[3]): nothing in between
const uintptr_t kGetRegionAtPoint = 0x43b690;     // region (x, y, z)
const uintptr_t kInCameraPVS = 0x40cbf0;          // bool (region): a camera can see that region
const float kRange = 3000.0f;                     // world units (the Slave is ~60 tall)
// the camera circles the Slave about 80 units back: things this close to it can't be centred
const float kMinDist = 120.0f;

// Script names of the enemies (the game's z*.dll units, by name).
const char* const kEnemies[] = {
    "zapc",        "zarbiter",    "zblackwidow", "zbloodknight", "zboss1",       "zboss1ceiling",
    "zboss2",      "zboss3",      "zboss4",      "zboss5",       "zcommando",    "zcruiser",
    "zcyclone",    "zdropship",   "zembryo",     "zfetus",       "zfirefly",     "zghostspider",
    "zhover",      "zhyena",      "zironroar",   "zjammer",      "zmanta",       "zmortar",
    "zpiranha",    "zraider",     "zsentinel1",  "zshiva",       "zstonedog",
    "ztank",       "ztitan",      "zturret",     "zumberknight", "zwalker",      "zwolfspider",
    "zzeppelin",
};

bool Readable(const void* p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    return p && VirtualQuery(p, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
           !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
           (const char*)p + n <= (const char*)mbi.BaseAddress + mbi.RegionSize;
}

// The tree is the engine's own and is walked without checks, like the engine does.
// Templates are few and live as long as the level: cache "is this template an enemy".
struct TplCache { const void* tpl; bool enemy; };
TplCache g_tpl[128];
int g_tplCount = 0;

bool IsEnemyTemplate(const unsigned char* tpl) {
    for (int i = 0; i < g_tplCount; ++i)
        if (g_tpl[i].tpl == tpl) return g_tpl[i].enemy;
    bool enemy = false;
    {
        char name[33];
        memcpy(name, tpl, 32);
        name[32] = 0;
        for (const char* e : kEnemies)
            if (_stricmp(name, e) == 0) enemy = true;
        // tests: SZM_TEST_ENEMY=<script name> counts that kind of object as an enemy too
        char extra[32];
        if (GetEnvironmentVariableA("SZM_TEST_ENEMY", extra, sizeof extra) && _stricmp(name, extra) == 0) enemy = true;
    }
    if (g_tplCount == 128) g_tplCount = 0;  // a new level's templates
    g_tpl[g_tplCount++] = {tpl, enemy};
    return enemy;
}

struct View {
    float pos[3], right[3], up[3], fwd[3];  // world (x, y, z-up)
};

bool GetView(View* v) {
    const float* c = ((const float*(__cdecl*)())kGetCamera)();
    if (!Readable(c, 16 * sizeof(float))) return false;
    // matrix columns are in the engine's (x, up, depth) order; world is (x, depth, up)
    v->right[0] = c[0]; v->right[1] = c[8]; v->right[2] = c[4];
    v->up[0] = c[1];    v->up[1] = c[9];    v->up[2] = c[5];
    v->fwd[0] = c[2];   v->fwd[1] = c[10];  v->fwd[2] = c[6];
    v->pos[0] = c[12];  v->pos[1] = c[13];  v->pos[2] = c[14];
    return true;
}

float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// Evaluates a live enemy controller from the view; false when it is not a valid target.
bool Evaluate(const View& v, const unsigned char* ctrl, float maxAngle, Target* t, bool needSight = true) {
    // flags: 1 destroyed; 2 and 4 are set on objects that are hidden / not solid (wrecks, objects
    // not active yet, helpers)
    if (*(const int*)(ctrl + 0x48) & 7) return false;
    const unsigned char* inst = *(const unsigned char* const*)(ctrl + 0x30);
    if (!inst) return false;
    float box[6];
    ((void(__cdecl*)(const void*, float*))kGetBoundingBox)(ctrl, box);
    float centre[3], half;
    if (box[0] == 0 && box[1] == 0 && box[2] == 0 && box[5] == 0) {  // no box: its position
        memcpy(centre, inst + 0x60, 12);
        centre[2] += 15.0f;
        half = 15.0f;
    } else {
        centre[0] = (box[0] + box[3]) * 0.5f;
        centre[1] = (box[1] + box[4]) * 0.5f;
        centre[2] = (box[2] + box[5]) * 0.5f;
        half = std::max(std::max(fabsf(box[0] - box[3]), fabsf(box[1] - box[4])), fabsf(box[5] - box[2])) * 0.5f;
        half = std::min(std::max(half, 5.0f), 200.0f);
    }
    float d[3] = {centre[0] - v.pos[0], centre[1] - v.pos[1], centre[2] - v.pos[2]};
    float z = Dot(d, v.fwd);
    if (z < 1.0f) return false;  // behind the camera
    float dist = sqrtf(Dot(d, d));
    if (dist > kRange || dist < kMinDist) return false;
    float x = Dot(d, v.right), y = Dot(d, v.up);
    t->yaw = atan2f(x, z);
    t->pitch = atan2f(y, sqrtf(x * x + z * z));
    t->angle = sqrtf(t->yaw * t->yaw + t->pitch * t->pitch);
    t->radius = atanf(half / dist);
    t->dist = dist;
    t->ctrl = ctrl;
    t->sx = x / z;
    t->sy = y / z;
    t->name = *(const char* const*)(ctrl + 0x4c);
    t->flags = *(const unsigned*)(ctrl + 0x48);
    t->instFlags = *(const unsigned*)(inst + 0xc);
    if (t->angle > maxAngle + t->radius) return false;
    // the engine only draws the map regions the camera's region can see: an enemy elsewhere is not
    // on screen even with a clear line (it may be waiting to appear)
    int region = ((int(__cdecl*)(float, float, float))kGetRegionAtPoint)(centre[0], centre[1], centre[2]);
    if (region && !((int(__cdecl*)(int))kInCameraPVS)(region)) {
        t->visible = false;
        return !needSight;
    }
    // line of sight from the camera, aimed a little short so the target itself does not block it
    float to[3] = {v.pos[0] + d[0] * 0.92f, v.pos[1] + d[1] * 0.92f, v.pos[2] + d[2] * 0.92f};
    float from[3] = {v.pos[0], v.pos[1], v.pos[2]};
    t->visible = ((bool(__cdecl*)(float*, float*))kClearLine)(from, to);
    return t->visible || !needSight;
}

}  // namespace

int FindTargets(Target* out, int max, float maxAngle, bool needSight) {
    if (!ExeKnown() || max <= 0) return 0;
    View v;
    if (!GetView(&v)) return 0;
    int n = 0, visited = 0;
    const int* head = (const int*)kListAll;
    const int* node = (const int*)head[1];
    while (node && visited++ < 8000) {
        const unsigned char* ctrl = (const unsigned char*)node;
        const unsigned char* tpl = *(const unsigned char* const*)(ctrl + 0x4c);
        Target t;
        if (tpl && IsEnemyTemplate(tpl) && Evaluate(v, ctrl, maxAngle, &t, needSight)) {
            if (n < max) out[n++] = t;
            else if (t.angle < out[max - 1].angle) out[max - 1] = t;
            std::sort(out, out + n, [](const Target& a, const Target& b) { return a.angle < b.angle; });
        }
        // depth first: child, else next sibling, else the parent's next sibling
        if (node[1]) { node = (const int*)node[1]; continue; }
        while (node && node != head && !node[2]) node = (const int*)node[0];
        if (!node || node == head) break;
        node = (const int*)node[2];
    }
    return n;
}

void LogEnemies(const char* why) {
    if (!ExeKnown()) return;
    View v;
    if (!GetView(&v)) return;
    int n = 0, shown = 0, visited = 0;
    const int* head = (const int*)kListAll;
    const int* node = (const int*)head[1];
    while (node && visited++ < 8000) {
        const unsigned char* ctrl = (const unsigned char*)node;
        const unsigned char* tpl = *(const unsigned char* const*)(ctrl + 0x4c);
        if (tpl && IsEnemyTemplate(tpl)) {
            ++n;
            const unsigned char* inst = *(const unsigned char* const*)(ctrl + 0x30);
            if (inst) {
                const float* p = (const float*)(inst + 0x60);
                float d[3] = {p[0] - v.pos[0], p[1] - v.pos[1], p[2] - v.pos[2]};
                float dist = sqrtf(Dot(d, d));
                if (dist < kRange * 1.5f && shown < 40) {
                    ++shown;
                    Target t = {};
                    bool ok = Evaluate(v, ctrl, 3.2f, &t, false);
                    Log("aim: %-12s flags %08x dist %5.0f  %s yaw %6.1f pitch %5.1f %s", (const char*)tpl,
                        *(const int*)(ctrl + 0x48), dist, ok ? "valid " : "reject", t.yaw * 57.2958f,
                        t.pitch * 57.2958f, ok ? (t.visible ? "visible" : "hidden") : "");
                }
            }
        }
        if (node[1]) { node = (const int*)node[1]; continue; }
        while (node && node != head && !node[2]) node = (const int*)node[0];
        if (!node || node == head) break;
        node = (const int*)node[2];
    }
    Log("aim: %s: %d enemies in the level, %d within %.0f units", why, n, shown, kRange * 1.5f);
}

bool Track(const void* ctrl, Target* out) {
    if (!ExeKnown() || !ctrl) return false;
    // the controller may have been freed: only accept it if it is still in the tree
    const int* head = (const int*)kListAll;
    const int* node = (const int*)head[1];
    bool found = false;
    for (int visited = 0; node && visited < 8000; ++visited) {
        if (node == ctrl) { found = true; break; }
        if (node[1]) { node = (const int*)node[1]; continue; }
        while (node && node != head && !node[2]) node = (const int*)node[0];
        if (!node || node == head) break;
        node = (const int*)node[2];
    }
    if (!found) return false;
    View v;
    return GetView(&v) && Evaluate(v, (const unsigned char*)ctrl, 3.2f, out, false);
}

}  // namespace aim
