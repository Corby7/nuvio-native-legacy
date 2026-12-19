#!/bin/bash
# Long addon ids behind short handles (extid.c), the data folder on a temp dir.
#
#   bash tests/extid.sh
set -eu
cd "$(dirname "$0")/.."
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
cc -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1 \
  tests/extid.c src/extid.c -Isrc -Wall -Wextra -lpthread -o "$TMP/t"
mkdir "$TMP/data"
"$TMP/t" "$TMP/data"
