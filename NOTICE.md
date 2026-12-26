# Licences and third-party notices

## Our work

- `kernel/overlay/`, `kernel/patches/` and the parts of the kernel's tree kept at the top (`arch/arm64/kernel/`, `arch/arm64/include/`, `arch/arm64/configs/xnu/`, `crypto/`, `fs/`, `security/`; `kernel/lib.sh` lists them) modify and extend Apple's xnu, published under the Apple Public Source
  License 2.0, and are distributed under the same licence (`LICENSES/other/APSL-2.0`).
- `userland/` is HakiOS (hakios-xnu-kernel; the user space has since moved into it) with our changes; it keeps HakiOS's
  licence (`LICENSES/other/APSL-2.0`). So do `arch/arm64/boot/` and `kernel/deps/`, which were HakiOS's `xnuloader/` and
  `xnu-deps/`.
- `components/`: each file keeps the licence of where it came from. What came from `userland/` and `darwin/`
  (the Metal device and its compiler's tests, the camera's capture device, the audio plug-in, the libraries put
  into Darwin's programs) keeps HakiOS's, as above; `components/metal/plugin/` (hakios-metal) and the files with an
  `SPDX-License-Identifier` say their own.
- `tools/`, `workbench/`, `arch/arm64/boot/dts/`, `bench`, `build.config.*` of this repository and the documentation written
  for it: MIT (`LICENSES/preferred/MIT`).

## Files inside the kernel overlay that keep their own licence

- `fs/apfs/libdeflate/` (the tree's `bsd/miscfs/apfs/libdeflate/`), `apfs_deflate.c`: libdeflate, MIT (Eric Biggers; Google LLC)
- `fs/apfs/libzbitmap/`, `apfs_zbitmap.c`: libzbitmap, GPL-2.0+ OR MIT, taken under MIT (Corellium LLC)

## Linux

Our drivers (`bsd/dev/board/*.c`, `BoardGPU.cpp`, ...) name the Linux drivers whose register layouts and bring-up
order they follow (msm/adreno, qcom clocks and PHYs, cs35l41, spi-geni, ...). They are written for xnu, not copied.
The optional Wi-Fi build script (`kernel/lx/build.sh`) fetches Linux's ath11k
(BSD-3-Clause-Clear, with an ISC header) and FreeBSD's LinuxKPI headers (BSD-2-Clause).
Those fetched sources are not in this repository. The current Renoir configuration does not link
an external Wi-Fi object.

The Bluetooth controller's firmware is sent as Linux's Qualcomm Bluetooth driver (btqca.c) sends it (the files' TLV and ELF
forms, the segments of the vendor command 0xfc00, which answers a download mode leaves out): `board/bt_qca.h` is written
from what that driver does, not from its code.

## From the Nubia RedMagic 10 Pro port

Taken from the NX789J port of chashaochang on GitHub (at `c864744252b1`), with our changes, brought here by jiuyan660. Under the Mozilla
Public License 2.0 (`LICENSES/other/MPL-2.0`), that project's own licence, file by file:

- `drivers/iokit/MiniM2Scaler.cpp`; the surfaces outside the kernel's own memory in `drivers/iokit/MiniIOSurface.cpp`
- `components/store/appstore_corner_fix.c`, `components/power/battery_health.m`, `components/power/battery_health_core.h`; the
  guards against a missing path and a missing CarPlay service in `components/settings/tweak_prefs.m`

`components/metal/plugin/plugin/mtlb_llvm35_upgrade.c` and `.h` are of the nx789j-hakios-plus contributors, MIT
(`LICENSES/other/nx789j-hakios-plus.MIT`). The rates kept by the Wi-Fi driver (`external/ath12k/build.sh`, piece 44) follow its
patch to ath12k, BSD-3-Clause-Clear like ath12k.

## Other ports of Darwin to phones

What other ports found about Darwin's own side -- what its daemons ask a driver and what they do with the answer --
is credited where it is used, in the comment beside the code and in the commit: the OnePlus Nord 2 (MediaTek) port of
iOS, `frxncyyy/ios-denniz`, branch `nord2-port-20261116` (its kernel pieces under APSL-2.0, its own credits in its
LICENSES-AND-CREDITS.md), and through it HakiOS's MediaTek port: what bluetoothd opens and asks of a controller
(`board/bt_hci.h`, `board/bt_host.c`, `iokit/Kernel/BoardBluetooth.cpp`), Wi-Fi's RSSI bounds, the sandbox's
extensions, the application log's name alone. From its own findings, not its code: what holds locationd here (its FairPlay
signer waiting on fairplayd, `components/location/inject_locationd.c`) and the motor's tap as one short tick at a low
fixed gain (`board/haptic.c`, `haptic_tap_gain=`). Nothing of its GPU stack, which it says derives from sources whose licence it has not checked,
is taken; nor its device data.
Thirteen more are taken as ideas only, written anew here with nothing of its code or text, because what it wrote for them
is not, or not wholly, under the APSL by its own notes (a file of ios-sweet's, a file a patch adds, its own tools): a
floor under the clock (its piece 0530; `drivers/iokit/build_date.h`, `init/init.c`), `/private/var` named "apfs" to
fileproviderd (0734; `fs/ramfs/ramfs.c`), a container path for application extensions (0730;
`kernel/overlay/bsd/kern/kern_minimac.c`), the time of day kept by the PMIC's clock and a saved difference (0540;
`drivers/board/rtc.c`, `init/init.c`), dasd's 1970 modulation time taken out of a kept data volume (its dasdmod1;
`init/init.c`), fairplayd's restarts spaced out, where it takes the job out (its respawn1; `userland/userland/mkjobs.py`),
Messages' last build written for it (its 0277y; `darwin/userland/root26-darwin.sh`, `userland/userland/build.sh`),
Messages' BlastDoor told it is sandboxed (its 0277v; `kernel/overlay/bsd/kern/sandbox_blastdoor.h`, `kern_minimac.c`),
the IOSurfaces marked volatile counted, which its 0417 and 0418 purge (`drivers/iokit/MiniIOSurface.cpp`: only
counted here, nothing purged), the phone's orientation given to Darwin as orientation events of a sensor service, as
an iPhone's always-on processor gives it (its 0761; `userland/userland/src/hid_orientation.h`, `drivers/board/imu.c`),
the accelerometer's samples given to Darwin's motion stack as accelerometer events of Apple's own sensor service, in g
and at the rate the service is asked for, as far as the kernel reads them, and the gyroscope's rates beside them as
gyroscope events of Apple's own gyroscope service, in radians per second on the same axes (its 0760;
`userland/userland/src/hid_motion.h`, `userland/userland/src/hid_gyro.h`, `drivers/board/imu.c`), a charger plugged in or pulled out between two of the battery's rounds calling for a round at once (its 0703;
`drivers/board/plug_watch_core.h`, `drivers/board/adsp.c`), and how long the charge lasts, or until the battery is
full, said by Darwin's power source in minutes from the charge and an averaged current (its 0701;
`drivers/board/battery_core.h`, `drivers/board/battery.c`, `drivers/iokit/BoardBattery.cpp`).

