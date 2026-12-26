#!/bin/bash
# Every library the image names (/hakios/lib/libhakios-*.dylib in darwin/userland/root26-darwin.sh) must be made by some
# other script. A build line that goes by accident fails nowhere else: the kernel skips a library that is not there.
set -uo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 1
image=darwin/userland/root26-darwin.sh
failed=0
mapfile -t makers < <(tools/files.py --others '*.sh' | grep -vxE "$image|tools/check-injected-libs.sh")
made=$(grep -vhE '^[[:space:]]*#' "${makers[@]}")
while IFS= read -r lib; do
	if [[ $made != *"$lib"* ]]; then
		echo "$image names $lib, and no script makes it" >&2
		failed=1
	fi
done < <(grep -vE '^[[:space:]]*#' "$image" | grep -oE 'libhakios-[A-Za-z0-9_-]+\.dylib' | sort -u)
exit $failed
