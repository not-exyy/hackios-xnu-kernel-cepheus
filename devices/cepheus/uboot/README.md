# Mi 9 U-Boot and RX2

`donor.patch` and `readonly.patch` target [U-Boot ece349ade297](https://github.com/u-boot/u-boot/commit/ece349ade2973e220f524ce59e59711cc919263f).
`donor.config` pins the board configuration. See the source headers, [GPL 2.0](gpl-2.0.txt) and [BSD 3-Clause](bsd-3-clause.txt).

From the repository root, build the read-only provider with GNU Make and `aarch64-linux-gnu-gcc` 13.3 on Ubuntu 24.04 or `gmake` and `aarch64-elf-gcc` on macOS.

```sh
python3 devices/cepheus/a640/build-ufs-var-provider.py build/cepheus-uboot-ro
```

Use `--uboot-source PATH` for a local U-Boot checkout. [Ubuntu pins](ubuntu-24.04.json) cover read-only builds.
`--archive` requires a [private profile](../STORAGE.md) and a matching provider pin.
`quiet.patch` sets `hakios_status=0` for a separate boot profile.

[prepare-rsc-trace.py](../a640/prepare-rsc-trace.py) adds RX2 extensions to a copy of `arch/arm64/boot` in `rx2-native` mode.
[build-uboot-rx2.py](../a640/build-uboot-rx2.py) packages local U-Boot and RX2 builds.
