#!/bin/bash
# The text of the home on the way back from Settings, over a real GL context.
#
#   bash tests/screen_text.sh          (on Linux with no display: under xvfb-run)
set -eu
cd "$(dirname "$0")/.."
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
export NUVIO_DATA="$TMP" SDL_AUDIODRIVER=dummy NUVIO_NET_BLOCK="."   # no network
sources=()
for f in src/*.c; do
  case "$f" in src/main.c|src/app.c|src/video_mac.c) ;; *) sources+=("$f") ;; esac
done
if [ "$(uname)" = Darwin ]; then
  sources+=(src/video_mac.c); GL="-framework OpenGL"
else
  GL="-lcurl -lGLESv2 -lEGL -lm -ldl"
  export SDL_VIDEO_X11_FORCE_EGL=1 SDL_OPENGL_ES_DRIVER=1
fi
cc -std=gnu99 -g -O1 -w -Isrc $(sdl2-config --cflags) tests/screen_text.c "${sources[@]}" \
  $(sdl2-config --libs) -lSDL2_image -lSDL2_ttf -lpthread $GL -o "$TMP/t"
"$TMP/t" > "$TMP/out" 2>&1 || { cat "$TMP/out"; exit 1; }
grep -E '^(ok|FAILED|  |screen_text)' "$TMP/out"
