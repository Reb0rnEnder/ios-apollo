#!/usr/bin/env bash
# Undo tools/dualboot-install.sh. Phone in TWRP (adb). Asks before every write.
#
#   tools/dualboot-uninstall.sh boot   the stock Android boot image back into the boot partition (no menu;
#                                      Android boots directly, iOS again only by `fastboot boot`). Storage stays.
#   tools/dualboot-uninstall.sh full   back to the single-OS layout of before: the iOS root copied back to the
#                                      start of userdata, the original GPT restored (iosroot/iosboot gone),
#                                      the stock boot image back. ANDROID'S DATA IS DELETED (userdata becomes
#                                      the iOS root again, as before the install).
set -euo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
bk=$here/backup/dualboot
LUN=/dev/block/sda

die() { printf '\nERROR: %s\n' "$*" >&2; exit 1; }
say() { printf '\n== %s\n' "$*"; }
ask() {
	printf '\n>>> %s\n' "$1"
	[ -n "${2:-}" ] && printf '%s\n' "$2"
	printf 'Type yes to do this, anything else to stop: '
	local a
	read -r a
	[ "$a" = yes ] || { printf 'Stopped; nothing more was done.\n'; exit 0; }
}
sh_() { adb shell "$@" </dev/null | tr -d '\r'; }
partnum() { sh_ "sgdisk --print $LUN" | awk -v n="$1" '$1 ~ /^[0-9]+$/ && $NF == n { print $1 }'; }
range() { sh_ "sgdisk --info=$1 $LUN" | awk '/^First sector/ { f = $3 } /^Last sector/ { l = $3 } END { print f, l }'; }
hfs_at() {
	local hex
	hex=$(sh_ "dd if=$1 bs=4096 skip=$2 count=1 2>/dev/null | dd bs=1 skip=1024 count=48 2>/dev/null | od -An -tx1" | tr -d ' \n')
	case ${hex:0:4} in 482b|4858) ;; *) return 0 ;; esac
	printf '%d %d\n' "0x${hex:80:8}" "0x${hex:88:8}"
}

need_recovery() {
	[ "$(adb get-state 2>/dev/null)" = recovery ] || die "the phone is not in recovery (TWRP) over adb"
	[ "$(sh_ getprop ro.product.device)" = apollo ] || die "the connected phone is not apollo"
	# sda and its partitions are cached separately: read what is really on the disk
	sh_ "sync; echo 3 > /proc/sys/vm/drop_caches"
}

restore_boot() {
	say "stock boot image -> boot partition"
	[ -f "$bk/stock-boot.img" ] || die "no $bk/stock-boot.img"
	head -c 8 "$bk/stock-boot.img" | grep -q 'ANDROID!' || die "$bk/stock-boot.img is not a boot image"
	local size
	size=$(stat -c %s "$bk/stock-boot.img")
	ask "write $bk/stock-boot.img ($((size >> 20)) MiB) to the boot partition"
	adb push "$bk/stock-boot.img" /tmp/stock-boot.img </dev/null
	sh_ "dd if=/tmp/stock-boot.img of=\$(readlink -f /dev/block/by-name/boot) bs=4194304 2>&1 | tail -1; sync; rm /tmp/stock-boot.img"
	[ "$(sha256sum < "$bk/stock-boot.img" | cut -d' ' -f1)" = "$(sh_ "head -c $size /dev/block/by-name/boot | sha256sum" | cut -d' ' -f1)" ] ||
		die "boot partition read-back differs"
	echo "boot partition: stock Android boot image (verified)"
}

full() {
	need_recovery
	[ -f "$bk/gpt-lun0-original.bin" ] || die "no $bk/gpt-lun0-original.bin (the GPT saved by the installer)"
	local ud ir uf ul rf rl
	ud=$(partnum userdata); ir=$(partnum iosroot)
	[ -n "$ir" ] || die "no iosroot partition: the dual-boot layout is not on this phone"
	read -r uf ul < <(range "$ud"); read -r rf rl < <(range "$ir")
	local h
	h=$(hfs_at "$LUN" "$rf")
	[ -n "$h" ] || die "iosroot has no HFS+ volume; refusing (nothing to put back)"
	read -r bs nb <<<"$h"
	local n=$(( (nb * bs / 4096 + 1023) / 1024 ))
	[ $(( (rf - uf) / 1024 )) -ge "$n" ] || die "userdata is smaller than the iOS root"

	say "1. the iOS root back to the start of userdata"
	ask "copy iosroot's HFS+ volume ($((n * 4)) MiB) over the start of userdata -- THIS DELETES ANDROID'S DATA" \
	    "Afterwards userdata is the iOS root again, as before the install."
	local udev rdev
	udev=$(sh_ "readlink -f /dev/block/by-name/userdata"); rdev=$(sh_ "readlink -f /dev/block/by-name/iosroot")
	sh_ "dd if=$rdev of=$udev bs=4194304 count=$n 2>&1 | tail -1; sync"
	say "verifying"
	local a b
	a=$(sh_ "dd if=$rdev bs=4194304 count=$n 2>/dev/null | sha256sum" | cut -d' ' -f1)
	b=$(sh_ "dd if=$udev bs=4194304 count=$n 2>/dev/null | sha256sum" | cut -d' ' -f1)
	echo "iosroot  $a"; echo "userdata $b"
	[ -n "$a" ] && [ "$a" = "$b" ] || die "the copy differs; the GPT was NOT changed"

	say "2. the original partition table"
	echo "Saved table (from before the install):"
	sed -n '/^Number/,$p' "$bk/gpt-lun0-original.txt" | tail -3
	ask "restore the GPT of $LUN from $bk/gpt-lun0-original.bin (iosroot and iosboot entries disappear, userdata full size)"
	adb push "$bk/gpt-lun0-original.bin" /tmp/gpt-lun0.bin </dev/null
	sh_ "sgdisk --load-backup=/tmp/gpt-lun0.bin $LUN; sync; echo 3 > /proc/sys/vm/drop_caches"
	[ -z "$(partnum iosroot)" ] || die "iosroot is still listed; check sgdisk --print $LUN"
	[ -n "$(hfs_at "$LUN" "$uf")" ] || die "no HFS+ volume at userdata's start after the restore?!"

	restore_boot
	rm -f "$bk/copy-verified" "$bk/userdata-formatted"
	say "done: single-OS layout. Reboot into recovery once so the kernel sees the old partition sizes."
	echo "The iOS kernel finds its root on userdata again by itself (xnu 0187 falls back when there is no iosroot)."
}

case ${1:-} in
boot) need_recovery; restore_boot ;;
full) full ;;
*) sed -n '2,10p' "$0"; exit 1 ;;
esac
