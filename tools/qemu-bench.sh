#!/bin/bash
# The kernel's costs (qemu-init's bench: a system call, the clock, a pipe, a switch, a Mach message, a page fault, a
# fork) for one kernel, or two side by side: each booted ROUNDS times in QEMU with the root tools/qemu-root.sh makes,
# `bench` typed on its console, and the least of the rounds kept for each number (the two take turns, so that what else
# the computer does weighs on both). With two kernels a third column says how the second compares, in per cent (less is
# faster). One kernel with and without a boot-arg: the same file twice, and --boot-args2 for the second.
#
#   tools/qemu-bench.sh [--rounds N] [--cpus N] [--icount] [--boot-args ARGS] [--boot-args2 ARGS] KERNEL [KERNEL2]
#
# After oosexgang/hakios-xnu-kernel af2c289 (tools/qemu-bench.sh, tools/qemu-init/bench.c).
#
# The numbers are worth something on a Mac with Apple's processors, where QEMU runs the kernel on the processor itself
# (build.config.qemu: QEMU_ACCEL=hvf QEMU_CPU=host, which this asks for there): a system call takes about what it takes
# on a phone. Under TCG, QEMU's translation, they are many times that, and a switch between processes costs what
# QEMU's own TLB costs it (it empties it at each change of address space): compare two kernels there, never a number
# with a phone's.
#
# --icount (TCG, one CPU): the guest's clock counts instructions, one a ns (QEMU's -icount), so what else the computer does
# has no part in the numbers and two rounds agree within some tenths of a per cent. Caches and memory have no part either.
#
# ROOT=FILE a root of one's own (default: one made here, in a temporary directory).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
rounds=3
icount=0
cpus=1
args=
args2=
while [ $# -gt 0 ]; do
	case $1 in
	--rounds) rounds=$2; shift 2 ;;
	--cpus) cpus=$2; shift 2 ;;
	--icount) icount=1; shift ;;
	--boot-args) args=$2; shift 2 ;;
	--boot-args2) args2=$2; shift 2 ;;
	-h | --help) sed -n '2,/^set -e/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; exit 0 ;;
	-*) echo "qemu-bench: no option $1" >&2; exit 2 ;;
	*) break ;;
	esac
done
[ $# -ge 1 ] && [ $# -le 2 ] || { echo "usage: tools/qemu-bench.sh [--rounds N] [--cpus N] [--icount] [--boot-args ARGS] [--boot-args2 ARGS] KERNEL [KERNEL2]" >&2; exit 2; }
if [ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ]; then
	export QEMU_ACCEL=${QEMU_ACCEL:-hvf} QEMU_CPU=${QEMU_CPU:-host}
fi
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
qemu=()
if [ $icount = 1 ]; then
	[ "$cpus" = 1 ] || { echo "qemu-bench: --icount is for one CPU" >&2; exit 2; }
	qemu=(--qemu "-icount shift=0,sleep=off")
fi
root=${ROOT:-}
if [ -z "$root" ]; then
	root=$W/root.img
	"$HERE/tools/qemu-root.sh" "$root" > /dev/null
fi

# one boot of KERNEL: its bench line into $W/TAG.ROUND
measure() {
	local tag=$1 round=$2 kernel=$3 args=$4
	"$HERE/tools/qemu-kernel.sh" ${qemu[@]+"${qemu[@]}"} --quiet --cpus "$cpus" --seconds 600 --ramdisk "$root" --boot-args "rd=md0 $args" \
		--until 'a shell on the console' --type 'bench\n' --after 5 --log "$W/$tag.$round.log" "$kernel" > /dev/null 2>&1 || true
	if ! grep -a -m1 '^bench:' "$W/$tag.$round.log" | tr -d '\r' > "$W/$tag.$round" || [ ! -s "$W/$tag.$round" ]; then
		echo "qemu-bench: $kernel, round $round: no bench line (the log's end:)" >&2
		tail -5 "$W/$tag.$round.log" >&2
		exit 1
	fi
	echo "qemu-bench: $tag, $(basename "$kernel"), round $round: $(cut -c8- "$W/$tag.$round")" >&2
}

# the least of NAME over the rounds of one kernel
least() {
	local tag=$1 name=$2
	cat "$W/$tag".*[0-9] | tr ' ' '\n' | sed -n "s/^$name=\([0-9]*\)$/\1/p" | sort -n | sed -n 1p | grep . || echo -
}

for round in $(seq 1 "$rounds"); do
	measure a "$round" "$1" "$args"
	[ $# -lt 2 ] || measure b "$round" "$2" "$args $args2"
done
names=$(tr ' ' '\n' < "$W/a.1" | sed -n 's/^\([a-z]*\)=.*/\1/p')
printf '%-9s %12s' "" "$(basename "$1")"
[ $# -eq 2 ] && printf ' %12s %8s' "$(basename "$2")" "change"
printf '\n'
for name in $names; do
	a=$(least a "$name")
	printf '%-9s %9s ns' "$name" "$a"
	if [ $# -eq 2 ]; then
		b=$(least b "$name")
		if [ "$a" != - ] && [ "$b" != - ] && [ "$a" -gt 0 ]; then
			printf ' %9s ns %+7.1f%%' "$b" "$(awk -v a="$a" -v b="$b" 'BEGIN { print (b - a) * 100 / a }')"
		else
			printf ' %9s ns %8s' "$b" "-"
		fi
	fi
	printf '\n'
done
