#!/bin/bash
# external/metal2vulkan/test/calliope-bloom.sh M2V WORK METALLIB [ICD.json [SHIM.so]]: calliope_bloom_test.c on the host.
#   M2V       external/metal2vulkan/build.sh's folder ($EXT/m2v: AdrenoMetal, metal2vulkan and obj are read)
#   WORK      a folder for the host's build of the bridge (three minutes the first time) and the test's shader cache
#   METALLIB  System/Library/PrivateFrameworks/NanoUniverse.framework/default.metallib of the iOS image
#   ICD.json  the Vulkan driver; default llvmpipe's. With SHIM.so (Mesa's libfreedreno_noop_drm_shim.so, for a Turnip built for the
#             host): the calls and the command stream alone (FD_CHIP_ID, TU_DEBUG=gmem, TU_GEN8_FIXES and FD_RD_DUMP are Mesa's)
set -euo pipefail
[ $# -ge 3 ] || { sed -n '2,7p' "$0" >&2; exit 2; }
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
mkdir -p "$2"; R=$(cd "$1" && pwd); W=$(cd "$2" && pwd); LIB=$3; ICD=${4:-/usr/share/vulkan/icd.d/lvp_icd.json}; SHIM=${5:-}
export PATH=$HOME/.cargo/bin:$PATH
cat > "$W/Cargo.toml" <<TOML
[package]
name = "adreno-metal-bridge"
version = "0.1.0"
edition = "2024"
[workspace]
[lib]
crate-type = ["staticlib"]
path = "$R/AdrenoMetal/bridge/NativeMetalBridge.rs"
[dependencies]
metal2vulkan = { path = "$R/metal2vulkan/crates/metal2vulkan", features = ["ash"] }
metal2vulkan-runtime = { path = "$R/metal2vulkan/crates/metal2vulkan-runtime" }
libc = "0.2"
sha2 = { version = "0.10", features = ["asm"] }
[profile.release]
opt-level = 2
codegen-units = 16
TOML
cp "$HERE/../Cargo.lock" "$W/Cargo.lock"
NMB_RUNTIME_ID=host NMB_COMPONENT_ID=m2v-host NMB_FIXTURE_AIR=$R/obj/runtime_examples.air NMB_FC_AIR=$R/obj/function_constant.air \
NMB_SCANOUT_AIR=$R/obj/scanout_convert.air NMB_YCBCR_AIR=$R/obj/ycbcr_convert.air \
	cargo build -q --release -j "${JOBS:-6}" --manifest-path "$W/Cargo.toml" --target-dir "$W/target"
cc -O1 -g -Wall -Wno-parentheses -I "$R/AdrenoMetal/bridge" "$HERE/calliope_bloom_test.c" "$W/target/release/libadreno_metal_bridge.a" \
	-lpthread -ldl -lm -o "$W/calliope_bloom_test"
rm -rf "$W/cache"; mkdir "$W/cache"
if [ -n "$SHIM" ]; then
	VK_DRIVER_FILES=$ICD LD_PRELOAD=$SHIM "$W/calliope_bloom_test" libvulkan.so.1 "$W/cache" "$LIB" nogpu
else
	VK_DRIVER_FILES=$ICD "$W/calliope_bloom_test" libvulkan.so.1 "$W/cache" "$LIB"
fi
