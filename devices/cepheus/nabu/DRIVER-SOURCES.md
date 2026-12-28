# Mi 9 Darwin driver sources

The repository root contains the common HakiOS tree. For the camera and OpenDuet builds,
start from the [Darwin 1aa639d source archive](https://github.com/oosexgang/hakios-xnu-kernel/archive/1aa639d878bf7fb70117e820101906b38b6b9103.tar.gz).
Its SHA-256 is `76b788f9ec85138da79282120081fb8a371a568f7272e623b7a8273d23a0a6af`.
Set `ARCHIVE` to the downloaded file and `WORK` to a local working directory.

Run from the repository root with Python 3, tar and patch. The destination must be new.

```sh
N=devices/cepheus/nabu
CEPHEUS_VENUS_PROBE=1 CEPHEUS_CAMERA_MIC=1 \
  python3 "$N/prepare-darwin.py" --rear --archive "$ARCHIVE" --destination "$WORK/darwin"
```

The script verifies the archive and [integration patch](darwin-kernel-integration.patch),
applies the patch at the Darwin root with `-p1 -F0`, then applies the Mi 9 overlays in order.
The command above includes the rear camera, Venus encoder and Tavil microphone.
For the front camera alone, omit both environment variables and `--rear`.
The gallery variant requires a private storage profile as described below.
Use a separate copy of the private rear tree. Run
`python3 "$N/venus-gallery.py" "$BOARD/ufs.c" "$BOARD/camera.c"` with
`BOARD` set to that copy's `drivers/board` directory before assembling XNU.

## Private storage

The default board disables UFS and contains no partition identifier or write target.
For a private build, export `CEPHEUS_UFS_PROFILE` and run
`python3 devices/cepheus/ufs_var.py "$WORK/private"` with a new output directory.
Use the same profile when adding `--board "$WORK/private/board.dts"` to the
Darwin preparation command. Only the validated storage node is imported.
The Darwin camera wiring and default boot arguments are preserved. Keep
the profile, generated board and resulting source tree out of version control.

## Offline verification

```sh
python3 "$N/test-driver-sources.py" --archive "$ARCHIVE"
```

This checks the board configuration and compares the camera, microphone, sound,
thermal, Adreno and UFS sources with the Mi 9 hardware build. The gallery
check uses a synthetic partition table for the profile-dependent UFS source.
The public integration omits an unrelated optional launchd cache helper and
removes local run identifiers from touchscreen comments. A matching source
check does not verify a boot image or run a phone test.

## Adreno 640

For the optional host tests, install C and C++17 compilers and point
`CEPHEUS_GPU_FIRMWARE` to a directory containing your own `a640_gmu.bin`,
`a630_sqe.fw`, `a640_zap.mdt` and `a640_zap.b02` from MIUI V12.5.1.0.RFAMIXM.
The [generator](gpu/prepare-native.py) checks the firmware through the
[stock manifest](../a640-stock.json), regenerates the 15 base files and
compares their hashes before adding the Mi 9 GPU changes.

```sh
python3 "$N/test-driver-sources.py" --archive "$ARCHIVE" --firmware "$CEPHEUS_GPU_FIRMWARE"
```

For a build, set `XNU_SRC` to the assembled XNU source tree and run
`python3 "$N/gpu/prepare-native.py" "$XNU_SRC/bsd/dev/board/a640-native"`
with `CEPHEUS_GPU_FIRMWARE` exported. Keep that generated directory private.
It contains firmware data. The source checks require no boot kit, system image
or connected phone.
