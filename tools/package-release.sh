#!/usr/bin/env bash
# Build everything and collect a release's files in build/release-v<version>/.
#   tools/package-release.sh 0.2.0
# Files:
#   szmodern.dll                                 the renderer alone, for manual installs
#   SlaveZero-Launcher.exe                       Windows launcher
#   SlaveZero-Launcher-x86_64.AppImage           Linux launcher (built in the container); carries
#                                                recomplauncher.json and the Windows launcher at its root
#   SlaveZero-Modern-v<version>-Windows-x64.zip  for RecompLauncher on Windows: the launcher and
#                                                recomplauncher.json at the top
#   SHA256SUMS.txt
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
ver="${1:?usage: tools/package-release.sh <version, like 0.2.0>}"
ver="${ver#v}"
out="$here/build/release-v$ver"
python3 -I -c 'import json, sys; json.load(open(sys.argv[1]))' "$here/recomplauncher.json"

"$here/build.sh"
"$here/launcher/build-linux-container.sh"  # also builds the Windows launcher first

lb="$here/launcher/build"
[ -f "$lb/linux/AppDir/recomplauncher.json" ] && [ -f "$lb/linux/AppDir/SlaveZero-Launcher.exe" ] ||
  { echo "the AppImage is missing recomplauncher.json or SlaveZero-Launcher.exe"; exit 1; }

rm -rf "$out"
mkdir -p "$out"
cp "$here/build/szmodern.dll" "$lb/SlaveZero-Launcher.exe" "$lb/SlaveZero-Launcher-x86_64.AppImage" "$out/"
python3 -I - "$out/SlaveZero-Modern-v$ver-Windows-x64.zip" "$lb/SlaveZero-Launcher.exe" "$here/recomplauncher.json" <<'EOF'
import sys, zipfile, os
with zipfile.ZipFile(sys.argv[1], "w", zipfile.ZIP_DEFLATED) as z:
    for f in sys.argv[2:]:
        z.write(f, os.path.basename(f))
EOF
(cd "$out" && sha256sum szmodern.dll SlaveZero-Launcher.exe SlaveZero-Launcher-x86_64.AppImage \
  "SlaveZero-Modern-v$ver-Windows-x64.zip" > SHA256SUMS.txt)
ls -la "$out"
