#!/system/bin/sh
# ios-hyper-setup.sh (2026-12-12) -- run as root on HyperOS: makes the phone's other slot the iOS boot menu.
# (12-19) The other slot is the one HyperOS does not run from: slot b on most phones, slot a on one whose HyperOS runs from
# slot b (GitHub issue 14). Below, "HyperOS's slot" and "the menu's slot"; the image is the same for both.
#
#   sh ios-hyper-setup.sh BOOT_B_IMAGE [SHA256]
#   sh ios-hyper-setup.sh --check BOOT_B_IMAGE [SHA256]     only step 1, the checks: changes nothing
#
# 1. checks: root, the image's checksum, HyperOS's own boot partition whole, the menu's slot's core firmware identical to HyperOS's
#    (xbl, tz, hyp, abl, uefi, aop, devcfg, ...: no anti-rollback question can come up)
# 2. backs up every partition of the menu's slot it writes, into /data/local/tmp/ios-hyper-backup/ (pull them to a computer)
# 3. copies from HyperOS's slot to the menu's what differs or is empty there and the bootloader needs:
#    imagefv modem modemfirmware dsp bluetooth pdp_cdb vendor_boot init_boot dtbo recovery vbmeta   (HyperOS's slot is only read)
# 4. writes BOOT_B_IMAGE into the menu's boot partition and reads it back
# 5. installs ios-hyper-service.sh (next to this script) as /data/adb/service.d/ios-hyper.sh: after every HyperOS start
#    it makes the menu's slot active again, so every power-on shows the menu (Volume Up / Down move, Power confirms)
# It does NOT switch slots now: ios-hyper-switch.sh does (Android's boot control service, as a system update does).
# Plain HyperOS again: touch /data/adb/ios-hyper.off (or delete /data/adb/service.d/ios-hyper.sh), then fastboot set_active with
# HyperOS's slot (a or b: the setup's last line says which).
# Undo: the same (or nothing: HyperOS's slot stays the active one until the switch).
set -e
CHECK=
if [ "$1" = --check ]; then CHECK=1; shift; fi
IMG=$1
WANT=$2
R=${IOS_HYPER_PHONE_ROOT:-}    # (the host test only, slot-test.sh: the phone's paths under a directory of its own)
BN=$R/dev/block/by-name
BK=$R/data/local/tmp/ios-hyper-backup
say() { echo "ios-hyper-setup: $*"; }
die() { echo "ios-hyper-setup: STOP: $*"; exit 1; }

[ "$(id -u)" = 0 ] || die "not root"
# (12-13) only the phone this is made for: another one (a Xiaomi 17 Pro, say) has other screens, cameras and firmware
# (2026-12-21) and the Xiaomi 17 Pro (pandora): the same SoC and partitions; the image must be the one built for this phone
# (ios-hyper-build.sh BOARD=, written into the image's label "ios-hyper BOARD DATE"; an image from before has no board in it)
DEVICE=$(getprop ro.product.device)
case "$DEVICE" in
popsicle|pandora) ;;
*) die "this is not a Xiaomi 17 Pro Max (popsicle) or 17 Pro (pandora) but '$DEVICE': nothing was changed" ;;
esac
for other in popsicle pandora; do
	[ "$other" = "$DEVICE" ] && continue
	if [ -f "$IMG" ] && grep -q -F "ios-hyper $other " "$IMG"; then
		die "$IMG was built for $other (BOARD=$other), this phone is $DEVICE: nothing was changed"
	fi
done
case $(getprop ro.boot.slot_suffix) in
	_a) H=a; M=b ;;        # H: HyperOS's slot, only read; M: the menu's
	_b) H=b; M=a ;;
	*) die "HyperOS does not say which slot it runs from: nothing was changed" ;;
esac
say "HyperOS runs from slot $H: the menu goes into slot $M"
[ -f "$IMG" ] || die "no image $IMG"
if [ -n "$WANT" ]; then
	GOT=$(sha256sum "$IMG" | cut -d' ' -f1)
	[ "$GOT" = "$WANT" ] || die "image checksum $GOT, expected $WANT"
