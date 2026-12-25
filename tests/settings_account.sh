#!/bin/bash
# Settings changed on the TV against the account's copy. No network, no window.
#
#   bash tests/settings_account.sh
set -eu
cd "$(dirname "$0")/.."
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
mkdir "$TMP/data"
sources=()
for f in src/*.c; do
  case "$f" in src/main.c|src/settings.c|src/video_mac.c) ;; *) sources+=("$f") ;; esac
done
if [ "$(uname)" = Darwin ]; then GL="-framework OpenGL"; else GL="-lGLESv2 -lEGL -lm -ldl"; fi
cc -std=gnu99 -g -O0 -w -Isrc $(sdl2-config --cflags) tests/settings_account.c "${sources[@]}" \
  $(sdl2-config --libs) -lSDL2_image -lSDL2_ttf -lpthread $GL -o "$TMP/t"
"$TMP/t" "$TMP/data"
