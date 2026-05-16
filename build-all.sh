#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
mkdir -p "$ROOT_DIR/build/linux"
mkdir -p "$ROOT_DIR/build/windows"

echo "Building Linux executable..."
cmake -S "$ROOT_DIR" -B "$ROOT_DIR/build/linux"
cmake --build "$ROOT_DIR/build/linux"

echo "Building Windows executable..."
if ! command -v x86_64-w64-mingw32-g++ >/dev/null 2>&1; then
    echo "Error: MinGW-w64 compiler not found. Install it before running build-all.sh."
    exit 1
fi

if [ -n "${SYPHON_MINGW_PREFIX:-}" ]; then
    MINGW_PREFIX="$SYPHON_MINGW_PREFIX"
elif [ -f "${HOME}/.local/x86_64-w64-mingw32/lib/pkgconfig/libssh2.pc" ]; then
    MINGW_PREFIX="${HOME}/.local/x86_64-w64-mingw32"
else
    MINGW_PREFIX="/usr/x86_64-w64-mingw32"
fi
export SYPHON_MINGW_PREFIX="$MINGW_PREFIX"
WIN_PKG_CONFIG_LIBDIR="$MINGW_PREFIX/lib/pkgconfig"
if [ -f "$WIN_PKG_CONFIG_LIBDIR/libssh2.pc" ]; then
    export PKG_CONFIG_LIBDIR="$WIN_PKG_CONFIG_LIBDIR"
    export PKG_CONFIG_SYSROOT_DIR="$MINGW_PREFIX"
    export PKG_CONFIG_ALLOW_CROSS=1
    export PKG_CONFIG_ALL_STATIC=1
else
    echo "Warning: cross-compiled libssh2 pkgconfig not found at $WIN_PKG_CONFIG_LIBDIR/libssh2.pc"
    echo "Install the cross-compiled libssh2 with ./install-cross-toolchain.sh or ensure it is available in the MinGW sysroot."
fi

cmake -S "$ROOT_DIR" -B "$ROOT_DIR/build/windows" \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT_DIR/toolchains/mingw-w64.cmake" \
    -DMINGW_PREFIX="$MINGW_PREFIX"
cmake --build "$ROOT_DIR/build/windows"

echo "Bundling Windows runtime libraries..."
WIN_EXE="$ROOT_DIR/build/windows/syphon.exe"
BUNDLE_DIR="$ROOT_DIR/build/windows/package"
ZIP_FILE="$ROOT_DIR/build/windows/syphon-windows-bundle.zip"

rm -rf "$BUNDLE_DIR"
mkdir -p "$BUNDLE_DIR"
cp "$WIN_EXE" "$BUNDLE_DIR/"

find "$ROOT_DIR/build/windows" -maxdepth 1 -type f -name '*.dll' -exec cp -t "$BUNDLE_DIR" {} +
for dll in "$BUNDLE_DIR"/*.dll; do
    echo "  - bundled $(basename "$dll")"
done

# Also copy OpenSSL runtimes from the MinGW sysroot if present
SYSROOT_BIN="$MINGW_PREFIX/bin"
SYSROOT_LIB="$MINGW_PREFIX/lib"
for pattern in libssl*.dll libcrypto*.dll; do
    for f in "$SYSROOT_BIN"/$pattern "$SYSROOT_LIB"/$pattern; do
        if [ -f "$f" ]; then
            cp -n "$f" "$BUNDLE_DIR/"
            echo "  - bundled $(basename "$f") from $(dirname "$f")"
        fi
    done
done

if command -v zip >/dev/null 2>&1; then
    (cd "$BUNDLE_DIR" && zip -r "$ZIP_FILE" .)
elif command -v python3 >/dev/null 2>&1; then
    BUNDLE_DIR="$BUNDLE_DIR" ZIP_FILE="$ZIP_FILE" python3 - <<PYTHON
import os, zipfile
root = os.getenv('BUNDLE_DIR')
zip_path = os.getenv('ZIP_FILE')
if not root or not zip_path:
    raise SystemExit('BUNDLE_DIR or ZIP_FILE not set')
with zipfile.ZipFile(zip_path, 'w', zipfile.ZIP_DEFLATED) as zf:
    for dirpath, _, filenames in os.walk(root):
        for name in filenames:
            path = os.path.join(dirpath, name)
            zf.write(path, os.path.relpath(path, root))
PYTHON
else
    echo "Warning: neither zip nor python3 found; cannot create zip archive."
fi

echo "Build complete."
ls -l "$ROOT_DIR/build/linux/syphon" || true
ls -l "$WIN_EXE" || true
ls -l "$ZIP_FILE" || true
