# Private Mi 9 storage profiles

The public board has no write target. Keep the profile, GPT, generated files, binaries and manifests outside the source tree. No profile is needed for RAM builds or the host tests.

For an existing, independently verified installation, put the path to its LUN 0 XGPT0001 snapshot and its trusted SHA-256 in a private JSON file. Paths are relative to that file. Replace the placeholder with 64 lowercase hex digits.

```json
{
  "gpt": "gpt-install.bin",
  "gpt_sha256": "<verified snapshot digest>"
}
```

```sh
export CEPHEUS_UFS_PROFILE="$HOME/mi9-private/profile.json"
python3 devices/cepheus/ufs_var.py "$HOME/mi9-private/generated"
```

The tool checks both GPT copies, their CRCs, non-overlapping partitions and the APFS `darwin` record at entry 32. It writes a private `board.dts` and `cepheus-ufs-profile.h` to a new directory. Use that board only in a private build. Boot defaults retain `ufs_write=0`. The two 2 GiB archive slots start 8 GiB into `darwin`.

Additional fields require independently verified pins for the same installation.

| Field | Required for |
| --- | --- |
| `provider_sha256` | `--archive` U-Boot binary verification |
| `loader_sha256` | List of allowed archive loader image digests for a writable kit |
| `platforms` and `platforms_sha256` | Private generated `platforms.h` path and digest for RX2 archive or resident gallery builds |

The single-slot Venus build also requires both audited backups via `--archive-backup`. A valid GPT alone cannot establish that the storage windows are unused. The tool does not repartition, install or access a phone.

Run `python3 devices/cepheus/test-ufs-var.py` for synthetic profile and refusal tests.
