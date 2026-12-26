#!/bin/bash
#
# Builds ttyd for one macOS architecture on a machine of either, everything but
# the system libraries static and in the versions of cross-build.sh:
#         env BUILD_ARCH=arm64 ./scripts/macos-build.sh
#
set -eo pipefail

BUILD_ARCH="${BUILD_ARCH:-$(uname -m)}"
BUILD_ROOT="${BUILD_ROOT:-${RUNNER_TEMP:-/tmp}/ttyd-${BUILD_ARCH}}"
STAGE_DIR="${BUILD_ROOT}/stage"
export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-13.0}"
JOBS="$(sysctl -n hw.ncpu)"

version() { sed -nE "s/^$1=.*:-([0-9.]+)\}\"/\1/p" "$(dirname "$0")/cross-build.sh"; }
JSON_C_VERSION="$(version JSON_C_VERSION)"
OPENSSL_VERSION="$(version OPENSSL_VERSION)"
LIBUV_VERSION="$(version LIBUV_VERSION)"
LIBWEBSOCKETS_VERSION="$(version LIBWEBSOCKETS_VERSION)"

fetch() { curl -fSsL --retry 5 --retry-delay 2 --retry-all-errors "$1" | tar xz -C "${BUILD_ROOT}"; }

# Homebrew's libraries are of the machine's own architecture: never looked at.
cmake_build() {
    local src="$1"; shift
    cmake -S "$src" -B "$src/build" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_SYSTEM_NAME=Darwin -DCMAKE_SYSTEM_PROCESSOR="${BUILD_ARCH}" -DCMAKE_OSX_ARCHITECTURES="${BUILD_ARCH}" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET}" -DCMAKE_INSTALL_PREFIX="${STAGE_DIR}" \
        -DCMAKE_PREFIX_PATH="${STAGE_DIR}" -DCMAKE_IGNORE_PREFIX_PATH="/usr/local;/opt/homebrew" \
        -DOPENSSL_ROOT_DIR="${STAGE_DIR}" -DOPENSSL_USE_STATIC_LIBS=TRUE "$@"
    cmake --build "$src/build" --parallel "${JOBS}"
}

rm -rf "${BUILD_ROOT}" && mkdir -p "${STAGE_DIR}"

echo "=== Building json-c-${JSON_C_VERSION} (${BUILD_ARCH})..."
fetch "https://s3.amazonaws.com/json-c_releases/releases/json-c-${JSON_C_VERSION}.tar.gz"
cmake_build "${BUILD_ROOT}/json-c-${JSON_C_VERSION}" -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DBUILD_APPS=OFF
cmake --install "${BUILD_ROOT}/json-c-${JSON_C_VERSION}/build"

echo "=== Building libuv-${LIBUV_VERSION} (${BUILD_ARCH})..."
fetch "https://dist.libuv.org/dist/v${LIBUV_VERSION}/libuv-v${LIBUV_VERSION}.tar.gz"
cmake_build "${BUILD_ROOT}/libuv-v${LIBUV_VERSION}" -DLIBUV_BUILD_SHARED=OFF -DBUILD_TESTING=OFF
cmake --install "${BUILD_ROOT}/libuv-v${LIBUV_VERSION}/build"

echo "=== Building openssl-${OPENSSL_VERSION} (${BUILD_ARCH})..."
fetch "https://github.com/openssl/openssl/releases/download/openssl-${OPENSSL_VERSION}/openssl-${OPENSSL_VERSION}.tar.gz"
(
    cd "${BUILD_ROOT}/openssl-${OPENSSL_VERSION}"
    # The system's certificates, not a folder of the build machine.
    ./Configure "darwin64-${BUILD_ARCH}-cc" no-shared no-tests no-docs --prefix="${STAGE_DIR}" --openssldir=/private/etc/ssl --libdir=lib
    make -j"${JOBS}" > /dev/null
    make install_dev > /dev/null
)

echo "=== Building libwebsockets-${LIBWEBSOCKETS_VERSION} (${BUILD_ARCH})..."
fetch "https://github.com/warmcat/libwebsockets/archive/v${LIBWEBSOCKETS_VERSION}.tar.gz"
perl -pi -e 's/ websockets_shared//g' "${BUILD_ROOT}/libwebsockets-${LIBWEBSOCKETS_VERSION}/cmake/libwebsockets-config.cmake.in"
cmake_build "${BUILD_ROOT}/libwebsockets-${LIBWEBSOCKETS_VERSION}" -DDISABLE_WERROR=ON \
    -DLWS_WITHOUT_TESTAPPS=ON -DLWS_WITH_SSL=ON -DLWS_WITH_LIBUV=ON -DLWS_WITH_SHARED=OFF \
    -DLWS_UNIX_SOCK=ON -DLWS_IPV6=ON -DLWS_WITH_HTTP2=ON -DLWS_WITH_HTTP_STREAM_COMPRESSION=ON \
    -DLWS_WITHOUT_CLIENT=ON -DLWS_WITHOUT_EXTENSIONS=OFF -DLWS_WITH_SECURE_STREAMS=OFF \
    -DLWS_WITH_SYS_STATE=OFF -DLWS_WITH_SYS_SMD=OFF -DLWS_CTEST_INTERNET_AVAILABLE=OFF
cmake --install "${BUILD_ROOT}/libwebsockets-${LIBWEBSOCKETS_VERSION}/build"

echo "=== Building ttyd (${BUILD_ARCH})..."
rm -rf build
cmake_build .

lipo -archs build/ttyd | grep -qx "${BUILD_ARCH}"
codesign --verify build/ttyd 2>/dev/null || codesign --force --sign - build/ttyd
otool -L build/ttyd
if otool -L build/ttyd | tail -n +2 | grep -vE '^\s+/(usr/lib|System)/'; then
    echo "ttyd needs a library that macOS does not have" >&2
    exit 1
fi
# An Intel machine cannot run an arm64 binary.
if [ "$(uname -m)" = "${BUILD_ARCH}" ]; then build/ttyd --version; fi
