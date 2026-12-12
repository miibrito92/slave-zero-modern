// Photo mode: a free camera over the paused game, with the HUD hidden and PNG capture.
//
// The engine keeps its cameras at 0x4e28c0 (23 floats each, camera 0 is the player's view).
// RenderTimeslice calls hwAPI_BeginFrame before it renders the cameras, so the renderer puts
// the photo camera into camera 0 there and restores the game's own camera before presenting;
// game logic never sees the photo camera.
#pragma once

namespace photo {

bool Available();   // the exe is the known build and the game is in play (not a menu or loading)
bool Active();
void Start();       // takes over from the game's current camera
void Stop();
void Reset();       // back to where the game's camera was when photo mode started

// Free camera input. Distances are in world units (the Slave is roughly 60 units tall).
// In orbit mode the camera circles the Slave and always faces it: Look turns around it, Move's
// forward is the distance (positive comes closer), right circles sideways and up raises the point
// it looks at.
void Move(float forward, float right, float up);
void Look(float yawRadians, float pitchRadians);
void SetOrbit(bool on);  // turning it off leaves the camera where it is, as a free camera
bool Orbiting();

// Called by the renderer.
void BeginFrame();  // hwAPI_BeginFrame: install the photo camera
void EndFrame();    // before presenting: put the game's camera back

// Settings while in photo mode (not saved).
extern bool hideHud;
extern bool filter;  // keep the screen filter (scanlines, CRT...) in photos
extern float fov;    // vertical degrees used while in photo mode

// Capture: the overlay requests a photo, the renderer saves the next frame before the overlay
// is drawn on it.
void RequestShot();
bool TakeShotRequest();
void SaveShot(const unsigned char* rgba, int width, int height);  // encodes on a worker thread
const char* LastSaved();  // file name of the last photo ("" if none yet)
double SinceSaved();      // seconds since the last photo was written (huge if none)
bool Saving();            // a photo is still being encoded

}  // namespace photo
