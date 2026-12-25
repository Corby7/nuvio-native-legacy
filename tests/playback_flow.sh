#!/bin/bash
# Failing sources, "Still watching?" and the sleep timer, over a fake pipeline.
#
#   bash tests/playback_flow.sh
set -eu
cd "$(dirname "$0")/.."
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
export NUVIO_DATA="$TMP" SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy
sources=()
for f in src/*.c; do
  case "$f" in src/main.c|src/app.c|src/video.c|src/video_mac.c|src/net.c) ;; *) sources+=("$f") ;; esac
done
if [ "$(uname)" = Darwin ]; then GL="-framework OpenGL"; else GL="-lGLESv2 -lEGL -lm -ldl"; fi
cc -std=gnu99 -g -O0 -w -Isrc $(sdl2-config --cflags) tests/playback_flow.c "${sources[@]}" \
  $(sdl2-config --libs) -lSDL2_image -lSDL2_ttf -lpthread $GL -o "$TMP/t"
"$TMP/t" > "$TMP/out" || { cat "$TMP/out"; exit 1; }
grep -E '^(ok|FAILED|--|playback_flow)' "$TMP/out"