## Excluded from this repository

Firmware and binaries of others are not repository content; `tools/check-publishable.sh` looks for them:
Apple's Darwin files and shaders, Qualcomm/Xiaomi firmware (ADSP, GPU, Wi-Fi, Bluetooth, touch), device trees,
prebuilt UEFI drivers, and the touch firmware header `focaltech_fw.h`
(make it from your own phone with `tools/mk-focaltech-fw.py`).

## ios-hyper: the projects this port uses

ios-hyper (the Xiaomi 17 Pro Max port) is built on everything above and on the projects below. The ones marked
*fetched* are downloaded at a pinned version by a recipe (`external/`, `uefi/build.sh`, `components/tweaks/tools/mk-jb.sh`)
and patched there; none of their code is kept here, except our patch files, which carry the licence of what they change.

| Project | Licence | How it is used |
|---|---|---|
| [HakiOS](https://github.com/oosexgang/hakios-xnu-kernel) (oosexgang) | APSL-2.0, MIT | The base of this repository: kernel, loader, user space, tools |
| Apple's [XNU](https://github.com/apple-oss-distributions/xnu) (xnu-12377.121.6) | APSL-2.0 | The kernel, *fetched* by `kernel/assemble.sh` |
| [Project Silicium](https://github.com/Project-Silicium/Mu-Silicium) Mu-Silicium and Device-Binaries | BSD-2-Clause-Patent (Mu); binaries as published | The phone's UEFI, *fetched*; the OnePlus 15's patched UFS driver and patches ported from its drivers |
| Microsoft [mu_basecore, mu_plus](https://github.com/microsoft/mu_basecore) | BSD-2-Clause-Patent | Mu-Silicium's base, *fetched* |
| dada's iOS port ([hakios-arm64e-dada](https://github.com/superboyyy/hakios-arm64e-dada)) | APSL-2.0, MIT, per patch | The Adreno 840 GPU driver's origin, Turnip's Darwin backend, the Wi-Fi bring-up |
| [UniXNU](https://github.com/UniXNU): AdrenoMetal, Adreno740, Ath12kWifi | MIT | Metal frontend, GPU interface header, Wi-Fi runtime, *fetched* |
| UniXNU's kernel patches ([UniXNU](https://github.com/UniXNU/UniXNU), `patches/xnu-12377`: arm64-hotpath-cache-idle, arm64-pmap-remove-batch, arm64-ui-critical-tg-ageout) | BSD-2-Clause-Patent, Copyright (c) 2026 UniXNU contributors | Inside `kernel/patches/0002-platform-arm64.patch` and `kernel/patches/0004-mach.patch`; the licence: [LICENSES/other/BSD-2-Clause-Patent](LICENSES/other/BSD-2-Clause-Patent) |
| UniXNU's Peach Wi-Fi core ([unixnu-wcn7860-wifidriver](https://github.com/u0er/unixnu-wcn7860-wifidriver)) | GPL-2.0-only | `drivers/board/Peach*`, kept here with their own SPDX headers (the radio of the Xiaomi 17 Ultra and of this phone) |
| [OneiOS](https://github.com/akshaynexus/OneiOS) at `8e4f942e`: its drivers/net/awdl, OneiOSAwdl.cpp and OneiOSAwdlNeighbor.c, themselves from [ios-on-switch-lmao](https://github.com/brunostjohn/ios-on-switch-lmao) (its drivers/SwitchWLAN) | BSD-2-Clause-Patent (those files' own headers), Copyright (c) 2026 akshaynexus and OneiOS contributors, Copyright (C) 2026 Bruno St John | AirDrop's Wi-Fi link: `drivers/board/awdl*.c` and `.h` (the AWDL engine as it is; `awdl0.c` ported to this kernel and radio) and `drivers/iokit/BoardAWDL.cpp`; the licence: [LICENSES/other/BSD-2-Clause-Patent](LICENSES/other/BSD-2-Clause-Patent) |
| [OneiOS](https://github.com/akshaynexus/OneiOS), runtime/bridges/haptics (akshaynexus), and [Zephyr](https://github.com/zephyrproject-rtos/zephyr)'s CS40L26 driver (Cirrus Logic) | MIT and Apache-2.0 | Ideas and facts, no code: how strength and sharpness are told apart by feel (`drivers/board/haptic_feel.h`), and where the vibration chip's firmware keeps its strength and its buzz (`drivers/board/haptic_cs40l26.c`) |
| [UniXNU-iceland](https://github.com/zhangxucheng018/UniXNU-iceland) (zhangxucheng018, ed9dc17) and [nx789j-hakios-ios26](https://github.com/GIT-LINCC/nx789j-hakios-ios26) (GIT-LINCC, 2399474) | BSD-2-Clause-Patent / MPL-2.0 (nx789j) | The end of a shutdown that hangs: `drivers/board/shutdown_guard.c`, `kernel/patches/0003-iokit.patch`, `0006-bsd-process.patch` (`shutdown_guard=1`) |
| nx789j-hakios-ios26 (hakios_ipa_v55.c) and [hackios-redmi-k80Pro-miro](https://github.com/fangliyan473-svg/hackios-redmi-k80Pro-miro) (7c434e2) | MPL-2.0 (nx789j), MIT (miro) | The order and width of the modem data path's doorbells, and QMAP flow control: `drivers/board/ipa.c` (`ipa_v55_fix=1`) |
| [QcomIris](https://github.com/UniXNU/QcomIris) (UniXNU, d037ff9), UniXNU-iceland (zhangxucheng018, ed9dc17, package/video; mzakamin-hub, a059578), [Linux](https://kernel.org) v7.3.3 drivers/media/platform/qcom/iris, and the shape of nx789j-hakios-ios26's calls (2399474) | GPL-2.0-only (QcomIris, Linux, iceland video), BSD-2-Clause-Patent, MPL-2.0 (nx789j) | The hardware video decoder: `drivers/board/iris_*.c` and `.h` (each file's first lines name its origin), `include/board/iris.h` (`iris=`) |
| QcomIris (UniXNU, b42b99f: the encoder's corrections in src/IrisSession.c, kernel/VtHost.cpp's HEVC record), y700-gen5-macos (juniorWee, 3aedc8a: package/BaldurVideo, the encoder's order of properties; patch 0091, the scaler's line buffer) | GPL-2.0-only, BSD-2-Clause-Patent | The hardware video encoder: `iris_enc=` (`drivers/board/iris_device.c`, `iris_session.c`, `iris_vpu_buffer.c`, `components/video/src/iris_encoder.c`) |
| [UniXNU-iceland](https://github.com/mzakamin-hub/UniXNU-iceland) (mzakamin-hub: its USB console, a059578), after UniXNU-piano's PianoDwc3 | BSD-2-Clause-Patent | The device half, cut down: `usb=` (`drivers/board/usb_console.c`); its icewake_votelog, the idea alone: `vote_census=1` (`drivers/board/rpmh_votes.h`) |
| y700-gen5-macos (juniorWee, 3aedc8a: BaldurPower/BaldurMemory.cpp, BaldurQcom/QcomRpmh.c) | BSD-2-Clause-Patent | `ddr_follow=` (`drivers/board/ddr_follow.h`, `ddr_follow_core.h`) |
| UniXNU-fuxi (2e82616: package/FuxiTapToWakeCore.h) | BSD-2-Clause-Patent | The waits of `tap_wake=1` (`userland/userland/src/tap_wake.h`) |
| iola1999/hackios-redmi-k90-annibale and onepluspad-2pro-macos (yzddmr6) | ideas and measurements, no code | `prime_rest=1` (`drivers/board/prime_rest.h`); `vote_census=1` |
| [UniXNU-iceland](https://github.com/mzakamin-hub/UniXNU-iceland) (mzakamin-hub, a059578), after [UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng) (1247dd5) and [ios-apollo](https://github.com/aTechGeekDev/ios-apollo) (c0b4400) | BSD-2-Clause-Patent, MIT | The GPU's power collapse between frames in `drivers/board/adreno_gen8.c` (`gpu8_ifpc=1`), and `drivers/board/cputop_tame_core.h` (`cputop_tame=1`) |
| [android_kernel_xiaomi_sm8735](https://github.com/xiaomi-onyx-dev/android_kernel_xiaomi_sm8735) (Xiaomi's charge manager, 09a5a27: its `mca` drivers) and [hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale) (iola1999, e14f98f; its kernel's `annibale_battery.c`) | GPL-2.0-only (Xiaomi), MIT (annibale) | The charging (`charge=N`): `drivers/board/sc8585.h` (the pump's registers and their order), `drivers/board/charge_control.h` (how the pump is started, held and stopped), `drivers/board/charge_policy.h` (the shape of the limits by temperature; the numbers are the phone's own device tree's) |
| unixnu-elden (Thxsry, dc8756a), [hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale) (iola1999, 6df923a), [iDroid](https://github.com/tiann/iDroid) (89b47d9), hakios-xnu-kernel (oosexgang, af2c289) | BSD-2-Clause-Patent (elden), MIT (annibale), GPL-3.0 (iDroid), APSL-2.0 / MIT (hakios) | `kernel/patches/0008-bsd-net.patch` (`necp_signid=1`); the battery's dictionaries in `drivers/iokit/BoardBattery.cpp` (`batt_intel=1`); `components/maps/inject_maps_widget.m` (`maps_widget=1`); the dead client's path in `components/location/inject_locationd.c` (`locd_pidpath=1`) |
| [UniXNU](https://github.com/UniXNU/UniXNU) (484b8a6: arm64-user-ssbs-default, native-at-par-sync, native-ktrace-bg-policy after UniXNU-caihong, arm-save-panic-info-null-guard, shutdown-initproc-fault-and-proc-rele-guard) and unixnu-elden (dc8756a: jetsam-wake-guard) | BSD-2-Clause-Patent | Small fixes in `kernel/patches/0002-platform-arm64.patch` and `0006-bsd-process.patch` |
| hakios-xnu-kernel (oosexgang, af2c289: `kernel/patches/0006-bsd-process.patch`, `kernel/patches/0005-vm.patch`, `tools/qemu-bench.sh`, `tools/qemu-init/bench.c`) | APSL-2.0, MIT | The workloop owner hint of iOS 27's libdispatch (`wl_hint=1`: `kernel/patches/0006-bsd-process.patch`), freed pages reused first (`vm_free_hot=1`: `kernel/patches/0005-vm.patch`), `tools/qemu-bench.sh` and `tools/qemu-init/bench.c` |
| [UniXNU](https://github.com/UniXNU/UniXNU) (484b8a6: arm64-ccidx-cache-info, arm64-memorystatus-idle-warn, macos-perf-strip-dev-overhead) | BSD-2-Clause-Patent | `ccidx=1`, `memstat_idle_warn=1` and `KERNEL_LEAN` (`kernel/patches`, `kernel/build.sh`) |
| [asoft-hosted](https://github.com/alpersamur3/asoft-hosted) (alpersamur3, 1fdda34: 0078-dyld-rw-data-const, after OneiOS 0082) | MIT, APSL-2.0 (the file it changes) | `dyld_rw_const=1` (`kernel/patches/0006-bsd-process.patch`) |
| [UniXNU-iceland](https://github.com/mzakamin-hub/UniXNU-iceland) (mzakamin-hub, a059578: ipcc.c, pcie.c, iceirq.c), after [UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng) (9a69dc2), and [UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro) (lenzhang, 5ba8df8) | BSD-2-Clause-Patent | `irq_ipcc=1`, `wifi_irq=1`: `drivers/board/irq_wait.c`, `ipcc_irq.c`, `pcie_msi.c`; register facts from Linux ath12k, pcie-qcom.c (ba4a2e2317b9) and kaanapali.dtsi |
| UniXNU's fuxi port, UniXNU-fuxi (4310b1b: package/WifiProtocol.h, WifiNet.cpp, WifiScanPolicy.h, WifiLink.h; 78f01e4 and f4c8e28: package/fuxi-sensord.m; cd338c7: FuxiTouchProbe.cpp; 5e2dcc0: package/ShengBattery.cpp; afc41c5: the decrypt patch) | BSD-2-Clause-Patent / MIT per file; none found for afc41c5 | `drivers/board/pk_scan.h`, `apple80211.c`, `PeachWmi.c`, `touch_hold.h`; `userland/userland/src/fusion_report.h`, `hid_fusion.h`; `BoardBattery.cpp`; `decrypt_fatal` |
| [OneiOS](https://github.com/akshaynexus/OneiOS) (3a000d4: runtime/ikernel/src/wifi.rs; oneios-hosted 0060 and 0037) | MIT | Facts and ideas, no code: `wifi_evfilter`, `wifi_ioc_more`, `init/ls_keep.h` |
| ath12k (wmi.h, wmi.c, reg.c) as wuxianlin/hakios_devices_dodge (a13be6f) has it | as Linux's ath12k | Layout of the active scan and stop commands: `drivers/board/PeachWmi.c` |
| [hackios-xnu-kernel](https://github.com/iola1999/hackios-xnu-kernel) (iola1999, 8df78e8) | APSL-2.0 | `delay_spin_us`; `fs/apfs/apfs_device.h`; `drivers/board/frame_core.h`, `swap_core.h` |
| [hackios-xnu-userland](https://github.com/iola1999/hackios-xnu-userland) (iola1999, 6467195: tools/mesa/rebase-26/0038) | MIT (Mesa's code) | `external/turnip/mesa-gen8-pvtmem.patch` |
| [onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) (yzddmr6: userland/metal/mesa/0010, 0007, 0008) and [iDroid](https://github.com/tiann/iDroid) (tiann, 9e0267c) | MIT (Mesa's code) | `external/turnip/mesa-submit-failures.patch`, `mesa-compositor-passes.patch` |
| [hackios-xnu-userland](https://github.com/iola1999/hackios-xnu-userland) (iola1999, e221e51: tools/mesa/rebase-26/0041 to 0047 and their test; from onepluspad-2pro-macos) | MIT (Mesa's code) | `external/turnip/mesa-ir3-fixes.patch`, `test/ir3_fixes.c` |
| UniXNU-wuji (K1ym, 20c579f) | none found | The idea of `gpu_tlbva` (no code): `drivers/board/adreno_gen8.c` |
| hakios-thyme (printlndarling, 9534cf1) | none found | The idea of `clock_still` (no code): `components/homescreen/sb_homescreen.m` |
| DannerTomas's port to the Xiaomi 17 Pro Max, "byron" (its patch 0019) | as HakiOS | `bl_smooth`: `drivers/board/backlight_core.h`, `backlight.c` |
| [onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) (yzddmr6, 32a9fa3) | as that project | Damaged pictures are dropped: `components/video/src/vtparavirt.c` |
| [ios-hyper](https://github.com/lakemonth/ios-hyper) (lakemonth, 0e76e66, 9d8bb90), a port to the Xiaomi 17 | as ios-hyper | `drivers/board/PeachHtt.c` (block-ack notices), `charge_policy.h` (quick chargers, pads), `components/camera/src` (handlers, lens change, cached pictures) |
| [ios-hyper](https://github.com/melvincarroz/ios-hyper/pull/28) pull request 28 | as ios-hyper | `lockdown_nofp` (`components/name/inject_name.c`), the USB controller left to the kernel (`arch/arm64/boot/src/commands.c`) |
| [ios-hyper](https://github.com/lakemonth/ios-hyper) (lakemonth, f984e3f) | as ios-hyper | wifid's DEAUTH leaves the network (`drivers/board/apple80211.c`) |
| Linux, its llcc-qcom.c and a8xx_gpu.c, and onepluspad-2pro-macos (yzddmr6, 13545f4, e85bb83, 293672d) | GPL-2.0 (numbers and order only); BSD-2-Clause-Patent | `llcc8` (`drivers/board/llcc8.h`) |
| [hackios-xnu-kernel](https://github.com/iola1999/hackios-xnu-kernel) (iola1999, 12a0a6f) | APSL-2.0 | Empty values of a surface (`drivers/iokit/MiniIOSurface.cpp`) |
| y700-gen5-macos (juniorWee, 3aedc8a: patch 0122) and [onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) (yzddmr6, f28ed30; k27/0065 by UniXNU-piano) | BSD-2-Clause-Patent | `wi_tg_release`, `vm_ungobble` (`kernel/patches`); the warning about the cluster's retention |
| hakios-oneplus-ace6 (iidamie, 0829bd7: docs/analysis/microphone-01.md) | facts, no code | `mic_prm_awake` (`drivers/board/sm8850_dsp.c`) |
| UniXNU NativeIOA2Audio (3f9f46f) and nx789j-hakios-ios26 (GIT-LINCC, 2399474: userland/audio_plugin.c) | MIT; MPL-2.0 | `audio_receiver` (`components/audio/audio_plugin.c`) |
| metal2vulkan's own later commits accb55a93, 296dcff39 (steelbrain) and 95f444502 (Anees Iqbal) | as metal2vulkan | `external/metal2vulkan/metal2vulkan-2d78-ours.patch`, `metal2vulkan-2d78-release.patch` |
| [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (steelbrain) | GPL-2.0-or-later / LGPL-3.0-or-later | Metal on Vulkan, *fetched* |
| the same at 43e08512 (2026-12-26), with `M2V_NEW=1` | as metal2vulkan | *fetched*; ours over it: `external/metal2vulkan/metal2vulkan-43e08512-ours.patch`, `metal2vulkan-43e08512-depth.patch` (ios-hyper's), `metal2vulkan-43e08512-idroid.patch` (3 of iDroid's, their authors named), `adrenometal-m2v-43e08512.patch` |
| [iDroid](https://github.com/tiann/iDroid) (its authors, d309135), `gpu/patches/metal2vulkan` | GPL-2.0-or-later / LGPL-3.0-or-later, as metal2vulkan | Its 90 metal2vulkan patches, their authors named: `external/metal2vulkan/metal2vulkan-2d78-idroid.patch` |
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (Turnip, OSMesa, zink, ir3) | MIT | GPU driver and OpenGL, *fetched* |
| Corrections for Mesa's Turnip on gen8 as [OneiOS](https://github.com/akshaynexus/OneiOS) `3a000d4` (userland/metal), Droid-VM/UniXNU `fb9fb47` and [UniXNU](https://github.com/UniXNU/UniXNU) `484b8a6` (patches/mesa) carry them, and Mesa's own later commits | BSD-2-Clause-Patent; MIT | `external/turnip/mesa-gen8-fixes.patch` (boot-arg `tu_gen8`), each change names its origin |
| [UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro) (lenzhang) `db63836`, NativeBridgeMetalFrontend.mm | GPL-2.0-or-later | the GPU family answered by calling image: `external/metal2vulkan/adrenometal-nanouniverse.patch` (boot-arg `m2v_aegir`) |
| [MoltenVK](https://github.com/KhronosGroup/MoltenVK) 1.2.11 | Apache-2.0 | Its API headers only, *fetched* |
| [Linux](https://kernel.org) 7.0.14 ath12k, MHI, QMI | BSD-3-Clause-Clear, GPL-2.0 (MHI/QMI) | The Wi-Fi driver, *fetched*, compiled into one object |
| [FFmpeg](https://github.com/FFmpeg/FFmpeg) n7.1 (H.264, HEVC decoders) | LGPL-2.1-or-later | Software video decoding, *fetched* |
| [ipatool](https://github.com/majd/ipatool) (majd) | MIT | App Store sign-in and downloads, *fetched*; also the engine of upstream HakiOS's `sapd` |
| [unfairplay](https://github.com/DrWhax/unfairplay) (DrWhax) | MIT | Decrypting downloaded apps, *fetched* |
| [Unicorn](https://github.com/unicorn-engine/unicorn) 2.1.4 | GPL-2.0 | Emulator inside ipatool and sapd, *fetched* |
| [Procursus](https://github.com/ProcursusTeam/Procursus) bootstrap and packages, [Sileo](https://github.com/Sileo/Sileo), [ElleKit](https://github.com/evelyneee/ellekit) | per package (BSD, MIT, GPL ...) | `/jb`, *fetched*; ldid, libplist, libiosexec, OpenSSL's libcrypto for the installer |
| [ldid](https://github.com/ProcursusTeam/ldid) | AGPL-3.0 | Signing, *fetched* (Procursus package) |
| [theos](https://github.com/theos/theos) and its iPhoneOS 16.5 SDK | per component | Toolchain on the build machine (not distributed) |
| [ipsw](https://github.com/blacktop/ipsw) (blacktop) | MIT | Unpacking Apple's IPSW on the build machine |
| [arm64-opencore](https://github.com/shimoku74/arm64-opencore) (shimoku74) | APSL-2.0 | `drivers/iokit/MiniIOHIDResource.cpp` and `drivers/board/hid.c` (Bluetooth keyboards), and what iOS 27 asks of IOSurface (`drivers/iokit/MiniIOSurface.cpp`) |
| [OneiOS](https://github.com/akshaynexus/OneiOS) at `3a000d4c` (tools/sapd/compat/OneiOSAppleID.mm), [UniXNU](https://github.com/UniXNU/UniXNU) at `484b8a6c` (scripts/apple-auth-compat/) and [nx789j-hakios-ios26](https://github.com/GIT-LINCC/nx789j-hakios-ios26) at `2399474b` (userland/inject_store26.m, userland/redwood_anisetted.mm, scripts/apns/) | BSD-2-Clause-Patent (OneiOS, UniXNU), MPL-2.0 (nx789j) | `components/apple-id/src/{inject_applecompat.m,apple_auth_hooks.m,hakios_anisetted.mm,hakios_anisette_util.h}`, `external/anisetted/`, `tools/apple-auth/`, and the end of the reverse push wait in `inject_store.m` (store_session=1) |
| [apple-auth](https://github.com/apple-auth/apple-auth) v0.1.3 (`98c862f7bebc`) and [MbedTLS](https://github.com/Mbed-TLS/mbedtls) 3.6.2 | MIT (apple-auth), Apache-2.0 (MbedTLS) | Clean-room ADI provisioning/OTP and cryptography for `hakios-anisetted` (`external/anisetted/build.sh`), *fetched* |
| [hostap](https://w1.fi/hostapd/) (Jouni Malinen) and Linux' ath12k | BSD-3-Clause (hostap), BSD-3-Clause-Clear (ath12k) | WPA3 (`drivers/board/PeachSae.c`, `PeachStation.c`): written here after IEEE 802.11-2020; hostap's copy of the standard's J.10 numbers is in `workbench/peach_sae_test.c`, and how the firmware takes and gives protected management frames follows ath12k |
| [UniXNU AppleAuthStore](https://github.com/UniXNU/AppleAuthStore) at `6721554` | MPL-2.0 | `components/apple-id/src/{compat_policy.h,fpdec.c,fpdec.h,fairplay_variant_compat.m,fp_dead_xpc.h}`, `external/nac-sapd/`, `drivers/board/FairPlayPager*`, the csops TeamID change in `kernel/patches/0006-bsd-process.patch`, anisetted FairPlay routes and their host tests |
| [tiann/iauth](https://github.com/tiann/iauth) at `88c16e9` and [WindySha/iOSStore](https://github.com/WindySha/iOSStore) at `9883225` | GPL-3.0-or-later (iauth), MIT (iOSStore) | `external/nac-sapd/hakios_appleaccount_nacd.mm`, the ARM64 AppleAccount NAC engine and the IPSW/APFS/dyld-cache loader built by `external/nac-sapd/build.sh`; AppleAccount itself is fetched from Apple on demand and never committed |
| [EthanArbuckle/fairplay-decrypt](https://github.com/EthanArbuckle/fairplay-decrypt) at `d81d98b` | GPL-3.0 | Independent Python oracle used by `workbench/fairplay_differential.py` and `fairplay_differential_oracle.c`; fetched only when the differential test is requested |
| [ios-redfin](https://github.com/DenialOfGravity/ios-redfin) (DenialOfGravity) and other Darwin phone ports | MIT / APSL-2.0 | Ideas for calls, location and modem bridging, credited beside the code |

Data that comes from **your** phone or from Apple is never part of this repository; the build makes it from your own
copies: the firmware of the modem, audio DSP, Wi-Fi/Bluetooth and GPU, the UEFI drivers, the device tree, the sensor and
audio calibration (`drivers/board/sm8850_adsp_{graph,graph_rec,voice,callrec}.h` are generated from your phone's calibration
database), iOS itself (from the IPSW you download) and Face ID's face models (from Apple's iOS 16.5 download).
