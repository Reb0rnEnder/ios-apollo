#!/usr/bin/env bash
# Talk to the boot menu over its USB serial port (shim/usb.c, CDC ACM).
#
#   tools/menu-serial.sh                 show the menu (entries, countdown) and exit
#   tools/menu-serial.sh ios|android|recovery|fastboot|reboot|off|0-5
#                                        start that entry; prints what the menu says
#   tools/menu-serial.sh stop            stop the countdown (menu stays up)
#   tools/menu-serial.sh watch           print everything the menu sends until Ctrl-C
#
# The port exists only while the menu is on screen, and only when the USB
# controller was left powered by ABL (after `fastboot boot`, observed; after a
# normal power-on: unknown, the menu shows "USB serial: off (...)" if not).
# Waits up to $WAIT seconds (default 30) for it. Needs read/write access to
# /dev/ttyACM* (group dialout/uucp, or sudo).
set -euo pipefail
WAIT=${WAIT:-30}

find_port() {
	local t
	for t in /sys/class/tty/ttyACM*; do
		[ -e "$t" ] || continue
		if grep -qs 'apollo boot menu' "$t/device/../product"; then
			echo "/dev/${t##*/}"
			return 0
		fi
	done
	return 1
}

port=
for _ in $(seq 1 "$WAIT"); do
	port=$(find_port) && break
	sleep 1
done
[ -n "$port" ] || { echo "no boot-menu serial port within ${WAIT}s (is the menu on screen? USB cable?)" >&2; exit 1; }
[ -r "$port" ] && [ -w "$port" ] || { echo "$port: no access (add yourself to group dialout, or use sudo)" >&2; exit 1; }

stty -F "$port" 115200 raw -echo -hupcl
exec 3<>"$port"
cmd=${1:-list}
if [ "$cmd" = watch ]; then
	exec cat <&3
fi
printf '%s\r' "$cmd" >&3
# What the menu answers: read until it is quiet for 2 s (a started kernel takes the port away).
while IFS= read -r -t 2 line <&3; do
	printf '%s\n' "${line%$'\r'}"
done || true
