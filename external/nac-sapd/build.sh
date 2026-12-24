#!/bin/bash
# external/nac-sapd/build.sh: optional standard-arm64 Absinthe/NAC + SAP daemon.
# AOSKit is deliberately NOT fetched here: run fetch-aoskit.py separately to stage the verified Apple asset.
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/nac-sapd
ext_need sdk ldid cmake ninja curl git

D=$EXT/nac-sapd
U=$D/unicorn-src
B=$D/build-unicorn
OUT=$OBJ/hakios-nac-sapd
mkdir -p "$D"

make_wrapper() {
	local tool=$1 dest=$2
	cat > "$dest" <<EOF
#!/bin/bash
args=()
skip=0
for arg in "\$@"; do
	if [ "\$skip" = 1 ]; then skip=0; continue; fi
	case "\$arg" in
	-m64|-mcx16) continue ;;
	-arch) skip=1; continue ;;
	esac
	args+=("\$arg")
done
exec "$tool" -arch arm64 -isysroot "$SDK" -mios-version-min=16.0 -Qunused-arguments ${LD_FLAG} "\${args[@]}"
EOF
	chmod 755 "$dest"
}

LD_FLAG=
if [ "$DARWIN_LLD" = 0 ]; then
	LD_FLAG="--ld-path=$DARWIN_LD"
else
	LD_FLAG="-Wl,-fixup_chains"
fi
make_wrapper "$XNUDEPS/host/bin/xnu-clang" "$D/clang-arm64"
make_wrapper "$XNUDEPS/host/bin/xnu-clang++" "$D/clang++-arm64"

if [ ! -f "$D/unicorn-arch.txt" ] || [ ! -d "$B" ]; then
	rm -rf "$U" "$B"
	git clone --depth 1 --branch 2.1.1 https://github.com/unicorn-engine/unicorn.git "$U"
	python3 - "$U" "$HERE/unicorn_wx.py" <<'PY'
import importlib.util
from pathlib import Path
import sys
spec = importlib.util.spec_from_file_location('unicorn_wx', sys.argv[2])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
mod.patch_unicorn_ios_wx(Path(sys.argv[1]))
PY
	cmake -G Ninja -S "$U" -B "$B" \
		-DCMAKE_SYSTEM_NAME=Darwin -DCMAKE_SYSTEM_PROCESSOR=arm64 \
		-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
		-DCMAKE_C_COMPILER="$D/clang-arm64" -DCMAKE_CXX_COMPILER="$D/clang++-arm64" \
		-DCMAKE_AR="$(command -v llvm-ar || command -v ar)" \
		-DCMAKE_RANLIB="$(command -v llvm-ranlib || command -v ranlib)" \
		-DCMAKE_OSX_SYSROOT="$SDK" -DCMAKE_OSX_ARCHITECTURES=arm64 \
		-DCMAKE_OSX_DEPLOYMENT_TARGET=16.0 -DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=OFF -DUNICORN_ARCH='aarch64;x86' \
		-DUNICORN_BUILD_TESTS=OFF -DUNICORN_INSTALL=OFF
	grep -q HOST_AARCH64 "$B/config-host.h" 2>/dev/null || echo '#define HOST_AARCH64 1' >> "$B/config-host.h"
	cmake --build "$B" --parallel "$(nproc)"
	echo 'aarch64;x86' > "$D/unicorn-arch.txt"
fi

# CMake's merged archive is linked normally, exactly as scripts/build-sapd.py's libtool archive:
# force-loading both softmmu archives would define every shared TCG symbol twice.
LIBUNICORN=$B/libunicorn.a
if [ ! -f "$LIBUNICORN" ]; then
	LIBUNICORN=$D/libunicorn_all.a
	archives=()
	for name in libunicorn-static.a libunicorn-common.a libaarch64-softmmu.a libx86_64-softmmu.a; do
		[ -f "$B/$name" ] || ext_die "missing Unicorn archive $B/$name"
		archives+=("$B/$name")
	done
	"$XNUDEPS/host/bin/libtool" -static -o "$LIBUNICORN" "${archives[@]}"
fi

NAC_OBJ=$D/absinthe_nac.o
"$D/clang-arm64" -std=c11 -O2 -g0 -Wall -Wextra -Werror \
	-DFUXI_NAC_USE_UNICORN_HEADERS=1 -isystem "$U/include" -I"$HERE" \
	-c "$HERE/absinthe_nac.c" -o "$NAC_OBJ"
"$D/clang++-arm64" -std=c++17 -O2 -g0 -fobjc-arc -Wall -Wextra \
	-DFUXI_NAC_USE_UNICORN_HEADERS=1 -isystem "$U/include" \
	-I"$HERE" -I"$EXT_DIR/../components/apple-id/src" \
	"$HERE/hakios_nac_sapd.mm" "$NAC_OBJ" "$LIBUNICORN" \
	-framework Foundation -lpthread -lz -o "$OUT"
"$LDID" -Cadhoc -S"$HERE/entitlements.plist" "$OUT"
chmod 755 "$OUT"
python3 - "$OUT" <<'PY'
import struct, sys
with open(sys.argv[1], 'rb') as f:
    magic, cpu, subtype = struct.unpack('<III', f.read(12))
assert magic == 0xfeedfacf and cpu == 0x0100000c and subtype == 0, 'expected standard arm64, not arm64e'
PY
echo "  hakios-nac-sapd: $OUT ($(stat -c %s "$OUT") bytes; standard arm64)"
