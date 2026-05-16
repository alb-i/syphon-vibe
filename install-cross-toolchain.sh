#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if ! command -v apt-get >/dev/null 2>&1; then
    echo "This installer only supports Debian/Ubuntu systems with apt-get."
    exit 1
fi

if [ "$(id -u)" -ne 0 ]; then
    SUDO=sudo
else
    SUDO=
fi

export DEBIAN_FRONTEND=noninteractive

PACKAGES=(
    build-essential
    cmake
    pkg-config
    wget
    tar
    mingw-w64
    gcc-mingw-w64-x86-64
    g++-mingw-w64-x86-64
    binutils-mingw-w64-x86-64
    autoconf
    automake
    libtool
    make
    libgcrypt-mingw-w64-dev
    libgpg-error-mingw-w64-dev
    libz-mingw-w64-dev
    libssh2-1-dev
)

printf "Installing cross-compilation dependencies on Debian/Ubuntu...\n"
$SUDO apt-get update
$SUDO apt-get install -y --no-install-recommends "${PACKAGES[@]}"

# Attempt to install a MinGW OpenSSL package if available under common names
OPENSSL_CANDIDATES=(mingw-w64-openssl libssl-dev-mingw-w64 libssl-w64-mingw-dev)
OPENSSL_INSTALLED=0
for pkg in "${OPENSSL_CANDIDATES[@]}"; do
    if apt-cache show "$pkg" >/dev/null 2>&1; then
        printf "\nInstalling cross OpenSSL package: %s\n" "$pkg"
        $SUDO apt-get install -y --no-install-recommends "$pkg"
        OPENSSL_INSTALLED=1
        break
    fi
done
if [ "$OPENSSL_INSTALLED" -eq 0 ]; then
    printf "\nNo cross OpenSSL package found in apt repositories, will build OpenSSL into the sysroot if needed.\n"
fi

# If no OpenSSL package was installed and headers are missing, build OpenSSL into the sysroot
if [ "$OPENSSL_INSTALLED" -eq 0 ] && [ ! -f /usr/x86_64-w64-mingw32/include/openssl/ssl.h ]; then
    printf "\nBuilding OpenSSL for MinGW sysroot (/usr/x86_64-w64-mingw32)...\n"
    TMP_OPENSSL=$(mktemp -d)
    trap 'rm -rf "$TMP_OPENSSL"' EXIT
    cd "$TMP_OPENSSL"
    OPENSSL_VER="1.1.1u"
    wget -q "https://www.openssl.org/source/openssl-${OPENSSL_VER}.tar.gz"
    tar xzf "openssl-${OPENSSL_VER}.tar.gz"
    cd "openssl-${OPENSSL_VER}"
    export CC=x86_64-w64-mingw32-gcc
    export AR=x86_64-w64-mingw32-ar
    export RANLIB=x86_64-w64-mingw32-ranlib
    export NM=x86_64-w64-mingw32-nm
    # OpenSSL defaults to plain "windres"; Debian only provides the prefixed tool.
    export WINDRES=x86_64-w64-mingw32-windres
    # Use CC-based cross compilation (avoid --cross-compile-prefix to prevent duplicated prefix)
    ./Configure mingw64 --prefix=/usr/x86_64-w64-mingw32 no-shared
    make -j"$(nproc)"
    $SUDO make install_sw
    printf "\nInstalled OpenSSL into /usr/x86_64-w64-mingw32.\n"
fi

printf "\nInstalled packages:\n"
for pkg in "${PACKAGES[@]}"; do
    dpkg -s "$pkg" >/dev/null 2>&1 && printf "  - %s\n" "$pkg"
 done

printf "\nVerifying MinGW toolchain:\n"
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 && printf "  - x86_64-w64-mingw32-gcc: %s\n" "$(x86_64-w64-mingw32-gcc --version | head -n 1)"
command -v x86_64-w64-mingw32-g++ >/dev/null 2>&1 && printf "  - x86_64-w64-mingw32-g++: %s\n" "$(x86_64-w64-mingw32-g++ --version | head -n 1)"
command -v x86_64-w64-mingw32-windres >/dev/null 2>&1 && printf "  - x86_64-w64-mingw32-windres: %s\n" "$(x86_64-w64-mingw32-windres --version | head -n 1)"

LIBSSH2_PC="/usr/x86_64-w64-mingw32/lib/pkgconfig/libssh2.pc"
NEED_LIBSSH2_BUILD=0
if [ ! -f /usr/x86_64-w64-mingw32/lib/libssh2.a ]; then
    NEED_LIBSSH2_BUILD=1
elif [ -f /usr/x86_64-w64-mingw32/include/openssl/ssl.h ] && [ -f "$LIBSSH2_PC" ] && grep -q libgcrypt "$LIBSSH2_PC"; then
    printf "\nCross libssh2 was built with libgcrypt but OpenSSL is available; rebuilding with OpenSSL...\n"
    NEED_LIBSSH2_BUILD=1
fi

if [ "$NEED_LIBSSH2_BUILD" -eq 1 ]; then
    printf "\nBuilding cross-compiled libssh2 for /usr/x86_64-w64-mingw32...\n"
    TMPDIR=$(mktemp -d)
    trap 'rm -rf "$TMPDIR"' EXIT
    cd "$TMPDIR"
    wget -q https://www.libssh2.org/download/libssh2-1.11.1.tar.gz
    tar xzf libssh2-1.11.1.tar.gz
    cd libssh2-1.11.1
    export PKG_CONFIG_LIBDIR="/usr/x86_64-w64-mingw32/lib/pkgconfig"
    export PKG_CONFIG_SYSROOT_DIR="/usr/x86_64-w64-mingw32"
    if [ -f /usr/x86_64-w64-mingw32/include/openssl/ssl.h ]; then
        echo "Found OpenSSL in sysroot; building libssh2 with OpenSSL"
        CRYPTO_BACKEND=openssl
    else
        echo "OpenSSL not found in sysroot; building libssh2 with libgcrypt"
        CRYPTO_BACKEND=libgcrypt
    fi
    ./configure \
        --host=x86_64-w64-mingw32 \
        --enable-static \
        --disable-shared \
        --disable-examples-build \
        --with-crypto="$CRYPTO_BACKEND" \
        CPPFLAGS="-I/usr/x86_64-w64-mingw32/include" \
        LDFLAGS="-L/usr/x86_64-w64-mingw32/lib" \
        --prefix=/usr/x86_64-w64-mingw32
    make -j"$(nproc)"
    $SUDO make install
    printf "\nInstalled cross-compiled libssh2 into /usr/x86_64-w64-mingw32.\n"
else
    printf "\nCross-compiled libssh2 already present and up to date.\n"
fi

printf "\nCross toolchain installed successfully.\n"
printf "Use %s/build-all.sh to build Linux and Windows executables.\n" "$ROOT_DIR"
