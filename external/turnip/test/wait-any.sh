#!/bin/bash
# external/turnip/test/wait-any.sh MESA BUILD: wait_any_test.cc on the host, with the sync code of a Mesa checkout that has
# mesa-85fda3b-popsicle.patch (MESA) and the headers its build made (BUILD: external/turnip/build.sh's build/tu)
#   -> three runs: address and undefined sanitizers, the thread sanitizer, and both ticks of the engine at a second (a lost wake-up shows)
set -euo pipefail
[ $# -eq 2 ] || { echo "usage: wait-any.sh MESA BUILD" >&2; exit 2; }
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd); M=$1; B=$2
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
awk '/^\/\* ---- waiting for any of several timelines/ {on = 1} /^\/\* The way back to Mesa/ {on = 0} on' \
	"$M/src/freedreno/vulkan/tu_knl_darwin.cc" > "$W/glue.inc"
[ -s "$W/glue.inc" ] || { echo "no wait in $M" >&2; exit 1; }
I=(-I"$W" -I"$M/src" -I"$M/include" -I"$M/src/util" -I"$M/src/vulkan/runtime" -I"$M/src/vulkan/util" -I"$M/src/freedreno/vulkan"
	-I"$M/src/gallium/include" -I"$B/src" -I"$B/src/vulkan/runtime" -I"$B/src/vulkan/util" -I"$B/src/util")
D=(-D_GNU_SOURCE -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC -DHAVE_TIMESPEC_GET -DHAVE_ENDIAN_H -DHAVE___BUILTIN_FFS -DHAVE___BUILTIN_FFSLL
	-DHAVE___BUILTIN_CLZ -DHAVE___BUILTIN_CLZLL -DHAVE___BUILTIN_POPCOUNT -DHAVE___BUILTIN_POPCOUNTLL -DHAVE___BUILTIN_UNREACHABLE
	-DHAVE_FUNC_ATTRIBUTE_PACKED -DHAVE_SECURE_GETENV -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 -DVK_NO_PROTOTYPES)
C=(vulkan/runtime/vk_sync.c vulkan/runtime/vk_sync_timeline.c vulkan/runtime/vk_sync_binary.c vulkan/runtime/vk_sync_dummy.c vulkan/util/vk_alloc.c util/cnd_monotonic.c util/os_time.c
	c11/impl/threads_posix.c c11/impl/time.c)
run() {     # NAME FLAGS...: with Mesa's assertions
	local name=$1 o=(); shift
	for c in "${C[@]}"; do
		cc -std=gnu11 -O1 -g -w "$@" "${D[@]}" "${I[@]}" -c "$M/src/$c" -o "$W/$(basename "$c").o"; o+=("$W/$(basename "$c").o")
	done
	c++ -std=gnu++20 -O1 -g -Wall -Wno-unused-function -Wno-missing-field-initializers "$@" "${D[@]}" "${I[@]}" \
		"$HERE/wait_any_test.cc" "${o[@]}" -pthread -o "$W/test"
	echo "== $name"; timeout 300 "$W/test"
}
run "address, undefined" -fsanitize=address,undefined -fno-sanitize-recover=undefined
run "ticks of a second" -DDW_ANY_TICK_NS=1000000000ull -DDW_ANY_SHORT_NS=1000000000ull
run "thread" -fsanitize=thread
