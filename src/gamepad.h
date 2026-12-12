// Gamepad play (XInput). The game only knows keyboard and mouse (Scripts/wInputKBM.dll polls
// GetAsyncKeyState for keys and a DirectInput mouse for looking), so the controller is fed in
// through the overlay's input hooks: the right stick becomes mouse movement (with a response curve,
// frame-rate independent), and buttons press the keys bound to each action in szOptions.ini.
// In the game's menus the controller sends arrow keys, Enter and Esc instead.
#pragma once

namespace gamepad {

// once per frame; blocked = the overlay or photo mode has input; frontEnd = the front-end levels
// (main menu, intro), which the game runs in its "playing" mode
void Update(bool focused, bool blocked, bool frontEnd);
bool Connected();                          // a controller is connected (and gamepad play is on)
bool KeyHeld(int vk);                      // keys (and VK_LBUTTON / VK_RBUTTON / VK_MBUTTON) the pad holds
bool MouseButton(int i);                   // 0 left, 1 right, 2 middle
void TakeMouse(long* dx, long* dy);        // look movement since the previous call, in mouse counts
void ReloadBindings();                     // re-read szOptions.ini (key bindings, mouse sensitivity)
const char* Status();                      // one line for the settings panel
// The aim assist target this frame: screen position and size as tangents from the view centre.
bool AimMarker(float* sx, float* sy, float* size, bool* locked);

}  // namespace gamepad
