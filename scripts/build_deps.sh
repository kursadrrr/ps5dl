#!/usr/bin/env bash
set -euo pipefail

# Builds PS5DL and all required static PS5 dependencies from scratch:
#   - ps5-payload-sdk v0.50
#   - mbedTLS 3.6.0 (static, thread-safe with pthread mutexes)
#   - libcurl 8.18.0 (static, backed by mbedTLS)
#   - Mozilla CA root bundle (embedded into ps5dl.elf)
#
# Supported hosts: macOS (Homebrew llvm@18) and Linux (clang-18 / llvm-18).

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK_DIR="${PS5DL_WORK_DIR:-$ROOT_DIR/.deps}"
SDK_DIR="${PS5_PAYLOAD_SDK:-$WORK_DIR/sdk/ps5-payload-sdk}"
DEPS_DIR="$WORK_DIR/deps"
TARGET="$SDK_DIR/target"

SDK_VERSION="${SDK_VERSION:-v0.50}"
MBEDTLS_VERSION="${MBEDTLS_VERSION:-3.6.0}"
CURL_VERSION="${CURL_VERSION:-8.18.0}"

# Detect llvm-config (prefer LLVM 18) and ensure an absolute path for prospero-llvm-config
if [[ -n "${LLVM_CONFIG:-}" ]]; then
    LLVM_CONFIG="$(command -v "$LLVM_CONFIG" || true)"
else
    for cand in \
        /opt/homebrew/opt/llvm@18/bin/llvm-config \
        /usr/local/opt/llvm@18/bin/llvm-config \
        llvm-config-18 \
        llvm-config; do
        if command -v "$cand" >/dev/null 2>&1; then
            LLVM_CONFIG="$(command -v "$cand")"
            break
        fi
    done
fi

if [[ -z "${LLVM_CONFIG:-}" ]]; then
    echo "ERROR: llvm-config (LLVM 18) not found." >&2
    echo "  macOS: brew install llvm@18" >&2
    echo "  Ubuntu/Debian: sudo apt-get install clang-18 lld-18 llvm-18" >&2
    exit 1
fi

export LLVM_CONFIG
LLVM_BIN_DIR="$(dirname "$LLVM_CONFIG")"
export PATH="$SDK_DIR/bin:$LLVM_BIN_DIR:$PATH"

if command -v nproc >/dev/null 2>&1; then
    NCPU="$(nproc)"
else
    NCPU="$(sysctl -n hw.ncpu)"
fi

mkdir -p "$(dirname "$SDK_DIR")" "$DEPS_DIR"

echo "=== [1/5] Preparing ps5-payload-sdk ($SDK_VERSION) ==="
if [[ ! -x "$SDK_DIR/bin/prospero-clang" ]]; then
    SDK_ZIP="$WORK_DIR/ps5-payload-sdk-${SDK_VERSION}.zip"
    if [[ ! -f "$SDK_ZIP" ]]; then
        curl -fL "https://github.com/ps5-payload-dev/sdk/releases/download/${SDK_VERSION}/ps5-payload-sdk.zip" -o "$SDK_ZIP"
    fi
    rm -rf "$SDK_DIR"
    unzip -q "$SDK_ZIP" -d "$(dirname "$SDK_DIR")"
fi

export CC=prospero-clang
export CXX=prospero-clang++
export AR=prospero-ar
export NM=prospero-nm
export RANLIB=prospero-ranlib

echo "=== [2/5] Fetching Mozilla CA bundle ==="
mkdir -p "$TARGET/etc"
if [[ ! -f "$TARGET/etc/ca-bundle.crt" ]]; then
    curl -fL "https://curl.se/ca/cacert.pem" -o "$TARGET/etc/ca-bundle.crt"
fi

echo "=== [3/5] Building thread-safe static mbedTLS $MBEDTLS_VERSION ($NCPU cores) ==="
MBEDTLS_SRC="$DEPS_DIR/mbedtls-$MBEDTLS_VERSION"
if [[ ! -d "$MBEDTLS_SRC" ]]; then
    MBEDTLS_TAR="$DEPS_DIR/mbedtls-$MBEDTLS_VERSION.tar.bz2"
    curl -fL "https://github.com/Mbed-TLS/mbedtls/releases/download/v${MBEDTLS_VERSION}/mbedtls-${MBEDTLS_VERSION}.tar.bz2" -o "$MBEDTLS_TAR"
    tar -xjf "$MBEDTLS_TAR" -C "$DEPS_DIR"
fi

pushd "$MBEDTLS_SRC" >/dev/null
python3 scripts/config.py set MBEDTLS_THREADING_C
python3 scripts/config.py set MBEDTLS_THREADING_PTHREAD
find library 3rdparty -type f \( -name '*.o' -o -name '*.a' \) -delete 2>/dev/null || true
make CC=prospero-clang AR=prospero-ar RANLIB=prospero-ranlib CFLAGS="-O2" lib -j"$NCPU"
mkdir -p "$TARGET/include" "$TARGET/lib"
cp -R include/mbedtls include/psa "$TARGET/include/"
cp library/libmbedtls.a library/libmbedx509.a library/libmbedcrypto.a "$TARGET/lib/"
popd >/dev/null

echo "=== [4/5] Building static libcurl $CURL_VERSION ($NCPU cores) ==="
CURL_SRC="$DEPS_DIR/curl-$CURL_VERSION"
if [[ ! -d "$CURL_SRC" ]]; then
    CURL_TAR="$DEPS_DIR/curl-$CURL_VERSION.tar.xz"
    curl -fL "https://curl.se/download/curl-${CURL_VERSION}.tar.xz" -o "$CURL_TAR"
    tar -xJf "$CURL_TAR" -C "$DEPS_DIR"
fi

pushd "$CURL_SRC" >/dev/null
make distclean >/dev/null 2>&1 || true
./configure --prefix="$TARGET" \
            --host=x86_64-pc-freebsd \
            --enable-static --disable-shared \
            --with-mbedtls="$TARGET" \
            --without-openssl \
            --without-libpsl \
            --without-zstd \
            --without-brotli \
            --without-zlib \
            --without-nghttp2 \
            --disable-docs \
            --disable-manual \
            --disable-ftp --disable-ldap --disable-ldaps --disable-rtsp \
            --disable-proxy --disable-dict --disable-telnet --disable-tftp \
            --disable-pop3 --disable-imap --disable-smb --disable-smtp \
            --disable-gopher --disable-mqtt --disable-websockets
make -j"$NCPU"
make install
popd >/dev/null

echo "=== [5/5] Building ps5dl.elf ==="
cd "$ROOT_DIR"
make clean
make PS5_PAYLOAD_SDK="$SDK_DIR" LLVM_CONFIG="$LLVM_CONFIG" ps5
file ps5dl.elf
echo "=== DONE: $ROOT_DIR/ps5dl.elf ==="
