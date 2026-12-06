# Android + iOS dual boot (apollo)

A boot menu in the boot partition picks Android or iOS at every power-on. Volume up/down move, power selects. After 5 s it boots the default (Android); any key press stops the countdown. With the charger plugged in while the phone is off, Android's charging screen starts as usual.

## Layout (LUN 0)

| partition | what | size |
|---|---|---|
| userdata | Android's data (f2fs) | ~87 GiB |
| iosroot  | the iOS root (HFS+) + the kernel's log ring | 20 GiB (`IOSROOT_GIB`) |
| iosboot  | the iOS boot payload (`payload.bin`) | ~259 MiB |
| boot     | shim + menu + Android's own kernel and ramdisk | 128 MiB |

## Install (phone in TWRP, connected over adb)

```sh
tools/dualboot-install.sh status     # what the phone has (reads only)
tools/dualboot-install.sh plan       # the layout it would make (reads only)
tools/dualboot-install.sh install    # everything; asks (type "yes") before each write
```

Or step by step: `storage`, then `test` (from fastboot: boots the menu once, flashes nothing), then `flash`, then `payload`.
Backups go to `backup/dualboot/` (not in git): the original GPT, the stock boot image, and optionally the iOS root.

The iOS kernel must include xnu 0187 (root on `iosroot`). New iOS builds go straight to iosboot:
`fastboot flash iosboot shim/out/payload.bin`. `fastboot boot shim/out/shim-boot.img` still works for one-off tests.

## Uninstall

```sh
tools/dualboot-uninstall.sh boot     # stock boot image back (no menu); partitions stay
tools/dualboot-uninstall.sh full     # back to iOS-only on userdata: DELETES Android's data
```

## After an Android update

An OTA rewrites the boot partition, so the menu disappears and Android boots directly. Save the new boot image as
`backup/dualboot/stock-boot.img` (`adb pull /dev/block/by-name/boot` from TWRP) and run `tools/dualboot-install.sh flash`.

## Serial port (USB, for scripts and agents)

The menu also starts a USB serial port (CDC ACM: `/dev/ttyACM*` on Linux, no driver needed;
product name "apollo boot menu"). It shows the menu, mirrors the log lines (the hand-over
screen's log too), and takes commands, one per line:

    0-5 or a name     start that entry (android, ios, recovery, fastboot, reboot, off)
    stop              stop the countdown (opening the port already stops it)
    list              show the menu again (does not stop the countdown)

`tools/menu-serial.sh [command|watch]` finds the port, sends the command and prints the answer.

It only works when ABL left the USB controller powered: after `fastboot boot` (ABL's fastboot
used it). After a normal power-on the menu shows `USB serial: off (...)` with the reason, and
everything else works as before. The controller is halted again before Android or iOS start.
