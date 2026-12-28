# Hardware status

[← Home](../../README.md) · **English** · [Українська](../Ukrainian/status.md) · [Русский](../Russian/status.md)

These results come from separate Xiaomi Mi 9 hardware tests. Some features used dedicated builds. A successful boot does not establish that every feature works together.

| Area | Observed on hardware | Limits |
| --- | --- | --- |
| Boot | OpenPick started Android 11 and iOS 27.2.1. SpringBoard reached the Home Screen. | The [public menu](picker.md) started iOS from a temporary RAM boot. |
| Display and graphics | 1080 × 2340 at 60 Hz, manual brightness and Core Animation composition on Adreno 640. | Frame pacing varies. General Metal app compatibility is unverified. |
| Input | FTM5 multitouch, Power, volume keys and the AI button for silent mode. | Haptics and automatic brightness are unverified. |
| Audio | Bottom speaker and main microphone, including audio in camera recordings. | Earpiece and second microphone need testing. |
| Cameras | Main, ultrawide and front cameras recorded 720p video at about 30 fps. | Separate camera tests do not establish full app compatibility. |
| Storage | System APFS mounted read-only. One photo and one video survived a reboot and opened in Photos. | General data persistence remains partial. |
| USB | RX2 diagnostics and reconnection worked on a running system. | Finder sync is unverified. |
| Power | Battery percentage and USB connection state were readable. | Battery temperature is unreliable. Sustained charging and deep sleep are unverified. |
| Connectivity | Wi-Fi, Bluetooth, cellular and motion sensors are unavailable. | Apple Account, App Store, Siri and other online services are unsupported. |

[Driver sources and tests](../../devices/cepheus/nabu/README.md) · [Check a running phone](verify.md)
