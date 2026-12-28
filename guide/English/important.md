# Read this first

[← Home](../../README.md) · **English** · [Українська](../Ukrainian/important.md) · [Русский](../Russian/important.md)

This port targets the **Xiaomi Mi 9** with board name `cepheus`. Check the model before collecting inputs. If Android is already running and USB debugging is already authorised, this read-only query prints the board name.

```sh
adb shell getprop ro.product.device
```

Continue with device-specific work only if the answer is exactly `cepheus`. The [board description](../../devices/cepheus/board.dts) identifies the hardware. The `nabu` directory under `devices/cepheus/` contains work adapted for the phone. Tablet images and instructions do not apply.

- **No prepared phone?** Start with [host tests](building.md). They require no firmware or USB connection.
- **Already running HakiOS?** Use the [read-only check](verify.md).
- **Planning an installation?** Read the [limits](install.md) and [hardware status](status.md) first. Keep backups off the phone. Do not rely on this port for calls or irreplaceable data.
