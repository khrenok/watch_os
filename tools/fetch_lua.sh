#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# fetch_lua.sh — one-time setup: fetch the pinned Lua 5.4.8 sources the
# swos_lua component builds against (both for the ESP32 target build
# and for the host test suite — the component is self-contained and
# never pulls a floating dependency).
#
#   bash tools/fetch_lua.sh
#
# Why a pinned tarball and not a managed component: the ESP-IDF
# registry ships Lua 5.5.x today, SWOS pins 5.4.8 (the roadmap version),
# and the host tests need the exact same sources the target links.

set -eu

VERSION=5.4.8
SHA256=4f18ddae154e793e46eeab727c59ef1c0c0c2b744e7b94219710d76f530629ae
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="$ROOT/third_party/lua-$VERSION"

if [ -f "$DEST/src/lua.h" ]; then
    echo "fetch_lua: $DEST already present — nothing to do"
    exit 0
fi

TARBALL="$ROOT/third_party/lua-$VERSION.tar.gz"
mkdir -p "$ROOT/third_party"

for url in \
    "https://www.lua.org/ftp/lua-$VERSION.tar.gz" \
    "https://github.com/lua/lua/releases/download/v$VERSION/lua-$VERSION.tar.gz"
do
    echo "fetch_lua: trying $url"
    if curl -fsSL -o "$TARBALL" "$url"; then
        break
    fi
done

echo "fetch_lua: verifying sha256"
echo "$SHA256  $TARBALL" | sha256sum -c - >/dev/null

echo "fetch_lua: unpacking into $DEST"
tar -xzf "$TARBALL" -C "$ROOT/third_party"
rm -f "$TARBALL"

[ -f "$DEST/src/lua.h" ] || { echo "fetch_lua: unpack failed" >&2; exit 1; }
echo "fetch_lua: done — third_party/lua-$VERSION ready"