fi
SZ=$(stat -c %s "$IMG")
BSZ=$(blockdev --getsize64 $BN/boot_$M)
[ "$SZ" -le "$BSZ" ] || die "image $SZ bytes > boot_$M $BSZ"
head -c 8 "$IMG" | grep -q ANDROID! || die "not a boot image"
# (the menu goes back to HyperOS by giving up its own slot: the other one must hold HyperOS, and nothing of ours)
head -c 8 $BN/boot_$H | grep -q ANDROID! || die "boot_$H, the slot HyperOS runs from, holds no boot image"
[ "$(dd if=$BN/boot_$H bs=1M skip=8 count=1 2>/dev/null | head -c 8)" != IOSHBOOT ] ||
	die "boot_$H, the slot HyperOS runs from, holds the boot menu: not going on"
# (a menu built before 2026-12-19 looks for itself in boot_b only; the names are in its loader, in the packed kernel)
[ $M = b ] || dd if="$IMG" bs=4096 skip=1 count=2047 2>/dev/null | gzip -dc 2>/dev/null | grep -q boot_b,boot_a ||
	die "this build's menu only works in slot b, and here it goes into slot $M: build again with the newest ios-hyper"

for p in xbl xbl_config abl tz hyp uefi uefisecapp aop aop_config devcfg keymaster qupfw cpucp shrm tz_qti_config \
	tz_ac_config hyp_ac_config xbl_ac_config secretkeeper soccp tme_fw tme_config tme_seq_patch featenabler; do
	[ -e $BN/${p}_$H ] && [ -e $BN/${p}_$M ] || continue
	A=$(sha256sum $BN/${p}_$H | cut -c1-32); B=$(sha256sum $BN/${p}_$M | cut -c1-32)
	[ "$A" = "$B" ] || die "slot $M's $p differs from slot $H's: not going on (firmware versions)"
done
say "slot $M's core firmware is identical to slot $H's"
[ -z "$CHECK" ] || { say "only checked: nothing was changed"; exit 0; }

mkdir -p $BK
# (recovery: vbmeta chains it; an empty one = slot refused. vbmeta: the two slots' copies can differ in a few bytes on a
# phone whose firmware is the same in both, issue #11; HyperOS's is the one that starts it, with these partitions)
COPY="imagefv modem modemfirmware dsp bluetooth pdp_cdb vendor_boot init_boot dtbo recovery vbmeta"
for p in $COPY boot; do
	[ -e $BK/${p}_$M.img ] || dd if=$BN/${p}_$M of=$BK/${p}_$M.img bs=4M 2>/dev/null
done
chmod 644 $BK/*.img
say "slot $M backed up in $BK"

for p in $COPY; do
	A=$(sha256sum $BN/${p}_$H | cut -d' ' -f1); B=$(sha256sum $BN/${p}_$M | cut -d' ' -f1)
	if [ "$A" = "$B" ]; then say "$p: same in both slots"; continue; fi
	dd if=$BN/${p}_$H of=$BN/${p}_$M bs=4M conv=fsync 2>/dev/null
	B=$(sha256sum $BN/${p}_$M | cut -d' ' -f1)
	[ "$A" = "$B" ] || die "${p}_$M read back differs"
	say "$p: slot $H -> slot $M"
done

dd if="$IMG" of=$BN/boot_$M bs=4M conv=fsync 2>/dev/null
GOT=$(head -c "$SZ" $BN/boot_$M | sha256sum | cut -d' ' -f1)
[ "$GOT" = "$(sha256sum "$IMG" | cut -d' ' -f1)" ] || die "boot_$M read back differs"
say "boot_$M written ($SZ bytes) and read back"
SVC=$(dirname "$0")/ios-hyper-service.sh
[ -f "$SVC" ] || die "no $SVC next to this script"
cp "$SVC" $R/data/adb/service.d/ios-hyper.sh
chmod 755 $R/data/adb/service.d/ios-hyper.sh
say "menu return script installed: /data/adb/service.d/ios-hyper.sh"
say "done. Start iOS: sh ios-hyper-switch.sh   (back to plain HyperOS at any time: fastboot set_active $H)"
