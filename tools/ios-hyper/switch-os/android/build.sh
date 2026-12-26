#!/usr/bin/env bash
# Build SwitchToIos.apk for HyperOS (calls /data/adb/ios-hyper/restart-to-ios.sh as root).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_DIR="${OUT_DIR:-$SCRIPT_DIR/out}"
APP="$SCRIPT_DIR/app"
mkdir -p "$OUT_DIR/classes" "$APP/res/mipmap-xxhdpi" "$APP/res/drawable-xxhdpi"

# Synthesize clean launcher & Quick Settings tile icons if absent (zero third-party binary assets).
python3 - "$APP/res/mipmap-xxhdpi/ic_launcher.png" "$APP/res/drawable-xxhdpi/ic_tile.png" <<'PY'
import os, struct, sys, zlib

def write_png(path, sz, mono):
    if os.path.exists(path):
        return
    raw = bytearray()
    for y in range(sz):
        raw.append(0)
        for x in range(sz):
            dx, dy = (x - sz / 2.0) / (sz / 2.0), (y - sz / 2.0) / (sz / 2.0)
            r = (dx * dx + dy * dy) ** 0.5
            ring = 0.34 < r < 0.56 and not (dx < -0.15 and abs(dy) < 0.18)
            if mono:
                raw.extend((255, 255, 255, 255 if ring else 0))
            elif ring:
                raw.extend((255, 255, 255, 255))
            else:
                t = y / float(sz)
                raw.extend((int(18 + 10 * t), int(22 + 12 * t), int(32 + 18 * t), 255))
    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack('>IIBBBBB', sz, sz, 8, 6, 0, 0, 0)
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'IDAT', zlib.compress(bytes(raw), 9)) + chunk(b'IEND', b''))

write_png(sys.argv[1], 144, False)
write_png(sys.argv[2], 72, True)
PY

if [ -z "${ANDROID_SDK_ROOT:-}" ]; then
    echo "NOTE: Set ANDROID_SDK_ROOT (with build-tools/34.0.0 & platforms/android-34) to build SwitchToIos.apk"
    exit 0
fi

BT="${ANDROID_BUILD_TOOLS:-$ANDROID_SDK_ROOT/build-tools/34.0.0}"
ANDROID_JAR="${ANDROID_JAR:-$ANDROID_SDK_ROOT/platforms/android-34/android.jar}"

"$BT/aapt2" compile --dir "$APP/res" -o "$OUT_DIR/res.zip"
"$BT/aapt2" link -I "$ANDROID_JAR" --manifest "$APP/AndroidManifest.xml" -o "$OUT_DIR/base.apk" "$OUT_DIR/res.zip"

javac --release 11 -cp "$ANDROID_JAR" -d "$OUT_DIR/classes" \
    "$APP/src/com/ioshyper/switchios/MainActivity.java" \
    "$APP/src/com/ioshyper/switchios/SwitchIosTileService.java" \
    "$APP/src/com/ioshyper/switchios/ShareProvider.java" \
    "$APP/src/com/ioshyper/switchios/LogParser.java"
"$BT/d8" --min-api 31 --lib "$ANDROID_JAR" --output "$OUT_DIR" \
    "$OUT_DIR/classes/com/ioshyper/switchios/"*.class

cp "$OUT_DIR/base.apk" "$OUT_DIR/unsigned.apk"
(cd "$OUT_DIR" && zip -q -u unsigned.apk classes.dex)
"$BT/zipalign" -f -p 4 "$OUT_DIR/unsigned.apk" "$OUT_DIR/aligned.apk"

KS="${KEYSTORE:-$OUT_DIR/debug.keystore}"
if [ ! -f "$KS" ]; then
    keytool -genkeypair -noprompt -keystore "$KS" -alias switchios \
        -keyalg RSA -keysize 2048 -validity 10000 \
        -storepass android -keypass android -dname "CN=ios-hyper SwitchOS, O=Local"
fi
"$BT/apksigner" sign --ks "$KS" --ks-key-alias switchios \
    --ks-pass "pass:${KEYSTORE_PASS:-android}" --key-pass "pass:${KEY_PASS:-android}" \
    --out "$OUT_DIR/SwitchToIos.apk" "$OUT_DIR/aligned.apk"
echo "Built $OUT_DIR/SwitchToIos.apk"
