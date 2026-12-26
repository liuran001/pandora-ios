#!/bin/bash
# The boot menu as it boots: the loader started by a real UEFI in QEMU's virt machine, with a disk of 4096-byte blocks laid
# out as the phone's boot unit (boot_a and boot_b, 96 MiB each, with the A/B bits in their GPT entries), and a key sent as
# the phone's power button. Once with HyperOS in slot a and the menu in slot b, once the other way round (GitHub issue
# 14), held: choosing HyperOS makes the menu's slot unbootable and nothing else, also when the menu's bundle is damaged;
# choosing iOS marks the menu's slot successful and starts what is in it; a menu sent from memory to a phone without our
# image changes nothing; a one-time wish (iOS's "HyperOS" row, HyperOS's "Restart to iOS") is carried out once, without a key; left alone, HyperOS starts after the menu's seconds, and one key ends that; and HyperOS's partition and its GPT entry are never written.
#
#   workbench/loader_menu_test.sh LOADER.EFI
#
# Left out (exit 0, saying so) where qemu-system-aarch64 or an aarch64 UEFI firmware is not installed.
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
LOADER=${1:?usage: loader_menu_test.sh LOADER.EFI}
HAKIOS=$(cd "$HERE/.." && pwd)
export HAKIOS
# shellcheck source=../build.config.qemu
source "$HAKIOS/${QEMU_BUILD_CONFIG:-build.config.qemu}"
FIRMWARE=
# shellcheck disable=SC2086  # (a list of places, one a word)
for code in $QEMU_FIRMWARE $QEMU_FIRMWARE_PLACES; do
	[ -f "$code" ] && FIRMWARE=$code && break
done
if ! command -v "$QEMU" > /dev/null || [ -z "$FIRMWARE" ]; then
	echo "loader_menu_test: no $QEMU or aarch64 UEFI firmware here: left out"
	exit 0
fi
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
failed=0

cat > "$W/disk.py" <<'PY'
"""disk.py make DISK HYPEROS CASE | state DISK | kernel FILE"""
import hashlib, os, struct, sys, uuid, zlib
sys.path.insert(0, os.path.join(os.environ['HAKIOS'], 'tools/ios-hyper'))
MB, BS = 1 << 20, 4096
AT = {'boot_a': 1 * MB, 'boot_b': 97 * MB}

def kernel():
    # a Mach-O the loader takes, whose entry is a branch to itself (as workbench/loader_boot_test.sh's)
    va, size = 0xFFFFFFF007004000, 0x4000
    segment = struct.pack('<II16sQQQQiiII', 0x19, 72, b'__TEXT', va, size, 0, size, 5, 5, 0, 0)
    registers = [0] * 33
    registers[32] = va + 0x1000
    thread = struct.pack('<IIII', 0x5, 16 + 68 * 4, 6, 68) + struct.pack('<33Q', *registers) + bytes(68 * 4 - 33 * 8)
    header = struct.pack('<IiiIIIII', 0xfeedfacf, 0x0100000c, 0, 2, 2, len(segment) + len(thread), 0, 0)
    image = bytearray(size)
    image[:len(header) + len(segment) + len(thread)] = header + segment + thread
    image[0x1000:0x1004] = struct.pack('<I', 0x14000000)
    return bytes(image)

