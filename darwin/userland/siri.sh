#!/bin/bash
# darwin/userland/siri.sh: libhakios-assistantd.dylib, for assistantd, into $OBJ. With external/redwood's archives
# (apple-auth, Mbed-TLS) it is the one that signs Siri's sessions (components/siri/inject_assistantd.mm); without them
# the guard alone (inject_assistantd.c), and Siri gets no answer. Called by inj26.sh, and by external/redwood/build.sh
# once the archives are there, so the order of the two does not matter.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=env.sh
. "$HERE/env.sh"
SIRI=$HERE/../../components/siri
RW=${EXT:-$XNUDEPS/external}/redwood
Q=$OBJ/libhakios-assistantd.dylib
if [ -f "$RW/libapple_auth_arm64e.a" ] && [ -f "$RW/libmbed_arm64e.a" ]; then
	xnu-clang++ -arch arm64e -isysroot "$SDK" -mios-version-min=16.0 --ld-path="$DARWIN_LD" -O2 -std=c++20 -fobjc-arc \
		-DAPPLE_AUTH_STATIC_DEFINE -I"$RW/apple-auth/include" -dynamiclib \
		-install_name /hakios/lib/libhakios-assistantd.dylib -framework CoreFoundation -framework Foundation \
		-framework Security -lobjc -Wl,-dead_strip -Wl,-undefined,dynamic_lookup \
		-o "$Q" "$SIRI/inject_assistantd.mm" "$RW/libapple_auth_arm64e.a" "$RW/libmbed_arm64e.a"
else
	echo "siri.sh: no external/redwood archives in $RW: Siri will not answer" >&2
	$DYN -dynamiclib -install_name /hakios/lib/libhakios-assistantd.dylib -o "$Q" "$SIRI/inject_assistantd.c"
fi
