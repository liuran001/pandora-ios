#!/bin/bash
# external/turnip/test/ir3-fixes.sh MESA: ir3_fixes.c on the host, with the shader compiler of a Mesa checkout that has this directory's
# patches (MESA; it is copied, not changed), for an Adreno 830 and the Adreno 840. Wants meson, ninja, bison, flex and zlib's headers
# (MESA_VENV: a directory whose bin has meson)   -> a line for each of the nine faults; one that is back ends its process or fails
set -euo pipefail
[ $# -eq 1 ] || { echo "usage: ir3-fixes.sh MESA" >&2; exit 2; }
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd); M=$(readlink -f "$1")
[ -z "${MESA_VENV:-}" ] || export PATH=$MESA_VENV/bin:$PATH
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
mkdir "$W/mesa"; (cd "$M" && tar --exclude=.git -cf - .) | tar -xf - -C "$W/mesa"
cp "$HERE/ir3_fixes.c" "$W/mesa/src/freedreno/ir3/tests/"
cat >> "$W/mesa/src/freedreno/ir3/meson.build" <<'E'

foreach chip : ['0xffff44050000', '0xffff44050a31']
  executable('ir3_fixes_' + chip, 'tests/ir3_fixes.c', c_args : ['-DCHIP=' + chip], link_with : libfreedreno_ir3,
    dependencies : [idep_mesautil, idep_nir], include_directories : [inc_freedreno, inc_include, inc_src], build_by_default : false)
endforeach
E
meson setup "$W/b" "$W/mesa" --wrap-mode=nofallback -Dplatforms= -Dgallium-drivers= -Dvulkan-drivers=freedreno -Dtools= \
	-Dfreedreno-kmds=kgsl -Dglx=disabled -Degl=disabled -Dllvm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
	-Dgbm=disabled -Dlibunwind=disabled -Dbuild-tests=false -Dvideo-codecs= -Dglvnd=disabled -Dexpat=disabled -Dzstd=disabled \
	-Dshader-cache=disabled -Dxmlconfig=disabled -Dbuildtype=debugoptimized > "$W/setup.log" 2>&1 ||
	{ tail -20 "$W/setup.log" >&2; exit 1; }
ninja -C "$W/b" src/freedreno/ir3/ir3_fixes_0xffff44050000 src/freedreno/ir3/ir3_fixes_0xffff44050a31 > "$W/ninja.log" 2>&1 ||
	{ grep -m 20 "error" "$W/ninja.log" >&2; exit 1; }
bad=0
for chip in 0xffff44050000 0xffff44050a31; do
	for fault in last-use fail-compile fail-infinite-loop fail-max-waves samgq ubo64 phi64 fiber loop-exit-jp; do
		if timeout 60 "$W/b/src/freedreno/ir3/ir3_fixes_$chip" "$fault" > "$W/out" 2>&1; then
			echo "ok: $chip $fault"
		else
			echo "FAILED: $chip $fault"; tail -5 "$W/out"; bad=1
		fi
	done
done
exit $bad
