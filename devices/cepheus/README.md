# Xiaomi Mi 9 (cepheus)

The [board](board.dts) and [SM8150 layout](soc.dtsi) target the Mi 9. Storage writes are disabled by default.

- [Status and limitations](../../guide/English/status.md)
- [Build requirements](../../guide/English/building.md)
- [Camera, Adreno, touch and audio](nabu/README.md)
- [OpenPick](picker/README.md)
- [Private UFS profile](STORAGE.md)
- [U-Boot](uboot/README.md)
- [Live verification](../../guide/English/verify.md)

The [UEFI patch](uefi-xnup-ram.patch) targets [Mu-Silicium e51cd87](https://github.com/Project-Silicium/Mu-Silicium/commit/e51cd877e31c8fbb322032dc4cb6715e83d25ad3). See its [licence](uefi-LICENSE).

For a common-tree kernel build, follow the [XNU instructions](../../Documentation/building.md) and supply the firmware listed in the [stock manifest](a640-stock.json).

```sh
A640_KERNEL_ONLY=1 A640_FIRMWARE=/path/to/firmware \
  bash devices/cepheus/a640/build-kit.sh /path/to/new-build native-runtime
```