def tables(d):
    """both GPTs: (header's block, header, table)"""
    for lba in (1, len(d) // BS - 1):
        h = bytearray(d[lba * BS:lba * BS + 92])
        assert h[:8] == b'EFI PART', 'no GPT header at block %d' % lba
        crc = struct.unpack_from('<I', h, 16)[0]
        struct.pack_into('<I', h, 16, 0)
        assert zlib.crc32(h) == crc, 'header crc at block %d' % lba
        ents, n, size, tcrc = struct.unpack_from('<QIII', h, 72)
        table = d[ents * BS:ents * BS + n * size]
        assert zlib.crc32(table) == tcrc, 'table crc at block %d' % lba
        yield lba, h, ents, n, size, bytearray(table)

def name(e):
    return e[56:128].decode('utf-16le').rstrip('\0')

def gpt(size):
    """a disk of 4096-byte blocks with the two partitions: the protective MBR, the GPT and its backup at the end"""
    d, last, count = bytearray(size), size // BS - 1, 128
    d[446:462] = struct.pack('<B3sB3sII', 0, b'\0\2\0', 0xee, b'\xff\xff\xff', 1, last)
    d[510:512] = b'\x55\xaa'
    kind = uuid.UUID('20117f86-e985-4357-b9ee-374bc1d8487d').bytes_le
    table = b''.join(struct.pack('<16s16sQQQ72s', kind, uuid.uuid4().bytes_le, a // BS, (a + 96 * MB) // BS - 1, 0,
                                 n.encode('utf-16le')) for n, a in AT.items()).ljust(count * 128, b'\0')
    blocks, disk = len(table) // BS, uuid.uuid4().bytes_le
    for mine, other, ents in ((1, last, 2), (last, 1, last - blocks)):
        h = bytearray(struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, mine, other, 2 + blocks, last - blocks - 1,
                                  disk, ents, count, 128, zlib.crc32(table)))
        struct.pack_into('<I', h, 16, zlib.crc32(h))
        d[mine * BS:mine * BS + 92] = h
        d[ents * BS:ents * BS + len(table)] = table
    return d

def make(path, hyperos, case):
    import mkrecovery
    menu = 'boot_b' if hyperos == 'boot_a' else 'boot_a'
    d = gpt(200 * MB)
    # priority 3, retries 7; the active bit is the started slot's: the menu's, or HyperOS's for a menu from memory
    for lba, h, ents, n, size, table in list(tables(d)):
        for i in range(n):
            e = memoryview(table)[i * size:(i + 1) * size]
            if name(bytes(e)) in AT:
                started = hyperos if case == 'memory' else menu
                ok = name(bytes(e)) == hyperos
                struct.pack_into('<Q', e, 48, 3 << 48 | 7 << 51 | (name(bytes(e)) == started) << 50 | ok << 54)
        struct.pack_into('<I', h, 88, zlib.crc32(table))
        struct.pack_into('<I', h, 16, 0)
        struct.pack_into('<I', h, 16, zlib.crc32(h))
        d[ents * BS:ents * BS + len(table)] = table
        d[lba * BS:lba * BS + 92] = h
    def footer(part, maker):
        base, v = AT[part], 3 * MB
        d[base:base + 8] = b'ANDROID!'
        d[base + v:base + v + 256] = b'AVB0' + bytes(124) + maker.ljust(48, b'\0') + bytes(80)
        d[base + 96 * MB - 64:base + 96 * MB] = struct.pack('>4sIIQQQ28s', b'AVBf', 1, 0, v, v, 256, b'')
    d[AT[hyperos] + 4 * MB:AT[hyperos] + 40 * MB] = os.urandom(36 * MB)
    footer(hyperos, b'avbtool 1.3.0')
    if case != 'memory':
        resident = os.urandom(8192)
        run = mkrecovery.xnup([('kernel', kernel())], '')
        head = struct.pack('<8sIIQQQQQQ64s', b'IOSHBOOT', 1, 136, 4096, len(resident), mkrecovery.fnv(resident),
                           4096 + 8192, len(run), mkrecovery.fnv(run), b'the test')
        head += struct.pack('<Q', mkrecovery.fnv(head))
        bundle = head.ljust(4096, b'\0') + resident + run
        if case == 'damaged':
            bundle = bytes(4096) + bundle[4096:]
        d[AT[menu] + 8 * MB:AT[menu] + 8 * MB + len(bundle)] = bundle
        if case.startswith('IOSHNEXT'):
            d[AT[menu] + 95 * MB:AT[menu] + 95 * MB + len(case)] = case.encode()
        footer(menu, b'avbtool 1.3.0 (ios-hyper)')
    open(path, 'wb').write(d)

