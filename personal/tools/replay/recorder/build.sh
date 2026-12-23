#!/bin/bash
# Builds "JerisLink Replay Recorder.app" into the given folder.
# SIGN_IDENTITY: a codesigning identity; without one the signature is ad hoc.
set -euo pipefail
[[ $# == 1 ]] || { echo "usage: build.sh <output folder>" >&2; exit 2; }
here="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$1"
app="$(cd "$1" && pwd)/JerisLink Replay Recorder.app"
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
/usr/bin/xcrun swiftc -O -swift-version 6 -warnings-as-errors -target arm64-apple-macos14.0 -module-name recorder \
    -o "$app/Contents/MacOS/recorder" "$here"/*.swift
cp "$here/Info.plist" "$app/Contents/Info.plist"
cp "$here/../typing.json" "$app/Contents/Resources/typing.json"
/usr/bin/codesign --force --options runtime --timestamp=none --sign "${SIGN_IDENTITY:--}" "$app"
/usr/bin/codesign --verify --strict "$app"
echo "$app"
