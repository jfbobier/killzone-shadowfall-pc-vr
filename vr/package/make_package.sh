#!/usr/bin/env bash
# Builds KZSF-VR-<version>.zip from this tree's out/gow3-probe.exe (MSYS2 CLANG64 on Windows, after bash build.sh).
# usage: bash vr/package/make_package.sh <version>      (KZVR_WORK: work folder, default out/kzvr-pkg)
# The zip: vr\bin (the VR game executable, its CLANG64 DLLs, the OpenXR loader), vr\licenses, the starter, the README.
set -euo pipefail
export PATH=/clang64/bin:/usr/bin:$PATH
version=${1:?version}
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../.." && pwd)
work=${KZVR_WORK:-$src/out/kzvr-pkg}
dest=$work/KZSF-VR
[[ -f $src/out/gow3-probe.exe ]] || { echo "build first: bash build.sh" >&2; exit 1; }
[[ -f /clang64/bin/libopenxr_loader.dll ]] || { echo "need mingw-w64-clang-x86_64-openxr-sdk (pacman)" >&2; exit 1; }
rm -rf "$work"; mkdir -p "$dest/vr/bin" "$dest/vr/licenses"
cp "$src/out/gow3-probe.exe" "$dest/vr/bin/KillzoneShadowFall.exe"
ldd "$src/out/gow3-probe.exe" | awk '/\/clang64\/bin\// {print $3}' | sort -u | while read -r dll; do cp "$dll" "$dest/vr/bin/"; done
cp /clang64/bin/libopenxr_loader.dll "$dest/vr/bin/"
cp "$src/LICENSE" "$dest/vr/licenses/GPL-2.0-killzone-shadowfall-pc.txt"
cp /clang64/share/licenses/openxr-sdk/LICENSE "$dest/vr/licenses/OpenXR-SDK-LICENSE.txt"
cp "$here/Play Killzone VR.bat" "$dest/"
sed 's/$/\r/' "$here/README-VR.txt" > "$dest/README-VR.txt"
git -C "$src" log -1 --format='killzone-shadowfall-pc-vr %h' > "$dest/vr/SOURCE.txt"
sha256sum "$dest/vr/bin/KillzoneShadowFall.exe" | cut -c1-16 >> "$dest/vr/SOURCE.txt"
echo "$version" > "$dest/vr/VERSION.txt"
cd "$work" && bsdtar -a -cf "KZSF-VR-$version.zip" KZSF-VR
ls -la "$work/KZSF-VR-$version.zip"; cat "$dest/vr/SOURCE.txt"
