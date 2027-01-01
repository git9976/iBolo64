#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds the parts of iDroid that run in iOS from their sources, with iDroid's own scripts, into
# _build/guest: the graphics driver, the app installer and the camera. Needs a Mac with Xcode 27.2,
# so the build on GitHub runs it; fetch-deps.ps1 takes the same parts as iDroid built them.
#
#   scripts/build-guest.sh
set -eu
cd "$(dirname "$0")/.."
commit=84de598348e94b9dc246fa59b4b42888b4da8d51 # v0.12.0, as in fetch-deps.ps1
out=$PWD/_build/guest
source=$PWD/_build/guest-source
export DEVELOPER_DIR="${DEVELOPER_DIR:-/Applications/Xcode_27.2.app/Contents/Developer}"
xcodebuild -version

rm -rf "$out" "$source"
mkdir -p "$out" "$source"
cd "$source"
git init -q
git fetch -q --depth 1 https://github.com/tiann/iDroid.git "$commit"
git checkout -q --detach FETCH_HEAD

scripts/build-camera.sh
scripts/build-installer.sh
scripts/gpu-sources.sh reims-vgpu
JOBS=$(sysctl -n hw.ncpu) scripts/build-gpu.sh bundle

cp build/camera/ISP.mediacapture build/guest-installer/idroid-installd "$out/"
cp -R build/gpu/bundle/reims-graphics.bundle "$out/"
for program in ISP.mediacapture idroid-installd reims-graphics.bundle/reims-graphics; do
  test "$(lipo -archs "$out/$program")" = arm64e
done
for part in ISP.mediacapture idroid-installd reims-graphics.bundle; do codesign --verify --strict "$out/$part"; done
ls -lR "$out"
