#!/usr/bin/env bash
# Build the Linux AppImage inside an Ubuntu 22.04 container (docker or podman), so it only
# needs glibc 2.35 instead of the build host's. Release builds should use this.
#   ./build-linux-container.sh
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$here/.."
engine="$(command -v docker || command -v podman)" || { echo "needs docker or podman"; exit 1; }
tool="$HOME/.local/opt/sz-tools/appimagetool"
[ -x "$tool" ] || { echo "appimagetool not found at $tool"; exit 1; }
[ -f "$root/build/szmodern.dll" ] || "$root/build.sh"
mkdir -p "$here/build/gen"
[ -f "$here/build/gen/icon-256.png" ] || { echo "run ./build.sh linux once on the host to generate the icon"; exit 1; }

"$here/build.sh" windows  # the AppImage carries the Windows launcher for RecompLauncher
"$engine" build -t szlauncher-build "$here/docker"
"$engine" run --rm --user "$(id -u):$(id -g)" -e HOME=/tmp -e APPIMAGE_EXTRACT_AND_RUN=1 \
  -v "$root:/src" -v "$tool:/tmp/.local/opt/sz-tools/appimagetool:ro" -w /src/launcher \
  szlauncher-build ./build.sh linux
bin="$here/build/linux/slavezero-launcher"
echo "glibc needed: $(objdump -T "$bin" "$here/build/linux/AppDir/usr/lib/libSDL3.so.0" | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -1)"
