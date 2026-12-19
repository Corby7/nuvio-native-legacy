#!/bin/bash
# Stremio player/library events for addons (addonevent.c).
#
#   bash tests/addonevent.sh
set -eu
cd "$(dirname "$0")/.."
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
cc -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1 \
  tests/addonevent.c src/addonevent.c -Isrc -Wall -Wextra -lpthread -o "$TMP/t"
"$TMP/t"
