#!/bin/bash
# external/anisetted/build.sh: hakios-anisetted, the on-device clean-room loopback Anisette-v3 HTTP daemon
# (127.0.0.1:6969) for non-SEP iOS 27 Apple ID / iCloud authentication.
#
# Sources (fetched at pinned commits/hashes, zero proprietary Apple binaries):
#   - apple-auth v0.1.3 (MIT, commit 98c862f7bebc8283a9b87f1578e703f0765dc81d) + apple-auth-store-v1-md.patch
#   - MbedTLS 3.6.2 (Apache-2.0, SHA-256 verified)
#
# Output: $OBJ/hakios-anisetted (arm64e PAC-stripped & ad-hoc signed), staged into /hakios/bin/hakios-anisetted
# by darwin/userland/root26-darwin.sh.
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/anisetted
ext_need sdk ldid cmake ninja curl

APPLE_AUTH_URL="https://github.com/apple-auth/apple-auth.git"
APPLE_AUTH_COMMIT="98c862f7bebc8283a9b87f1578e703f0765dc81d"
MBEDTLS_VER="3.6.2"
MBEDTLS_URL="https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${MBEDTLS_VER}/mbedtls-${MBEDTLS_VER}.tar.bz2"
MBEDTLS_SHA256="8b54fb9bcf4d5a7078028e0520acddefb7900b3e66fec7f7175bb5b7d85ccdca"

D=$EXT/anisetted
AA_SRC=$D/apple-auth
MBED_TAR=$D/mbedtls-${MBEDTLS_VER}.tar.bz2
MBED_SRC=$D/mbedtls-${MBEDTLS_VER}
MBED_BLD=$D/build-mbedtls-arm64e
AA_BLD=$D/build-apple-auth-arm64e

mkdir -p "$D"
ext_git "$APPLE_AUTH_URL" "$APPLE_AUTH_COMMIT" "$AA_SRC" "$HERE/apple-auth-store-v1-md.patch"
ext_file "$MBEDTLS_URL" "$MBEDTLS_SHA256" "$MBED_TAR"

if [ ! -f "$MBED_SRC/include/mbedtls/aes.h" ]; then
	rm -rf "$MBED_SRC"
	python3 - "$MBED_TAR" "$D" <<'PY'
import os, sys, tarfile
tar_path, dst_dir = sys.argv[1], os.path.realpath(sys.argv[2])
with tarfile.open(tar_path, "r:bz2") as tf:
    for m in tf.getmembers():
        target = os.path.realpath(os.path.join(dst_dir, m.name))
        if target != dst_dir and not target.startswith(dst_dir + os.sep):
            raise SystemExit(f"unsafe tarball path: {m.name}")
    tf.extractall(dst_dir)
PY
fi

# Cross-compile static libmbedcrypto.a for arm64e iOS using xnu-clang
AR_TOOL=$(command -v llvm-ar || command -v ar)
RANLIB_TOOL=$(command -v llvm-ranlib || command -v ranlib)
XNU_CC="$XNUDEPS/host/bin/xnu-clang"
XNU_CXX="$XNUDEPS/host/bin/xnu-clang++"
ARCH_FLAG="arm64e"
[ "$DARWIN_LLD" = 0 ] || ARCH_FLAG="arm64"
IOS_CFLAGS="-arch $ARCH_FLAG -isysroot $SDK -mios-version-min=16.0 -Os -fstack-protector-strong"

if [ ! -f "$MBED_BLD/library/libmbedcrypto.a" ]; then
	rm -rf "$MBED_BLD"
	cmake -G Ninja -S "$MBED_SRC" -B "$MBED_BLD" \
		-DCMAKE_SYSTEM_NAME=Darwin \
		-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
		-DCMAKE_C_COMPILER="$XNU_CC" \
		-DCMAKE_AR="$AR_TOOL" \
		-DCMAKE_RANLIB="$RANLIB_TOOL" \
		-DCMAKE_OSX_SYSROOT="$SDK" \
		-DCMAKE_OSX_ARCHITECTURES="$ARCH_FLAG" \
		-DCMAKE_OSX_DEPLOYMENT_TARGET="" \
		-DCMAKE_C_FLAGS="$IOS_CFLAGS" \
		-DENABLE_TESTING=OFF \
		-DENABLE_PROGRAMS=OFF \
		-DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
		-DUSE_STATIC_MBEDTLS_LIBRARY=ON \
		-DMBEDTLS_FATAL_WARNINGS=OFF > "$D/mbedtls-cmake.log" 2>&1 ||
		{ tail -25 "$D/mbedtls-cmake.log"; ext_die "mbedtls cmake failed ($D/mbedtls-cmake.log)"; }
	cmake --build "$MBED_BLD" --target mbedcrypto -j "$(nproc)" > "$D/mbedtls-build.log" 2>&1 ||
		{ tail -25 "$D/mbedtls-build.log"; ext_die "mbedtls build failed ($D/mbedtls-build.log)"; }
