# Mi 9 driver port

The common tree includes the Mi 9 changes. Use the [Darwin recipe](DRIVER-SOURCES.md) for the separate XNU 1aa639d tree. Applying the common patches twice will fail.

| Component | Source | Check |
| --- | --- | --- |
| Adreno 640 | [GPU clocks, memory votes and touch filter](gpu/) | [Driver reconstruction](test-driver-sources.py) |
| Display and touch | [Display](display/) and [FTM5](../../../drivers/board/ftm5_cepheus.c) | [Board tests](test-drivers.py) |
| Camera | [Sensor selection](rear-switch.py), [Venus](venus-session.c), [microphone](mic-tavil-darwin.patch) | [Camera USB](test-camera-usb.py) |
| Media | [Gallery](venus-gallery.py) and [archive](gallery-archive.py) | [Gallery model](test-venus-gallery.py) |
| Boot | [Resident loader](resident.py) and [picker](../picker/README.md) | [Live check](../verify-live.py) |

## Host checks

From the repository root with Python 3.12 and Clang, run the following without a phone.

```sh
D=devices/cepheus
python3 "$D/test-ufs-var.py"
python3 "$D/test-capture-live.py"
python3 "$D/nabu/test-camera-usb.py"
python3 "$D/nabu/test-gallery-camera.py"
```

For the gallery barrier test, follow the [Darwin recipe](DRIVER-SOURCES.md) and run `CEPHEUS_DARWIN_SRC="$WORK/darwin" python3 devices/cepheus/nabu/test-venus-gallery.py`.

On macOS, run `python3 devices/cepheus/nabu/test-drivers.py` with Xcode Command Line Tools.

## Hardware inputs

The [storage profile](../STORAGE.md) is private. Camera recovery requires `FASTBOOT_SERIAL` and `CEPHEUS_PROOF_SHA256` for the matching installation. The gallery runner also checks `CEPHEUS_CAMERA_MANIFEST_SHA256`. Its initial archive test requires `CEPHEUS_GALLERY_INITIAL_LOADER_SHA256` and a specific backup state.

Set `CEPHEUS_DUET_DIR` and `CEPHEUS_RX2_DIR` to separately prepared OpenDuet and read-only RX2 build directories. Dated experiment runners expect local kits, manifests or captures. They are developer tools for matching test setups. Keep generated files outside the checkout.

## Sources

Adapted from [iPadOS-nabu](https://github.com/hxfuxyy/iPadOS-nabu) for SM8150. See the [MIT](MIT) and [APSL 2.0](APSL-2.0) notices and individual file headers.
