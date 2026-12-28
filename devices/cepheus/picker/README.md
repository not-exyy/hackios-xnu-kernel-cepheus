# Mi 9 boot picker (p10)

The picker runs before OpenDuet on the Xiaomi Mi 9 (cepheus). It uses the inherited 1080 × 2340 framebuffer. Volume Down moves through Android, iOS, restart and power off. Volume Up reverses that order. Power confirms a selection. Restart and power off also require a clean release.

Android starts after 8 seconds of inactivity. Moving the selection extends the deadline to 24 seconds from the first draw. A failed board, timer or key check returns control to Android.

## Local build

Use Python 3.12 with the [pinned packages](requirements.txt), Git, Clang with AArch64 support and either Zig 0.14.1 or LLVM ld.lld. The renderer requires a little-endian host. Run these commands from this directory. Set `INPUTS` to a private directory outside the repository. The build reads three local inputs.

| Path under `$INPUTS` | Required content |
| --- | --- |
| `boot.bin` | Complete 128 MiB stock boot partition backup. The builder checks the header v1 layout, Linux image and five appended trees against the supported Mi 9 kernel and DTB set. |
| `recovery.img` | A trusted, compatible Mi 9 resident OpenDuet entry built for the matching resident bundle. The builder checks its layout and profile. It cannot verify the bundle on a phone. |
| `arm64-opencore/` | Local Git checkout of [shimoku74/arm64-opencore at fd4f040](https://github.com/shimoku74/arm64-opencore/tree/fd4f040875bcaebe83d7922938510114214c5f56). The builder checks HEAD and both OpenPick source hashes. |

```sh
python3 -m pip install -r requirements.txt
python3 mi9-uefi.py "$INPUTS/p10" \
  --stock "$INPUTS/boot.bin" --resident "$INPUTS/recovery.img" \
  --opencore "$INPUTS/arm64-opencore" --zig zig
```

Omit `--zig zig` for ld.lld on PATH. Use `--ld` and `--clang` for explicit executable paths. The build requires a new output directory. It writes `boot.img`, `manifest.json` and intermediate files. Keep this directory private. The scripts do not contact a device or install anything on it.

## Artwork and reproducibility

The standard robot and disk use Pillow’s drawing tools and bundled font. In a Mi 9 RAM test, Volume Down and Power started the resident iOS system. Both handoffs were also tested in Unicorn.

To reproduce the original layout, add `--art-dir "$INPUTS/art" --font "$INPUTS/font.ttc" --font-index 10` to a new build. Use local artwork that you have permission to use. The original inputs used Helvetica Neue face 10 at 21 pixels, a 2560 × 1600 RGB atlas named `picker-reference.png`, a 303 × 183 RGBA left icon named `android-head_3D.png` and a 186 × 174 RGBA right icon named `ios-disk.png`. The [texture packer](mi9-uefi-art.py) defines the atlas coordinates.

A rebuild with the original inputs, Apple Clang 21.0.0, Zig 0.14.1, Python 3.12.16 and zlib 1.2.12 matched the hardware-tested p10 image byte for byte. Changing the artwork, toolchain or payload can change the result.

## Offline tests

The first two tests need no firmware. The tree test uses Clang with AddressSanitizer and UndefinedBehaviorSanitizer. The key test runs the compiled AArch64 reader in Unicorn. The third test emulates 23 menu scenarios from the packaged image and checks the framebuffer and both handoffs.

```sh
python3 test-mi9-uefi-fdt.py
python3 test-mi9-uefi-keys.py
python3 test-mi9-uefi.py "$INPUTS/p10" \
  --stock "$INPUTS/boot.bin" --resident "$INPUTS/recovery.img"
```

For the local theme, pass the same `--art-dir` to the third test. Add `--previews` to save four PNGs in the build directory. By default the test reads the final device tree from the resident entry. Use `--dtb` to supply a separate final ABL tree.

To repeat the tree tests with existing captures, pass `--firmware`, `--recovery` and `--stock-dir` to the first test. The first two arguments are final DTB files. The directory must contain `boot-00.dtb` through `boot-04.dtb`, `cepheus-v2.dtb` and `dtbo-06.dtb`.

## Attribution

[mi9-uefi.c](mi9-uefi.c) and [mi9-uefi-keys.h](mi9-uefi-keys.h) adapt [the upstream picker](https://github.com/shimoku74/arm64-opencore/blob/fd4f040875bcaebe83d7922938510114214c5f56/arch/arm64/boot/src/picker.c) for the Mi 9 display, buttons and Android handoff. See [APSL 2.0](APSL-2.0). The builder reads OpenPick assembly and its linker script from the pinned checkout.