fi

# Cross-compile static libapple_auth_adi.a (C++20)
AA_GEN_INC="$AA_BLD/include"
AA_LIB="$AA_BLD/libapple_auth_adi.a"
if [ ! -f "$AA_LIB" ] || [ ! -f "$AA_GEN_INC/apple_auth/export.h" ]; then
	rm -rf "$AA_BLD"
	mkdir -p "$AA_GEN_INC/apple_auth" "$AA_BLD/obj"
	cat > "$AA_GEN_INC/apple_auth/export.h" <<'EOF'
#ifndef APPLE_AUTH_EXPORT_H
#define APPLE_AUTH_EXPORT_H
#define APPLE_AUTH_EXPORT
#define APPLE_AUTH_NO_EXPORT
#define APPLE_AUTH_DEPRECATED
#define APPLE_AUTH_DEPRECATED_EXPORT
#define APPLE_AUTH_DEPRECATED_NO_EXPORT
#endif
EOF
	AA_SRCS=(
		src/adi/core.cpp
		src/adi/key_derivation.cpp
		src/adi/file_key/mutation.cpp
		src/adi/state.cpp
		src/adi/otp.cpp
		src/adi/mac.cpp
		src/adi/android.cpp
		src/adi/parameters.cpp
		src/adi/provisioning.cpp
		src/adi/provisioning/mixer.cpp
		src/adi/provisioning/seed.cpp
		src/crypto/crypto.cpp
		src/store/core.cpp
	)
	AA_OBJS=()
	for rel in "${AA_SRCS[@]}"; do
		obj="$AA_BLD/obj/${rel//\//_}.o"
		AA_OBJS+=("$obj")
		"$XNU_CXX" -std=c++20 $IOS_CFLAGS -fvisibility=hidden -fvisibility-inlines-hidden \
			-DAPPLE_AUTH_STATIC_DEFINE \
			-I"$AA_SRC/include" -I"$AA_GEN_INC" -I"$AA_SRC/src" -I"$MBED_SRC/include" \
			-c "$AA_SRC/$rel" -o "$obj"
	done
	"$AR_TOOL" rcs "$AA_LIB" "${AA_OBJS[@]}"
	"$RANLIB_TOOL" "$AA_LIB"
fi

# Compile & link hakios-anisetted (ObjC++20, arm64e, PAC-stripped & ad-hoc signed)
SRC_DIR="$EXT_DIR/../components/apple-id/src"
OUT_BIN="$OBJ/hakios-anisetted"
LD_FLAGS=()
if [ "$DARWIN_LLD" = 0 ]; then
	LD_FLAGS=(--ld-path="$DARWIN_LD")
else
	LD_FLAGS=("-Wl,-fixup_chains")
fi
# fpdec.c is C11 (void * conversions and goto-scoped declarations are not C++). Link its object with the ObjC++ daemon.
FPDEC_OBJ=$D/fpdec-${ARCH_FLAG}.o
"$XNU_CC" -std=c11 -x c $IOS_CFLAGS -DFUXI_FPDEC_LIBRARY_ONLY -I"$SRC_DIR" \
	-c "$SRC_DIR/fpdec.c" -o "$FPDEC_OBJ"
"$XNU_CXX" -std=c++20 -fobjc-arc $IOS_CFLAGS "${LD_FLAGS[@]}" \
	-I"$SRC_DIR" -I"$AA_SRC/include" -I"$AA_GEN_INC" -I"$MBED_SRC/include" \
	-DAPPLE_AUTH_STATIC_DEFINE -DFUXI_FPDEC_LIBRARY_ONLY \
	-framework Foundation -framework Security -framework SystemConfiguration \
	"$SRC_DIR/hakios_anisetted.mm" "$FPDEC_OBJ" "$AA_LIB" "$MBED_BLD/library/libmbedcrypto.a" \
	-lc++ -o "$OUT_BIN"
pac_strip "$OUT_BIN"
"$LDID" -S"$SRC_DIR/hakios-anisetted.entitlements" "$OUT_BIN"
chmod 755 "$OUT_BIN"
echo "  hakios-anisetted: $OUT_BIN ($(stat -c %s "$OUT_BIN") bytes)"
