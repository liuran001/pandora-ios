#!/bin/bash
# external/metal2vulkan/build.sh: Metal on Vulkan for the window server and apps (the Metal plug-in's GPU path,
# boot-arg metal_m2v=1): UniXNU's AdrenoMetal frontend (Objective-C++) over steelbrain's metal2vulkan (Rust) over Turnip
#   -> $EXT/m2v/out/frontend.o and $EXT/m2v/out/libadreno_metal_bridge.a, which darwin/userland/metal27.sh links into
#      the Metal plug-in (HakiosMetal)
#
# Sources (all fetched):
#   AdrenoMetal   https://github.com/UniXNU/AdrenoMetal at bfb49d4 (MIT), with adrenometal-bfb49d4.patch: upstream HakiOS's
#                 iOS 16 SDK changes (tools/m2v/adrenometal-ios16.patch) and ours (Turnip surface naming, rotated
#                 surfaces, video surfaces, grey+alpha images, GPU wait limits, Core Image's kernels from source, no
#                 archive lookup where no archive holds anything: the first-use stutter, colour render targets that
#                 shaders may read, as on Apple's GPUs: the wallpaper settings' Home Screen preview). Then
#                 adrenometal-tile-hints.patch: a pass that only says how large Apple's tiles are is drawn, not refused
#                 (the Astronomy wallpapers were black). Then adrenometal-nanouniverse.patch: with boot-arg m2v_aegir=1
#                 those wallpapers are told MTLGPUFamilyApple4 and draw their glow (test/calliope-bloom.sh on the host).
#                 adrenometal-surface-target.patch: an app's surface texture may be rendered into, whatever it says (MapKit's snapshots)
#                 adrenometal-memoryless.patch: with boot-arg m2v_memoryless=1 memoryless multisampled textures are not stored
#   metal2vulkan  https://github.com/steelbrain/metal2vulkan at 2d78d33a (GPL-2.0-or-later / LGPL-3.0-or-later; iDroid's pin), with
#                 metal2vulkan-2d78-idroid.patch (same licence): the 90 patches of iDroid (https://github.com/tiann/iDroid,
#                 gpu/patches/metal2vulkan at d309135, by its authors, named in the file), as they are. Then
#                 metal2vulkan-2d78-ours.patch: what is ours (GPU wait limits, a pipeline cache file per process, linked
#                 pipelines kept, a refused command buffer's place in its queue given back, read-only host memory; a
#                 pipeline's reflection is never refused for one argument's type: Weather's background; a pass draws into a
#                 texture that does not say RenderTarget too: MapKit's snapshots; framebuffer fetch in tile memory only with
#                 boot-arg m2v_ordered=1) and 2 later corrections of its own runtime (named in the file);
#                 and metal2vulkan-2d78-release.patch, one more. Then metal2vulkan-2d78-depth.patch, of ios-hyper: depth and stencil
#                 of two textures, depth read by its own pass, older shader records (Call of Duty: Mobile, Genshin Impact, PUBG
#                 Mobile). Tests are left out of all.
#                 With M2V_NEW=1 (into $EXT/m2v-new, not run on the phone yet): at 43e08512 (2026-12-26, its newest then) with
#                 metal2vulkan-43e08512-ours.patch: what of ours that version has no answer of its own to;
#                 metal2vulkan-43e08512-depth.patch, as above; and metal2vulkan-43e08512-idroid.patch: 3 of iDroid's 90 (a colour
#                 a pass does not load begins at zeros, which Core Animation takes for granted; two-plane XR10 blending).
#                 AdrenoMetal then takes adrenometal-m2v-43e08512.patch too (what that version names otherwise).
#   Rust crates   from crates.io, at the versions of Cargo.lock
#   Vulkan headers  Mesa's include/ (external/turnip/build.sh fetches Mesa)
# ios16-compat.h: upstream HakiOS's (tools/m2v): what AdrenoMetal takes from the iPadOS 17 SDK that 16.5's has not.
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/metal2vulkan
RUST=1.99.1           # the Rust release the phone's build used
export PATH=$HOME/.cargo/bin:$PATH
ext_need llvm sdk git
command -v rustup > /dev/null || ext_die "no rustup (https://rustup.rs)"
# the installed toolchain that is Rust $RUST with the iOS target, by its name ($RUST, or stable / the default when that
# is $RUST): only installed ones are asked (rustup run would install a missing one without a word)
RUSTUP_TOOLCHAIN=
for tc in $(rustup toolchain list | awk '{print $1}'); do
	[ "$(rustup run "$tc" rustc --version 2>/dev/null | awk '{print $2}')" = $RUST ] || continue
	rustup target list --toolchain "$tc" --installed 2>/dev/null | grep -qx aarch64-apple-ios || continue
	RUSTUP_TOOLCHAIN=$tc; break
