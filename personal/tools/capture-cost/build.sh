#!/bin/sh
# Builds the program and its tests into a folder: build.sh <folder>
set -eu
cd "$(dirname "$0")"
mkdir -p "$1"
cc -O2 -Wall -Wextra -Werror test/trim-test.c trim.c -lz -o "$1/trim-test"
cc -O2 -Wall -Wextra -Werror test/shots-test.c shots.c -o "$1/shots-test"
[ "$(uname)" = Darwin ] || exit 0
clang -O2 -Wall -fobjc-arc -mmacosx-version-min=14.0 capture-cost.m shots.c trim.c -lz -o "$1/capture-cost" \
  -framework AppKit -framework ScreenCaptureKit -framework CoreMedia -framework CoreVideo \
  -framework CoreGraphics -framework QuartzCore
