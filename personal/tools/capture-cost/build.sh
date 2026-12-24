#!/bin/sh
# Builds the program and its tests into a folder: build.sh <folder>
# On a Mac also "Capture Cost.app" around the same program: opened as an app, it
# has the permission to record the screen for itself, and not the terminal.
# SIGN_IDENTITY: a codesigning identity; without one the signature is ad hoc.
set -eu
cd "$(dirname "$0")"
mkdir -p "$1"
cc -O2 -Wall -Wextra -Werror test/trim-test.c trim.c -lz -o "$1/trim-test"
cc -O2 -Wall -Wextra -Werror test/shots-test.c shots.c -o "$1/shots-test"
[ "$(uname)" = Darwin ] || exit 0
clang -O2 -Wall -fobjc-arc -mmacosx-version-min=14.0 capture-cost.m shots.c trim.c -lz -o "$1/capture-cost" \
  -framework AppKit -framework ScreenCaptureKit -framework CoreMedia -framework CoreVideo \
  -framework CoreGraphics -framework QuartzCore
clang -O2 -Wall -fobjc-arc -mmacosx-version-min=14.0 displays.m -o "$1/displays" -framework Foundation -framework ApplicationServices
app="$1/Capture Cost.app"
rm -rf "$app"
mkdir -p "$app/Contents/MacOS"
cp "$1/capture-cost" "$app/Contents/MacOS/capture-cost"
cp Info.plist "$app/Contents/Info.plist"
codesign --force --options runtime --timestamp=none --sign "${SIGN_IDENTITY:--}" "$app"
codesign --verify --strict "$app"
