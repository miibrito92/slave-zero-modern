# Contributing

Ideas, bug reports and pull requests are welcome.

## Ground rules

- **No game files.** Never commit anything from Slave Zero itself: executables, DLLs, `Data/*.zip`,
  textures, the generated HD texture pack, or decompiled game code (`ref/` is git-ignored for this
  reason). Everyone needs their own copy of the game (GOG or Steam).
- Keep changes compatible with both the GOG and Steam releases. They ship the same `SlaveZero.exe`,
  and the renderer checks the bytes it hooks before patching anything.
- Linux (Proton/Wine) and Windows both matter. If you could only test one, say so in the pull request.

## Building

See [Building](README.md#building) in the README. In short:

```sh
./build.sh            # renderer: build/szmodern.dll (32-bit, llvm-mingw)
launcher/build.sh     # launchers: AppImage and .exe (embed the renderer built above)
launcher/build-linux-container.sh  # AppImage for releases (Ubuntu 22.04 container, old glibc)
```

## Where things are

| Path | What |
|---|---|
| `src/szmodern.cpp` | The Direct3D 11 renderer (the game's `hwAPI` plugin interface) |
| `src/overlay.cpp` | In-game settings menu (F10), input blocking and pause |
| `src/photo.cpp` | Photo mode camera (engine camera 0 swap), PNG capture |
| `src/gamepad.cpp` | Gamepad play: XInput fed into the game's keyboard / mouse input, aim assist |
| `src/aim.cpp` | Aim assist targets: enemies from the engine's controller tree, line of sight |
| `src/crash.cpp` | Crash report (`szModern-crash.txt` + minidump) and first-chance exception log |
| `src/shaders.h` | Scene shader and post-processing filters |
| `docs/hwapi.md` | Reverse-engineering notes: plugin interface, data layouts, hooked addresses |
| `launcher/src/` | Launcher core (`app.cpp`) and per-platform code (`platform_*.cpp`) |
| `tools/` | Install/uninstall scripts, headless test, texture-pack builder, decompiler export |

Read `docs/hwapi.md` before changing the renderer: most of its behaviour depends on offsets and
addresses recovered from the original renderers and the executable.

## Testing

The renderer can be checked without touching the screen. `tools/headless-test.sh` runs the game in a
headless gamescope session and takes screenshots:

```sh
tools/install.sh                                   # put build/szmodern.dll into the game folder
tools/headless-test.sh "<shot frames>" <exit frame> [timeout] ["frame:vkhex[:hold],..."]
# e.g. reach Mission 1 and screenshot it:
tools/headless-test.sh "1250" 1300 240 "100:1b,300:0d,750:0d,900:0d,1000:25,1100:0d"
```

Environment switches understood by the renderer (tests only): `SZM_SHOTS` (frames, or `start-end/step`), `SZM_EXIT`, `SZM_KEYS`,
`SZM_LOGTEX`, `SZM_TEST_RESTART`, `SZM_TEST_APPLY`, `SZM_TEST_CRASH=<frame>`, `SZM_TEST_FOV=<frame>:<vertical degrees>`, `SZM_TEST_PHOTO=<frame>:<forward>:<yaw degrees>[:<up>]` (plus `SZM_TEST_ORBIT=1` to orbit the Slave), `SZM_TEST_PAD="<from>-<to>:<buttons hex>:<lx>:<ly>:<rx>:<ry>:<lt>:<rt>;..."` (a simulated controller; logs where the camera looks), `SZM_TEST_TAB=<tab name>`, `SZM_TEST_ENEMY=<script name>` (treat e.g. `ztraffic` as enemies for aim assist tests), `SZM_TEST_TELEPORT=<frame>:<x>:<y>:<z>` (Mission 1 enemies are near `1000:-1900:300`), `SZM_AIM_DEBUG` (labels every enemy candidate on screen), `SZM_AIM_LOG` (logs the enemies around when LT is pressed; also useful from players). The launcher has `SZL_SHOT`,
`SZL_TAB`, `SZL_SCALE`, `SZL_REPORT`, `SZL_AUTOPLAY` and `SZL_CRASHDLG`. Tests rewrite `szModern.ini` in the game folder, so back it up first.

`szModern.log` next to the game records what the renderer did; please attach it to bug reports.
After a crash the renderer also writes `szModern-crash.txt` (exception, module+offset, registers, a
stack scan, loaded modules) and `szModern-crash.dmp` (open in Visual Studio or WinDbg). If the log does not
end with `process exiting normally` and no crash report exists, the process was killed or failed fast
(e.g. `0xC0000409`); then the Windows event log has the details (see the README).

## License

By contributing you agree that your contributions are licensed under the [MIT License](LICENSE).
