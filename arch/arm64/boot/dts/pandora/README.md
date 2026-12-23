# Xiaomi 17 Pro (`pandora`)

| | |
| --- | --- |
| Device | Xiaomi 17 Pro (`pandora`) |
| SoC | Snapdragon 8 Elite Gen 5 (`sm8850`); `soc.dtsi` |
| Build | `BOARD=pandora ./ios-hyper-build.sh` (see [README.md](../../../../../README.md)) |

The Xiaomi 17 Pro (`pandora`) shares the Xiaomi 17 Pro Max's (`popsicle`) SM8850 SoC, memory map, PMIC layout, buttons,
main touch controller (Synaptics S3910), GPU (Adreno 840), speakers (CS35L43), and WCN7880 Wi-Fi/Bluetooth combo chip.

## Differences from `popsicle`

| Area | `pandora` (Xiaomi 17 Pro) | `popsicle` (Xiaomi 17 Pro Max) |
| --- | --- | --- |
| Main panel | `q200 42 02 0a`, 1220 × 2656, 120 Hz, DSI 0, `fb-width = 1220` | `p2`, 1200 × 2608, 120 Hz, DSI 0, `fb-width = 1200` |
| Rear display | `q200 42 06 0a`, 572 × 904 on DSI 1 (`0xfd45c600`) | 596 × 976 on DSI 1 (`0xfd3f0400`) |
| Rear touch | FocalTech THP (`0x5572`) on the rear SPI engine (`drivers/board/rear_thp.h`) | Goodix GT9615 on the same bus |
| Haptics | PMIH010x SPMI haptics (`haptic-pmih010x`, `drivers/board/haptic_pmih.c`) | Cirrus Logic CS40L26 (`haptic-cs40l26`) |
| Battery | SOCCP PMIC GLINK fuel gauge (`drivers/board/soccp_battery.c`) | Voltage estimate (`drivers/board/vbat.c`) |
| Cameras | Front OV50M, ultra-wide OV50M, wide STX9500U (`CAM=5`; tele S5KJN5 skipped) | Front + 3 rear cameras |
| Video decode | SM8850 Iris VPU 4.0 hardware H.264/HEVC decoder (`drivers/board/iris_*.c`, `iris=`) | Software FFmpeg decoding |

No proprietary firmware, device tree blobs, or calibration files from the phone are committed to this repository;
`tools/ios-hyper/phone/pull-phone.sh` copies them locally from your own device in HyperOS.
