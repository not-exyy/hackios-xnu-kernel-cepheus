# Build and test on a computer

[← Home](../../README.md) · **English** · [Українська](../Ukrainian/building.md) · [Русский](../Russian/building.md)

Run these commands from the repository root in a POSIX shell. They do not require a phone.

## 1. Check the source tree

For the full check, use Linux with Bash 4 or newer, Python 3.12, Git, Make and a C compiler. Read the [build requirements](../../Documentation/building.md) for additional toolchains and SDKs.

```sh
make check
```

## 2. Test the Mi 9 boot menu

Use Clang with the AArch64 target and AddressSanitizer and UndefinedBehaviorSanitizer runtimes. The commands below install Python dependencies in a local virtual environment.

```sh
python3 -m venv "$HOME/.venvs/cepheus"
. "$HOME/.venvs/cepheus/bin/activate"
python3 -m pip install -r devices/cepheus/picker/requirements.txt
python3 devices/cepheus/picker/test-mi9-uefi-fdt.py
python3 devices/cepheus/picker/test-mi9-uefi-keys.py
```

The first test checks 55 synthetic device trees. The second runs the button reader in Unicorn. The [picker instructions](../../devices/cepheus/picker/README.md) cover building an image from local inputs and running 23 emulated menu scenarios. See the [driver guide](../../devices/cepheus/nabu/README.md) for separate driver checks.

## 3. Build the loader

With Clang and LLD including `lld-link` available, run the following command.

```sh
LOADER_CFLAGS=-DHAKIOS_PERSIST_LOGS=0 make loader
```

The result is a loader component. A complete boot also needs compatible local system files, a resident payload and the phone’s own firmware. Read the [installation limits](install.md) before proceeding.
