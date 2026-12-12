// Aim assist targets: the engine's live enemies, seen from the player's camera.
//
// Every scripted object is a "controller" in the engine's controller tree (list heads at
// 0x4e2e58 + n * 0x68, head 10 holds them all; nodes are [parent, first child, next sibling]).
// A controller's +0x4c is its script template, whose name is the script DLL's ("zhyena"), +0x30 its
// instance and +0x48 its flags (1: destroyed, 2 / 4: hidden or not solid,
// e.g. a wreck). Enemies are recognised by script name.
#pragma once

namespace aim {

struct Target {
    const void* ctrl;
    float yaw, pitch;  // angle from the crosshair (view centre), radians; + is right / up
    float angle;       // total angle from the crosshair
    float radius;      // the target's angular radius (from its bounding box)
    float dist;
    bool visible;      // nothing in between (Track only; FindTargets returns visible targets)
};

// Enemies in front of the camera within `maxAngle` radians of the crosshair, range and line of
// sight, nearest to the crosshair first. Returns the count (at most `max`).
int FindTargets(Target* out, int max, float maxAngle);
// Re-evaluates one target: false when it is gone, destroyed, out of range or behind the camera;
// `visible` tells whether something is in the way.
bool Track(const void* ctrl, Target* out);

}  // namespace aim
