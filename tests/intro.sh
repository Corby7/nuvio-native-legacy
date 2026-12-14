#!/bin/bash
# The skip markers' rules (intro.c), the network stubbed out.
#
#   bash tests/intro.sh
set -eu
cd "$(dirname "$0")/.."
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
cc -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1 \
  tests/intro.c src/intro.c src/js.c -Isrc -Wall -Wextra -lpthread -o "$TMP/t"
"$TMP/t"
