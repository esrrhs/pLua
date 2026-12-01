#!/usr/bin/env bash
# Collect built libplua + plua converter into artifacts/plua-<name>/.
# Does not publish a GitHub Release.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
NAME="${1:-$(uname -s | tr '[:upper:]' '[:lower:]')-$(uname -m)}"
DEST="$ROOT/artifacts/plua-$NAME"
rm -rf "$DEST"
mkdir -p "$DEST"

copy_first() {
    local dest="$1"; shift
    for f in "$@"; do
        if [ -f "$f" ]; then
            cp -a "$f" "$DEST/"
            return 0
        fi
    done
    return 1
}

copy_first "$DEST" \
    "$ROOT/bin/libplua.so" \
    "$ROOT/bin/libplua.dylib" \
    "$ROOT/bin/libplua.dll" || true
# macOS builds emit both .dylib and .so
if [ -f "$ROOT/bin/libplua.dylib" ] && [ -f "$ROOT/bin/libplua.so" ]; then
    cp -a "$ROOT/bin/libplua.so" "$DEST/" 2>/dev/null || true
fi
copy_first "$DEST" "$ROOT/bin/plua" "$ROOT/bin/plua.exe" || true
for f in LICENSE README.md README_CN.md; do
    [ -f "$ROOT/$f" ] && cp -a "$ROOT/$f" "$DEST/"
done
echo "Wrote $DEST"
ls -la "$DEST"
