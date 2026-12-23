#!/bin/sh
# Fetch and build Blua's pinned LuaJIT 2.1 runtime for v0.1 (Linux x86_64 dev).
#
# The archive is always built with GC64 + CHECKHOOK:
#   - GC64 keeps pointer payloads 64-bit and makes lightuserdata/handles sane.
#   - CHECKHOOK lets count hooks interrupt compiled JIT traces (deadlines).
#
# Output (ignored by git):
#   vendor/luajit/src/*.h and libluajit.a
#   vendor/luajit/lib/libblua_luajit.a
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
CACHE="${BLUA_LUAJIT_CACHE:-/tmp/opencode/blua-cache}"
OUT="$ROOT/vendor/luajit"
JIT_REV=b82d612fe6d4d9901e63cb9fb9d7ddd201b03180
JIT_URL="https://github.com/LuaJIT/LuaJIT/archive/${JIT_REV}.tar.gz"
JIT_SHA=f3d3ac2702e8fac5e7db30d8ac8092e5180113f769d6f5ae0ac88d1f79c2ae9e
TARBALL="$CACHE/luajit-$JIT_REV.tar.gz"

CC_BIN="${CC:-clang}"
if ! command -v "$CC_BIN" >/dev/null 2>&1; then
    echo "blua: C compiler '$CC_BIN' not found (needs Clang 16+)" >&2
    exit 1
fi

mkdir -p "$CACHE"
if [ ! -f "$TARBALL" ]; then
    curl -fsSL "$JIT_URL" -o "$TARBALL"
fi

got=$(sha256sum "$TARBALL" | awk '{print $1}')
if [ "$got" != "$JIT_SHA" ]; then
    echo "blua: LuaJIT tarball sha256 mismatch: $got != $JIT_SHA" >&2
    exit 1
fi

rm -rf "$OUT"
mkdir -p "$OUT" "$OUT/lib"
tar -xzf "$TARBALL" -C "$OUT" --strip-components=1

make -s -C "$OUT/src" \
    HOST_CC="$CC_BIN" CC="$CC_BIN" \
    XCFLAGS="-DLUAJIT_ENABLE_GC64 -DLUAJIT_ENABLE_CHECKHOOK" \
    -j4 libluajit.a

cp "$OUT/src/libluajit.a" "$OUT/lib/libblua_luajit.a"

cat > "$OUT/BUILD" <<EOF
luajit_rev=$JIT_REV
gc64=1
checkhook=1
cc=$CC_BIN
EOF

echo "built $OUT/lib/libblua_luajit.a (GC64 + CHECKHOOK, LuaJIT $JIT_REV)"
