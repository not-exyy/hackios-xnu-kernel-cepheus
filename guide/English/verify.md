# Check a running phone

[← Home](../../README.md) · **English** · [Українська](../Ukrainian/verify.md) · [Русский](../Russian/verify.md)

Use this check only when the Mi 9 has **already booted HakiOS** and its RX2 USB interface is active. It cannot prepare or start a phone.

1. Connect the running phone with a USB data cable.
2. Make sure Python 3 and `fastboot` from Android Platform Tools are on the computer’s PATH.
3. From the repository root, run the [read-only verifier](../../devices/cepheus/verify-live.py).

```sh
python3 devices/cepheus/verify-live.py
```

The verifier targets `fastboot -s xnuloader`. This is the RX2 interface exposed while HakiOS runs. Leave the phone in the running system. A stock Android fastboot screen is the wrong mode.

A pass covers only the checks reported by the script. It tells you nothing about untested radios, charging or the safety of a future installation. Keep raw output private and share only a redacted description of a failure.

[Connection problems](troubleshooting.md) · [Hardware status](status.md)