def state(path):
    """what each slot's bits say (the two tables must agree), and what its partition holds up to the menu's own notes"""
    d = open(path, 'rb').read()
    said = []
    for lba, h, ents, n, size, table in tables(d):
        bits = {}
        for i in range(n):
            e = bytes(table[i * size:(i + 1) * size])
            if name(e) in AT:
                a = struct.unpack_from('<Q', e, 48)[0]
                bits[name(e)] = ''.join(w for w, b in (('A', 50), ('S', 54), ('U', 55)) if a >> b & 1) or '-'
        said.append(bits)
    assert said[0] == said[1], 'the two GPTs differ: %s' % said
    for n, a in AT.items():
        print(n, said[0][n], hashlib.sha256(d[a:a + 88 * MB] + d[a + 96 * MB - BS:a + 96 * MB]).hexdigest()[:16],
              'noted' if d[a + 88 * MB:a + 96 * MB - BS].strip(b'\0') else 'clean',
              'wish' if d[a + 95 * MB:a + 95 * MB + 8] == b'IOSHNEXT' else 'no-wish')

if sys.argv[1] == 'make':
    make(*sys.argv[2:])
else:
    state(sys.argv[2])
PY

mkdir -p "$W/esp/EFI/BOOT"
cp "$LOADER" "$W/esp/EFI/BOOT/BOOTAA64.EFI"
payload() {     # payload SECONDS: a menu that waits so long (0: for ever)
	python3 "$HERE/../arch/arm64/boot/mkpayload.py" -o "$W/payload.bin" loader.efi="$LOADER" \
		--menu "0f100000:101:$1" --autoboot boot_b,boot_a > /dev/null || exit 1
}
payload 0

# menu KEYS UNTIL: the menu on $W/disk, KEYS typed once it waits; until the log has UNTIL or the machine restarts
menu() {
	local keys=$1 until=$2
	cp "${FIRMWARE%CODE.fd}VARS.fd" "$W/vars.fd" 2> /dev/null || truncate -s 64M "$W/vars.fd"
	rm -f "$W/in"; mkfifo "$W/in"
	timeout 150 "$QEMU" -M "virt,gic-version=$QEMU_GIC" -cpu "$QEMU_CPU" -m 4G \
		-drive if=pflash,format=raw,readonly=on,file="$FIRMWARE" -drive if=pflash,format=raw,file="$W/vars.fd" \
		-drive file=fat:rw:"$W/esp",format=raw,if=virtio -device virtio-rng-pci -device ramfb \
		-drive file="$W/disk",format=raw,if=none,id=ufs \
		-device virtio-blk-pci,drive=ufs,logical_block_size=4096,physical_block_size=4096 \
		-device loader,file="$W/payload.bin",addr=0xF0000000,force-raw=on \
		-display none -serial stdio -monitor none -no-reboot < "$W/in" > "$W/log" 2>&1 &
	local qemu=$!
	exec 3> "$W/in"
	for _ in $(seq 400); do
		grep -aqE 'boot menu up|row|Power' "$W/log" && grep -aq "ios-hyper: start: the menu" "$W/log" && break
		kill -0 $qemu 2> /dev/null || break
		sleep 0.3
	done
	sleep 3
	printf '%b' "$keys" >&3
	for _ in $(seq 300); do
		grep -aqE "$until" "$W/log" && break
		kill -0 $qemu 2> /dev/null || break
		sleep 0.3
	done
	sleep 1
	kill $qemu 2> /dev/null
	wait $qemu 2> /dev/null
	exec 3>&-
}
# held NAME MENU-SLOT-BITS HYPEROS-BITS NOTED: the bits of each slot after (A active, S successful, U unbootable), HyperOS's
# partition as it was, the menu's bundle too
held() {
	local name=$1 want before after
	want="$mine $2|$hyperos $3"
	before=$(awk '{ print $1, $3 }' "$W/before")
	after=$(python3 "$W/disk.py" state "$W/disk") || { echo "FAIL $name: the GPT"; failed=1; return; }
	if [ "$(echo "$after" | awk -v m="$mine" '$1 == m { print $1, $2 }')|$(echo "$after" | awk -v h="$hyperos" '$1 == h { print $1, $2 }')" = "$want" ] &&
	    [ "$(echo "$after" | awk '{ print $1, $3 }')" = "$before" ] &&
	    [ "$(echo "$after" | awk -v h="$hyperos" '$1 == h { print $4 }')" = clean ] &&
	    [ "$(echo "$after" | awk -v m="$mine" '$1 == m { print $4 }')" = "$4" ]; then
		echo "ok   $name"
	else
		echo "FAIL $name: wanted $want"; echo "$after"; grep -a 'ios-hyper\|slot:\|autoboot' "$W/log" | tail -25; failed=1
	fi
}
# wish_gone LINE: the loader said LINE, and neither partition holds a wish any more
wish_gone() {
	if grep -aqF "$1" "$W/log" && [ "$(python3 "$W/disk.py" state "$W/disk" | grep -c ' no-wish$')" = 2 ]; then
		echo "ok   and the wish is gone: the next start has the menu"
	else
		echo "FAIL the wish was not carried out, or is still there"; tail -20 "$W/log"; failed=1
	fi
}
new() { python3 "$W/disk.py" make "$W/disk" "$hyperos" "$1" && python3 "$W/disk.py" state "$W/disk" > "$W/before"; }

