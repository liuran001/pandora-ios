# pandora-ios

English · [中文](README.zh.md)

iOS 27 on the **Xiaomi 17 Pro** (*pandora*) and **Xiaomi 17 Pro Max** (*popsicle*) (Snapdragon 8 Elite Gen 5 / SM8850),
next to HyperOS. A boot menu on the phone starts either one: HyperOS stays as it is, iOS runs from a storage area of its own.

`pandora-ios` is an independent project based on [ios-hyper](https://github.com/melvincarroz/ios-hyper) and
[HakiOS](https://github.com/oosexgang/hakios-xnu-kernel), adding full **Xiaomi 17 Pro (`pandora`)** board support,
PMIH010x haptics, SOCCP battery fuel-gauge readings, Dual SIM, Personal Hotspot, SM8850 Iris VPU 4.0 hardware video
decoding, call recording, and an on-device Apple ID / iCloud compatibility stack.

Built on Apple's open-source XNU kernel with what it takes to run Darwin on Qualcomm
phones and many other open projects: [NOTICE.md](NOTICE.md) credits them all.

**Nothing of Apple's, Xiaomi's or Qualcomm's is in this repository.** You build everything on your own computer from
files you have: Apple's iOS download (IPSW) and your own phone's firmware, which a script copies off the phone.

> This is an experimental, unofficial project. It needs an unlocked bootloader and root. You can always go back to
> HyperOS as both operating systems co-exist on the device (see the guide), use it at your own risk.

> **Tested on HyperOS 3 (OS3.0.319.0) and HyperOS 4 (OS4.0.8.0, OS4.0.10.0).** Other versions may behave differently. If you are
> unable to install it on your device, please
> [open an issue](https://github.com/liuran001/pandora-ios/issues/new?template=bug.yml) with your exact HyperOS version
> (Settings > About phone) and where it stops: an error from a script (its text), no boot menu, the menu but iOS never
> starts, or straight back to HyperOS.

> **WARNING:** A user has reported receiving an account ban after using WeChat. Use WeChat at your own risk.

## Start here

**[The step-by-step guide](Documentation/ios-hyper-guide.md)**: what you need, how to build, how to install, how to undo.

**On Windows, a program does it with you:** download this project (**Code > Download ZIP**), unpack it and double-click
`tools\ios-hyper\windows\ios-hyper.cmd`. It checks your PC and phone, downloads iOS from Apple, builds, and asks before every
step that writes to the phone ([more](Documentation/ios-hyper-guide.md#the-easy-way-on-windows)).
It is new: its build was tested on a fresh Ubuntu, its phone steps not yet on a real phone, so back up first.

In short:

```sh
tools/ios-hyper/phone/pull-phone.sh ~/ios-hyper-phone      # your phone's files (phone in HyperOS, read only)
echo "IPSW=$HOME/iPhone12,1_27.0_24A437_Restore.ipsw" >  ios-hyper.conf
echo "PHONE_PULL=$HOME/ios-hyper-phone"              >> ios-hyper.conf
echo "BOARD=pandora"                                 >> ios-hyper.conf   # pandora (17 Pro) or popsicle (17 Pro Max)
./ios-hyper-build.sh                                       # everything else is fetched and built
```

## What works

What changed since the first release, by date: [CHANGELOG.md](CHANGELOG.md).

Each item has been checked on the developer's phone.

| Area | |
|---|---|
| Boot | A boot menu on the phone's startup: HyperOS, iOS, Restart, Shut Down; Volume up/down keys move, Power confirms your selection. No computer needed: iOS starts and runs unplugged. HyperOS is left as it is |
| Install | iOS's system on the phone's own storage as an Android DSU image (64, 128 or 256 GB, from HyperOS's free space): installed from HyperOS (`gsi_tool`, root), no repartitioning, removed again with `gsi_tool wipe`. iOS's data (apps, photos, settings) is kept between restarts |
| Display | 120 Hz; the display engine reads iOS's frames directly, with no copy by the processor; rotation. The phone presents itself as an iPhone 18 Pro Max (iPhone19,3): Dynamic Island, the screen's corners, the status bar's layout |
| Low Power Mode | iOS's switch (Settings > Battery) holds the processor and the GPU back and rests the two fastest cores |
| Brightness | The brightness slider in Control Center and Settings sets the panel's real brightness |
| Light Sensor | Auto-Brightness from the phone's ambient light sensor |
| Touchscreen | Multitouch |
| Volume / Power Buttons | Volume up and volume down; Power locks and wakes the phone and confirms selections in the boot menu |
| Vibration / Haptics | The vibration motor: PMIH010x SPMI haptics on Xiaomi 17 Pro (`pandora`) and CS40L26 on 17 Pro Max (`popsicle`) |
| Battery | SOCCP PMIC GLINK fuel-gauge readings and Battery Health reporting on `pandora` (`soccp_battery.c`); voltage estimate on `popsicle` |
| Flashlight | Adjustable brightness; from Control Center or the lock screen |
| Rear display | The second screen on the back (572 × 904 on `pandora`, 596 × 976 on `popsicle`): now playing (music), timer, clock, charging; a Control Center button (tap: on/off, hold: brightness); touch gestures on the rear screen. Mirroring the main screen to it for games is there, off by default (`rear_mirror=2`) |
| Graphics | The Adreno 840 through Mesa's Turnip (Vulkan): iOS's interface and apps draw with Metal; OpenGL ES apps and games through Mesa's zink |
| Wi-Fi & Hotspot | The phone's WCN7880 through Linux's ath12k driver and UniXNU's Peach core (split 2.4/5 GHz scan): joins saved networks by itself after a reset of the Wi-Fi chip; 5 GHz first, with Wi-Fi 6 on 80 MHz; Personal Hotspot (`hotspot=1`) |
| AirDrop | Sending to and receiving from a Mac or an iPhone nearby, over the Wi-Fi chip's second radio while Wi-Fi stays connected on 2.4 GHz; not yet while Wi-Fi is on 5 GHz (`nw_pk_5ghz=0` keeps Wi-Fi on 2.4 GHz). Devices meet with an AirDrop code the first time. New: off unless built with `BOOT_ARGS_EXTRA="awdl=1 nw_pk_5ghz=0"`; about 450 KB/s to a Mac |
| Bluetooth | Pairing; Mirroring; Audio to headphones and speakers; Keyboard and controller support |
| Calls | VoLTE: incoming and outgoing calls, answer, hang up, speakerphone, call recording |
| Cellular | Mobile data (5G/LTE), Dual SIM support, SMS & MMS notifications through Messages, Cellular and Personal Hotspot rows in Settings |
| Sound | Speakers both work; Microphone is functional |
| Cameras | Front camera and back cameras (wide, ultra-wide and telephoto on `popsicle`; front, ultra-wide and wide on `pandora` with `CAM=5`) with a custom ISP |
| Passcode | The lock screen's passcode |
| Face ID | Enrollment in Settings and unlocking the lock screen with the front camera |
| Sensors | Rotation, proximity (the screen off at the ear), raise to wake, compass, motion |
| GPS | The modem's GPS, into iOS's location services for every app |
| Video | H.264 and HEVC hardware decoding via Qualcomm Iris VPU 4.0 on `pandora` (`iris=`) and software decoding (FFmpeg) |
| Files | The Files app with persistent storage (On My iPhone) and Recently Deleted |
| Apps | Decrypted IPAs install directly through an option in wiggle mode on the home screen |
| App Store | Apple's own App Store with fully functional downloads and installs through user's Apple ID |
| iCloud & Apple ID | On-device clean-room loopback Anisette-v3 daemon (`hakios-anisetted`) + Apple auth compatibility layer, plus optional macOS APNs/NAC helper tools ([tools/apple-auth/README.md](tools/apple-auth/README.md)) |

## Games

iOS games draw with Metal or with OpenGL ES. On this phone both end up on the Adreno 840 through Mesa's Turnip. All four games below run smoothly at their default frame rates. Several other games were tested and run flawlessly as well, including PUBG Mobile, Hungry Shark Evolution, Roblox, Angry Birds and Subway Surfers.

WARNING: Delta Force suspended my account instantly due to the unusual environment and their strict anti-cheat during testing.

| **Geometry Dash** · OpenGL ES | **Minecraft** · OpenGL ES |
|---|---|
| <img src="Documentation/screenshots/games/geometry-dash.jpg" width="420" alt="Geometry Dash"> | <img src="Documentation/screenshots/games/minecraft.jpg" width="420" alt="Minecraft"> |

| **Genshin Impact** · Metal | **Call of Duty: Mobile** · Metal |
|---|---|
| <img src="Documentation/screenshots/games/genshin-impact.jpg" width="420" alt="Genshin Impact"> | <img src="Documentation/screenshots/games/call-of-duty.jpg" width="420" alt="Call of Duty: Mobile"> |

## Not yet

- Siri and Apple Intelligence. The look can be switched on (`siri_look=1`, off by default), without the features behind it.
- A USB cable to a computer as with an iPhone: in the build, off, and not yet run on `pandora` (`usb_apple=1`).
- Pedometer (step counting), NFC reader.
- CarPlay, Touch ID.
- Telephoto camera (`S5KJN5`) on Xiaomi 17 Pro (`pandora`).
- iCloud Keychain / Advanced Data Protection (no Apple SEP hardware).

## Layout

The repository is HakiOS's tree ([Documentation/hakios.md](Documentation/hakios.md) maps it) with what this port adds:

| Path | What |
|---|---|
| `ios-hyper-build.sh` | The one build command |
| `tools/ios-hyper/` | Boot image tools (`mkbase.py`, `mkrecovery.py`, `mkavbfooter.py`); `phone/`: what runs with or on the phone |
| `external/` | Recipes for the outside projects, each fetched at a pinned version with our patch ([external/README.md](external/README.md)) |
| `uefi/` | The phone's UEFI: Project Silicium's Mu-Silicium with this port's device package and patches |
| `arch/arm64/boot/dts/pandora/`, `arch/arm64/boot/dts/popsicle/` | The Xiaomi 17 Pro and 17 Pro Max device packages |
| `tools/apple-auth/` | Optional macOS helpers for standalone APNs identity minting and first-sign-in NAC relay |
| `drivers/board/` | The phone's drivers (display, GPU, touch, Wi-Fi, modem, audio, cameras, sensors) |