done
[ -n "$RUSTUP_TOOLCHAIN" ] || ext_die "no Rust $RUST with the iOS target: rustup toolchain install $RUST --target aarch64-apple-ios"
export RUSTUP_TOOLCHAIN
M2V_PIN=2d78d33a4aeacb7a25ba39c3d42dea265a008d6a
M2V_PATCHES=("$HERE/metal2vulkan-2d78-idroid.patch" "$HERE/metal2vulkan-2d78-ours.patch" "$HERE/metal2vulkan-2d78-release.patch" "$HERE/metal2vulkan-2d78-depth.patch")
B=$EXT/m2v
if [ "${M2V_NEW:-0}" = 1 ]; then
	M2V_PIN=43e08512976ea866584c3dce6123c9867f53e64b; M2V_PATCHES=("$HERE/metal2vulkan-43e08512-ours.patch" "$HERE/metal2vulkan-43e08512-depth.patch" "$HERE/metal2vulkan-43e08512-idroid.patch"); B=$EXT/m2v-new
	AM_NEW=$HERE/adrenometal-m2v-43e08512.patch
fi
AM_PIN=bfb49d4e7230e03898a51dea0d51c2ba79e69645
MESA=$EXT/turnip/mesa
[ -f "$MESA/include/vulkan/vulkan.h" ] || ext_die "no Mesa in $MESA: external/turnip/build.sh first"
A=$B/AdrenoMetal; S=$B/metal2vulkan
mkdir -p "$B/out" "$B/obj" "$B/bridge"
ext_git https://github.com/UniXNU/AdrenoMetal.git $AM_PIN "$A" "$HERE/adrenometal-bfb49d4.patch" "$HERE/adrenometal-tile-hints.patch" "$HERE/adrenometal-nanouniverse.patch" "$HERE/adrenometal-surface-target.patch" "$HERE/adrenometal-memoryless.patch" ${AM_NEW:+"$AM_NEW"}
ext_git https://github.com/steelbrain/metal2vulkan.git $M2V_PIN "$S" "${M2V_PATCHES[@]}"
cd "$B"
"$LLVM/llvm-as" -o obj/runtime_examples.air $S/crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll
"$LLVM/llvm-as" -o obj/function_constant.air $S/crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll
"$LLVM/llvm-as" -o obj/scanout_convert.air $A/shaders/scanout_convert.ll
"$LLVM/llvm-as" -o obj/ycbcr_convert.air $A/shaders/ycbcr_convert.ll
# the shader cache's folder on the phone is named by this: another translator or patch (each one counts), another folder
RID=$( { echo "$M2V_PIN"; cat "${M2V_PATCHES[@]}"; } | sha256sum | cut -c1-32)
cat > bridge/Cargo.toml <<EOF
[package]
name = "adreno-metal-bridge"
version = "0.1.0"
edition = "2024"
rust-version = "1.98"
[workspace]
[lib]
crate-type = ["staticlib"]
path = "$A/bridge/NativeMetalBridge.rs"
[dependencies]
metal2vulkan = { path = "$S/crates/metal2vulkan", features = ["ash"] }
metal2vulkan-runtime = { path = "$S/crates/metal2vulkan-runtime" }
libc = "0.2"
sha2 = { version = "0.10", features = ["asm"] }
[profile.release]
panic = "unwind"
debug = 1
lto = "fat"
codegen-units = 1
EOF
cp "$HERE/Cargo.lock" bridge/Cargo.lock
CC_aarch64_apple_ios=$LLVM/clang CFLAGS_aarch64_apple_ios="-target arm64-apple-ios16.0 -isysroot $SDK" \
AR_aarch64_apple_ios=$LLVM/llvm-ar IPHONEOS_DEPLOYMENT_TARGET=16.0 SDKROOT=$SDK \
NMB_RUNTIME_ID=$RID NMB_COMPONENT_ID=m2v-$RID NMB_FIXTURE_AIR=$B/obj/runtime_examples.air \
NMB_FC_AIR=$B/obj/function_constant.air NMB_SCANOUT_AIR=$B/obj/scanout_convert.air NMB_YCBCR_AIR=$B/obj/ycbcr_convert.air \
	cargo build --locked --release --manifest-path bridge/Cargo.toml --target aarch64-apple-ios --target-dir target > cargo.log 2>&1 ||
	{ grep -E '^error|^warning: unused' -A6 cargo.log | head -40; tail -15 cargo.log; ext_die "cargo failed ($B/cargo.log)"; }
cp target/aarch64-apple-ios/release/libadreno_metal_bridge.a out/
"$LLVM/clang++" -target arm64-apple-ios16.0 -isysroot $SDK -O2 -std=c++17 -fobjc-arc -Wno-deprecated-declarations \
	-include "$HERE/ios16-compat.h" -include "$A/ios16-compat-bfb49d4.h" -I $A -I "$MESA/include" \
	-x objective-c++ -c $A/NativeBridgeMetalFrontend.mm -o out/frontend.o
echo "  metal2vulkan: $B/out: frontend.o ($(stat -c %s out/frontend.o) bytes), libadreno_metal_bridge.a ($(stat -c %s out/libadreno_metal_bridge.a) bytes)"
