# Troubleshooting

[← Home](../../README.md) · **English** · [Українська](../Ukrainian/troubleshooting.md) · [Русский](../Russian/troubleshooting.md)

| Symptom | What to check |
| --- | --- |
| The board name differs from `cepheus`. | Stop. Check the [model](important.md). |
| Python cannot import PIL, elftools or Unicorn. | Activate the virtual environment used for the [host tests](building.md) and install the picker requirements there. |
| Clang cannot link the tree test. | Check that your host Clang includes AddressSanitizer and UndefinedBehaviorSanitizer runtimes. |
| The picker builder rejects OpenPick or the boot inputs. | Check the local checkout and input formats against the [builder documentation](../../devices/cepheus/picker/README.md). Keep the validation checks enabled. |
| Android starts immediately. | A missing or incompatible board description, timer or button interface can skip the menu. A stock boot image also has no picker. |
| iOS is highlighted but Android starts. | Moving the highlight alone does not confirm a choice. Release the volume keys and press Power before the [timeout](picker.md). |
| The verifier cannot find `xnuloader`. | Check that HakiOS is running with RX2 active. Use a USB data cable and verify that `fastboot` is on PATH. See the [live check](verify.md). |

When reporting a problem, include the source revision, tool versions and the first relevant error with personal details removed. Keep device identifiers, local paths, screenshots, logs and images private.
