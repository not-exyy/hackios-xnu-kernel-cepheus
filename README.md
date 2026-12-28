<img align="right" src="Documentation/assets/menu-1.png" width="220" alt="Emulated OpenPick menu with the portable iOS disk selected">

# iOS on the Xiaomi Mi 9

HakiOS runs iOS 27.2.1 on the Xiaomi Mi 9 (`cepheus`, Snapdragon 855, `xnu-12377.121.6`). On hardware, the boot menu started both Android 11 and iOS. The [preview](guide/English/picker.md) shows the portable theme rendered in an emulator.

## Language

**English** · [Українська](guide/Ukrainian/README.md) · [Русский](guide/Russian/README.md)

## ⚠️ Before you start

> [!WARNING]
> **Mi 9 (`cepheus`) only.** This experimental source tree has no general installer or recovery package. A boot image built for another phone can leave yours unable to start.

## What works

- **Interface** — Home Screen, lock screen, multitouch, brightness and Adreno 640 composition.
- **Media** — speaker output, microphone capture and 720p video on three cameras in dedicated tests.
- **Limits** — Wi-Fi, Bluetooth and cellular service are unavailable. Charging, sleep and data persistence need more testing.

## Get started

- [**📖 Read this first**](guide/English/important.md)
- [**📊 Hardware status**](guide/English/status.md)
- [**🛠 Build and test on a computer**](guide/English/building.md)
- [**🎛 Use the boot menu**](guide/English/picker.md)
- [**🔎 Check a running phone**](guide/English/verify.md)
- [**📥 Installation**](guide/English/install.md)
- [**🔄 Update**](guide/English/update.md)
- [**🗑️ Uninstall and recovery**](guide/English/uninstall.md)
- [**🔧 Troubleshooting**](guide/English/troubleshooting.md)

<br clear="right">

<details>
<summary><b>For developers</b></summary>

- [Mi 9 board support](devices/cepheus/)
- [Driver sources and tests](devices/cepheus/nabu/README.md)
- [Build OpenPick locally](devices/cepheus/picker/README.md)
- [XNU build requirements](Documentation/building.md)
- [Contributing](CONTRIBUTING.md)

</details>

## Credits and licences

Based on [HakiOS](README.upstream.md) and Apple’s [open-source XNU](kernel/UPSTREAM). Driver adaptations from [iPadOS-nabu](https://github.com/hxfuxyy/iPadOS-nabu). The Mi 9 port uses [OpenPick](devices/cepheus/picker/README.md), [U-Boot](devices/cepheus/uboot/README.md), [arm64-opencore](https://github.com/shimoku74/arm64-opencore) and work from [Project Silicium](devices/cepheus/uefi-LICENSE). Each component retains its own licence.

[APSL 2.0](LICENSES/other/APSL-2.0) · [MIT](LICENSES/preferred/MIT) · [GPL 2.0](devices/cepheus/uboot/gpl-2.0.txt) · [BSD 3-Clause](devices/cepheus/uboot/bsd-3-clause.txt) · [NOTICE](NOTICE.md)

<sub>Independent project with no affiliation to Apple or Xiaomi. Proprietary iOS files, SDKs, phone firmware and partition backups are excluded.</sub>