for hyperos in ${HYPEROS_SLOTS:-boot_a boot_b}; do     # (one of them: half the test, to run the two side by side)
	[ $hyperos = boot_a ] && mine=boot_b || mine=boot_a
	new whole; menu '\r' 'NEVER'
	held "the menu in $mine: HyperOS chosen: $mine unbootable, $hyperos as it was" AU S noted
	new damaged; menu '\r' 'NEVER'
	held "the menu in $mine, its bundle damaged: the same" AU S noted
	new whole; menu '\033[B\r' 'jumping to'
	held "the menu in $mine: iOS chosen: $mine successful" AS S noted
	if grep -aq "jumping to" "$W/log"; then echo "ok   and its kernel started"; else echo "FAIL its kernel did not start"; tail -20 "$W/log"; failed=1; fi
	# a one-time wish in the menu's partition: carried out without a key, and gone before it is
	new IOSHNEXTand; menu '' 'NEVER'
	held "the menu in $mine: iOS asked for HyperOS: no key needed, $mine unbootable, $hyperos as it was" AU S noted
	wish_gone "Switch to HyperOS (asked for in iOS): no menu"
	new IOSHNEXTios; menu '' 'jumping to'
	held "the menu in $mine: HyperOS asked for iOS: no key needed, $mine successful" AS S noted
	wish_gone "Restart to iOS (asked for in HyperOS): no menu"
	new memory; menu '\r' 'NEVER'
	held "the menu from memory, our image in neither: nothing written" - AS clean
	payload 10
	new whole; menu '' 'NEVER'
	held "the menu in $mine, no key for 10 s: HyperOS by itself" AU S noted
	if grep -aq "10 s without a key: HyperOS" "$W/log"; then echo "ok   and it says why"; else echo "FAIL not by the time"; failed=1; fi
	if [ $hyperos = boot_a ]; then
		new whole; menu '\033[B' 'without a key: HyperOS'        # (90 s, nine times the menu's own)
		if grep -aq "a key: no start by itself" "$W/log" && ! grep -aq "without a key: HyperOS" "$W/log"; then
			echo "ok   one key ends the countdown"
		else
			echo "FAIL a key does not end the countdown"; tail -20 "$W/log"; failed=1
		fi
	fi
	payload 0
done
[ $failed = 0 ] && echo "loader_menu_test: ok"
exit $failed
