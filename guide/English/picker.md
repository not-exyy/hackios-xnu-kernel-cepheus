# Use the boot menu

[← Home](../../README.md) · **English** · [Українська](../Ukrainian/picker.md) · [Русский](../Russian/picker.md)

<img align="right" src="../../Documentation/assets/menu-1.png" width="195" alt="Emulated OpenPick menu with iOS selected">

The preview comes from the built AArch64 image in Unicorn. The same menu booted iOS on a Mi 9 in a RAM test.

| Button | Action |
| --- | --- |
| Volume Down | Move forward through Android → iOS → restart → power off. |
| Volume Up | Move in reverse. |
| Power | Confirm the highlighted item. Release cleanly to confirm a restart or shutdown. |

Release buttons held during startup before making a selection. The menu starts Android after 8 seconds with no input. Moving the highlight extends the total time to 24 seconds. If the countdown expires, Android starts even if iOS is highlighted.

A failed board or button check can skip the menu. If this happens, see [troubleshooting](troubleshooting.md).

<br clear="right">

[Picker source and tests](../../devices/cepheus/picker/README.md) · [Check a running phone](verify.md)
