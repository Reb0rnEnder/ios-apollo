#!/usr/bin/env bash
# Android + iOS dual boot on apollo: a boot menu in the boot partition (shim/menu.c).
#
#   tools/dualboot-install.sh [install]     everything below, in order (asks before each step)
#   tools/dualboot-install.sh status        what the phone has now (reads only)
#   tools/dualboot-install.sh plan          the layout the storage step would make (reads only)
#   tools/dualboot-install.sh storage       steps 1-4: backups, iOS root -> iosroot, new GPT, Android userdata
#   tools/dualboot-install.sh image         build backup/dualboot/dualboot.img (nothing sent to the phone)
#   tools/dualboot-install.sh test          build it and `fastboot boot` it once (nothing flashed)
#   tools/dualboot-install.sh flash         build it and write it to the boot partition
#   tools/dualboot-install.sh payload [F]   write an xnu payload (default shim/out/payload.bin) to iosboot
#
# The phone must be in TWRP (adb) for status/storage/flash/payload, and in fastboot for test.
# Layout made on LUN 0 (sda): userdata shrunk to leave, at its end, iosroot (IOSROOT_GIB, default 20 GiB:
# the HFS+ root + the kernel's log ring) and iosboot (the rest, >= 256 MiB: the xnu payload). The iOS
# root is copied out of userdata and checked BEFORE the GPT is changed; Android's userdata is then
# formatted (its old contents were the iOS root, which Android cannot use). Bootloaders, recovery,
# modem, persist and the other LUNs are never written. Undo: tools/dualboot-uninstall.sh.
#
# Env: IOSROOT_GIB (20), MENU_DEFAULT (android|ios), MENU_TIMEOUT (5 s; 0 = wait for a key),
#      MENU_VERBOSE=1 (Android entry shows its addresses and waits for power; `test` sets it).
set -euo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
bk=$here/backup/dualboot
IOSROOT_GIB=${IOSROOT_GIB:-20}
MENU_DEFAULT=${MENU_DEFAULT:-android}
MENU_TIMEOUT=${MENU_TIMEOUT:-5}
LUN=/dev/block/sda
LINUX_DATA=0FC63DAF-8483-4772-8E79-3D69D8477DE4
BOOT_MIN=65536		# 4 KiB blocks: 256 MiB for iosboot
LOG_BLOCKS=1025		# the kernel's log ring at the end of the root partition (sweet-log-pull.sh)

die() { printf '\nERROR: %s\n' "$*" >&2; exit 1; }
say() { printf '\n== %s\n' "$*"; }
# Show what is about to happen; only a typed "yes" goes on.
ask() {
	printf '\n>>> %s\n' "$1"
	[ -n "${2:-}" ] && printf '%s\n' "$2"
	printf 'Type yes to do this, anything else to stop: '
	local a
	read -r a
	[ "$a" = yes ] || { printf 'Stopped; nothing more was done.\n'; exit 0; }
}
sh_() { adb shell "$@" </dev/null | tr -d '\r'; }
# the first 8 bytes at a 4 KiB block of a device, as hex
magic8() { sh_ "dd if=$1 bs=4096 skip=$2 count=1 2>/dev/null | head -c 8 | od -An -tx1" | tr -d ' \n'; }
HEX_SWEETXNU=5357454554584e55
HEX_SWEETDB1=5357454554444231

need_recovery() {
	[ "$(adb get-state 2>/dev/null)" = recovery ] || die "the phone is not in recovery (TWRP) over adb"
	[ "$(sh_ getprop ro.product.device)" = apollo ] || die "the connected phone is not apollo"
	# sda and its partitions are cached separately: read what is really on the disk
	sh_ "sync; echo 3 > /proc/sys/vm/drop_caches"
	for t in sgdisk sha256sum blockdev dd od; do
		sh_ "command -v $t" >/dev/null || die "TWRP has no $t"
	done
}

# ---- what the phone has ----

# partition number by name on LUN 0 ("" if none)
partnum() { sh_ "sgdisk --print $LUN" | awk -v n="$1" '$1 ~ /^[0-9]+$/ && $NF == n { print $1 }'; }
# "first last" sectors (4 KiB) of a partition number
range() { sh_ "sgdisk --info=$1 $LUN" | awk '/^First sector/ { f = $3 } /^Last sector/ { l = $3 } END { print f, l }'; }
info_field() { sh_ "sgdisk --info=$1 $LUN" | awk -F': ' -v k="$2" '$1 == k { print $2 }' | awk '{ print $1 }'; }
# HFS+ volume header at byte 1024 + block offset `$2` of block device $1: "blocksize totalblocks" or ""
hfs_at() {
	local hex
	hex=$(sh_ "dd if=$1 bs=4096 skip=$2 count=1 2>/dev/null | dd bs=1 skip=1024 count=48 2>/dev/null | od -An -tx1" | tr -d ' \n')
	case ${hex:0:4} in 482b|4858) ;; *) return 0 ;; esac
	printf '%d %d\n' "0x${hex:80:8}" "0x${hex:88:8}"
}
devsize() { sh_ "blockdev --getsize64 \$(readlink -f /dev/block/by-name/$1)"; }
is_dual_boot_image() {
	local page ks
	page=$(sh_ "dd if=/dev/block/by-name/boot bs=1 skip=36 count=4 2>/dev/null | od -An -tu4" | tr -d ' ')
	ks=$(sh_ "dd if=/dev/block/by-name/boot bs=1 skip=8 count=4 2>/dev/null | od -An -tu4" | tr -d ' ')
	[ -n "$page" ] && [ "$page" -gt 0 ] || return 1
	local rd=$(( (ks + page - 1) / page * page + page ))
	[ $((rd % 4096)) = 0 ] && [ "$(magic8 /dev/block/by-name/boot $((rd / 4096)))" = $HEX_SWEETDB1 ]
}

status() {
	need_recovery
	say "phone"
	local ud ir ib
	ud=$(partnum userdata); ir=$(partnum iosroot); ib=$(partnum iosboot)
	[ -n "$ud" ] || die "no userdata partition on $LUN"
	read -r uf ul < <(range "$ud")
	printf 'userdata: partition %s, sectors %s..%s (%d MiB)\n' "$ud" "$uf" "$ul" $(( (ul - uf + 1) / 256 ))
	local h
	h=$(hfs_at "$LUN" "$uf")
	[ -n "$h" ] && printf '  starts with an HFS+ volume (%s): the single-OS iOS root\n' "$h"
	if [ -n "$ir" ]; then
		read -r rf rl < <(range "$ir")
		printf 'iosroot:  partition %s, sectors %s..%s (%d MiB)' "$ir" "$rf" "$rl" $(( (rl - rf + 1) / 256 ))
		h=$(hfs_at "$LUN" "$rf"); [ -n "$h" ] && printf ', HFS+ volume (%s)\n' "$h" || printf ', NO HFS+ volume\n'
	else
		echo 'iosroot:  none (dual-boot storage not set up)'
	fi
	if [ -n "$ib" ]; then
		read -r bf bl < <(range "$ib")
		printf 'iosboot:  partition %s (%d MiB), ' "$ib" $(( (bl - bf + 1) / 256 ))
		[ "$(magic8 $LUN "$bf")" = $HEX_SWEETXNU ] && echo 'holds an xnu payload' || echo 'no payload'
	fi
	if is_dual_boot_image; then echo 'boot:     the dual-boot menu'; else echo 'boot:     not the dual-boot menu (stock or other)'; fi
}

# ---- steps ----

step_backup() {
	say "1. backups (to ${bk#"$here"/})"
	mkdir -p "$bk"
	if [ ! -f "$bk/gpt-lun0-original.bin" ]; then
		ask "save the LUN 0 partition table (sgdisk --backup) and the boot partition to $bk" \
		    "Reads only. The GPT backup is what tools/dualboot-uninstall.sh restores."
		sh_ "sgdisk --backup=/tmp/gpt-lun0.bin $LUN" >/dev/null
		adb pull /tmp/gpt-lun0.bin "$bk/gpt-lun0-original.bin" </dev/null
		sh_ "sgdisk --print $LUN" > "$bk/gpt-lun0-original.txt"
	else
		echo "GPT backup already there: $bk/gpt-lun0-original.bin"
	fi
	if [ ! -f "$bk/stock-boot.img" ]; then
		adb pull /dev/block/by-name/boot "$bk/boot-partition.img" </dev/null
		if head -c 8 "$bk/boot-partition.img" | grep -q 'ANDROID!' && ! is_dual_boot_image; then
			mv "$bk/boot-partition.img" "$bk/stock-boot.img"
			echo "stock Android boot image: $bk/stock-boot.img"
		else
			die "the boot partition is not a stock Android boot image; put Android's boot.img at $bk/stock-boot.img"
		fi
	fi
	local ud uf ul vol
	ud=$(partnum userdata)
	read -r uf ul < <(range "$ud")
	if [ -z "$(partnum iosroot)" ] && [ -n "$(hfs_at "$LUN" "$uf")" ] && [ ! -f "$bk/iosroot.img" ]; then
		read -r bs nb < <(hfs_at "$LUN" "$uf")
		vol=$((bs * nb))
		printf '\nOptional: a copy of the iOS root on this PC (%d MiB, ~10 min over USB). Needs that much free space here.\n' $((vol >> 20))
		printf 'Type yes to pull it, anything else to skip: '
		local a; read -r a
		if [ "$a" = yes ]; then
			adb exec-out "dd if=$LUN bs=4194304 skip=$((uf / 1024)) count=$((vol / 4194304)) 2>/dev/null" </dev/null > "$bk/iosroot.img.part"
			[ "$(stat -c %s "$bk/iosroot.img.part")" = "$vol" ] || die "short pull: $bk/iosroot.img.part"
			mv "$bk/iosroot.img.part" "$bk/iosroot.img"
		fi
	fi
}

# the new layout from userdata's current one: sets ud uf ul ty gu root_f root_l boot_f boot_l vol_blocks
plan() {
	ud=$(partnum userdata)
	[ -n "$ud" ] || die "no userdata partition"
	read -r uf ul < <(range "$ud")
	ty=$(info_field "$ud" 'Partition GUID code'); gu=$(info_field "$ud" 'Partition unique GUID')
	local last
	last=$(sh_ "sgdisk --print $LUN" | awk '$1 ~ /^[0-9]+$/ { n = $1 } END { print n }')
	[ "$last" = "$ud" ] || die "userdata is not the last partition of $LUN; this layout is not handled"
	local h
	h=$(hfs_at "$LUN" "$uf")
	[ -n "$h" ] || die "userdata does not start with the iOS root (HFS+); nothing to move"
	read -r bs nb <<<"$h"
	[ "$bs" = 4096 ] || die "HFS+ block size $bs, expected 4096"
	vol_blocks=$nb
	local root_blocks=$((IOSROOT_GIB * 262144))
	[ "$root_blocks" -ge $((vol_blocks + LOG_BLOCKS + 256)) ] || die "IOSROOT_GIB=$IOSROOT_GIB is too small for the $((vol_blocks / 262144)) GiB root + log ring"
	root_f=$(( (ul + 1 - BOOT_MIN - root_blocks) / 1024 * 1024 ))
	root_l=$((root_f + root_blocks - 1))
	boot_f=$((root_l + 1)); boot_l=$ul
	[ $((uf % 1024)) = 0 ] || die "userdata does not start on a 4 MiB boundary"
	[ "$root_f" -ge $((uf + vol_blocks + 262144)) ] || die "userdata too small for this layout"
}

step_copy() {
	say "2. copy the iOS root to where iosroot will be"
	plan
	local n=$(( (vol_blocks + 1023) / 1024 )) seek=$(( (root_f - uf) / 1024 )) udev
	udev=$(sh_ "readlink -f /dev/block/by-name/userdata")
	printf 'iOS root: %d MiB at userdata block 0 -> LUN0 sectors %s..%s (iosroot-to-be)\n' $((vol_blocks / 256)) "$root_f" "$root_l"
	if [ "$(hfs_at "$LUN" "$root_f")" = "$(hfs_at "$LUN" "$uf")" ] && [ -f "$bk/copy-verified" ] && [ "$(cat "$bk/copy-verified")" = "$root_f $vol_blocks" ]; then
		echo "already copied and verified"
		return
	fi
	ask "copy ${n} x 4 MiB from the start of userdata to userdata + $((seek * 4)) MiB (= future iosroot)" \
	    "Writes only the free tail of userdata (Android has no data there: userdata holds only the iOS root). The original stays in place until step 4."
	sh_ "dd if=$udev of=$udev bs=4194304 count=$n seek=$seek 2>&1 | tail -1; sync"
	say "verifying (sha256 of both copies, a few minutes)"
	local a b
	a=$(sh_ "dd if=$udev bs=4194304 count=$n 2>/dev/null | sha256sum" | cut -d' ' -f1)
	b=$(sh_ "dd if=$udev bs=4194304 skip=$seek count=$n 2>/dev/null | sha256sum" | cut -d' ' -f1)
	echo "original $a"; echo "copy     $b"
	[ -n "$a" ] && [ "$a" = "$b" ] || die "the copy differs from the original; the GPT was NOT changed"
	echo "$root_f $vol_blocks" > "$bk/copy-verified"
	echo "$a" > "$bk/iosroot.sha256"
}

step_gpt() {
	say "3. the new partition table"
	plan
	[ -f "$bk/copy-verified" ] && [ "$(cat "$bk/copy-verified")" = "$root_f $vol_blocks" ] || die "step 2 (copy + verify) not done for this layout"
	[ -f "$bk/gpt-lun0-original.bin" ] || die "no GPT backup (step 1)"
	local ir=$((ud + 1)) ib=$((ud + 2))
	[ -z "$(sh_ "sgdisk --print $LUN" | awk -v a="$ir" -v b="$ib" '$1 == a || $1 == b')" ] || die "partition numbers $ir/$ib are taken"
	cat <<EOF
  userdata  #$ud  sectors $uf..$((root_f - 1))  ($(( (root_f - uf) / 256 )) MiB, Android; type and GUID kept)
  iosroot   #$ir  sectors $root_f..$root_l  ($(( (root_l - root_f + 1) / 256 )) MiB, the iOS root, already copied there)
  iosboot   #$ib  sectors $boot_f..$boot_l  ($(( (boot_l - boot_f + 1) / 256 )) MiB, the xnu payload)
EOF
	ask "rewrite the GPT of $LUN (LUN 0) with this layout" \
	    "Only userdata's entry changes and two entries are added; no data moves. Backup: $bk/gpt-lun0-original.bin"
	sh_ "sgdisk --delete=$ud --new=$ud:$uf:$((root_f - 1)) --typecode=$ud:$ty --partition-guid=$ud:$gu --change-name=$ud:userdata \
	     --new=$ir:$root_f:$root_l --typecode=$ir:$LINUX_DATA --change-name=$ir:iosroot \
	     --new=$ib:$boot_f:$boot_l --typecode=$ib:$LINUX_DATA --change-name=$ib:iosboot $LUN"
	sh_ "sync; echo 3 > /proc/sys/vm/drop_caches"
	sh_ "sgdisk --print $LUN" > "$bk/gpt-lun0-dualboot.txt"
	tail -4 "$bk/gpt-lun0-dualboot.txt"
	[ "$(partnum iosroot)" = "$ir" ] && [ "$(partnum iosboot)" = "$ib" ] || die "the new entries are not there; check $bk/gpt-lun0-dualboot.txt"
	[ -n "$(hfs_at "$LUN" "$root_f")" ] || die "no HFS+ volume at iosroot's start"
	say "The recovery kernel still sees the old sizes: reboot into TWRP before step 4."
	ask "reboot the phone into recovery now (adb reboot recovery)" \
	    "If TWRP is not installed in the recovery partition, boot it again from fastboot instead, then rerun this script."
	adb reboot recovery </dev/null
	printf 'waiting for recovery...\n'
	adb wait-for-recovery </dev/null
	sleep 3
}

step_format() {
	say "4. Android's userdata"
	need_recovery
	local ud ir uf ul rf rl want got
	ud=$(partnum userdata); ir=$(partnum iosroot)
	[ -n "$ir" ] || die "no iosroot partition (step 3)"
	read -r uf ul < <(range "$ud"); read -r rf rl < <(range "$ir")
	want=$(( (ul - uf + 1) * 4096 ))
	got=$(devsize userdata)
	[ "$got" = "$want" ] || die "the kernel still sees userdata as $got bytes (GPT says $want): reboot into recovery first"
	[ "$(devsize iosroot)" = $(( (rl - rf + 1) * 4096 )) ] || die "the kernel does not see iosroot yet: reboot into recovery first"
	[ -n "$(hfs_at /dev/block/by-name/iosroot 0)" ] || die "iosroot has no HFS+ volume; not formatting anything"
	if [ -z "$(hfs_at "$LUN" "$uf")" ] && [ -f "$bk/userdata-formatted" ]; then
		echo "already formatted"
		return
	fi
	ask "format Android's userdata ($((want >> 20)) MiB; it holds only the old copy of the iOS root)" \
	    "Zeroes its first 64 MiB, then TWRP's 'format data' (also clears TWRP's view of Android encryption). iosroot is not touched."
	sh_ "dd if=/dev/zero of=\$(readlink -f /dev/block/by-name/userdata) bs=4194304 count=16 2>&1 | tail -1"
	sh_ "twrp format data" || true
	sh_ "sync; echo 3 > /proc/sys/vm/drop_caches"
	if [ "$(sh_ "dd if=/dev/block/by-name/userdata bs=1 skip=1024 count=4 2>/dev/null | od -An -tx1" | tr -d ' ')" != 1020f5f2 ]; then
		say "TWRP did not leave an f2fs on userdata. In TWRP: Wipe > Format Data > yes, then rerun this script."
		exit 1
	fi
	touch "$bk/userdata-formatted"
	[ -n "$(hfs_at /dev/block/by-name/iosroot 0)" ] || die "iosroot lost its HFS+ header?!"
	echo "userdata: f2fs; iosroot: intact"
}

build_image() {
	say "building the dual-boot image"
	[ -f "$bk/stock-boot.img" ] || die "no $bk/stock-boot.img (step 1)"
	local tmp=$bk/build
	rm -rf "$tmp"; mkdir -p "$tmp"
	cp -r "$here/shim" "$tmp/shim"
	mkdir -p "$tmp/dtb"; cp -r "$here/dtb/boot_unpacked" "$tmp/dtb/" 2>/dev/null || true
	rm -rf "$tmp/shim/out"
	(cd "$tmp/shim" && ./build.sh >/dev/null)
	python3 "$here/tools/mkdualboot.py" "$bk/stock-boot.img" "$tmp/shim/out/Image" "$bk/dualboot.img" \
		--default "$MENU_DEFAULT" --timeout "$MENU_TIMEOUT" ${MENU_VERBOSE:+--verbose}
	rm -rf "$tmp"
}

step_flash() {
	say "5. the boot menu into the boot partition"
	need_recovery
	[ -n "$(partnum iosroot)" ] || die "dual-boot storage is not set up (storage step); Android would format the iOS root"
	build_image
	local size part
	size=$(stat -c %s "$bk/dualboot.img"); part=$(devsize boot)
	[ "$size" -le "$part" ] || die "image $size bytes > boot partition $part"
	ask "write $bk/dualboot.img ($((size >> 20)) MiB) to the boot partition" \
	    "Stock boot image saved at $bk/stock-boot.img; tools/dualboot-uninstall.sh boot puts it back."
	adb push "$bk/dualboot.img" /tmp/dualboot.img </dev/null
	sh_ "dd if=/tmp/dualboot.img of=\$(readlink -f /dev/block/by-name/boot) bs=4194304 2>&1 | tail -1; sync"
	local a b
	a=$(sha256sum < "$bk/dualboot.img" | cut -d' ' -f1)
	b=$(sh_ "head -c $size /dev/block/by-name/boot | sha256sum" | cut -d' ' -f1)
	[ "$a" = "$b" ] || die "boot partition read-back differs: write the stock image back (tools/dualboot-uninstall.sh boot)"
	echo "boot partition: dual-boot menu (verified)"
}

step_payload() {
	local f=${1:-$here/shim/out/payload.bin}
	say "6. the iOS payload into iosboot"
	need_recovery
	[ -n "$(partnum iosboot)" ] || die "no iosboot partition (storage step)"
	[ -f "$f" ] || { echo "no $f: build it as in NOTES.md (mkadt.py + mkpayload.py), then: $0 payload FILE"; return; }
	[ "$(head -c 8 "$f")" = SWEETXNU ] || die "$f is not an xnu payload"
	local size part
	size=$(stat -c %s "$f"); part=$(devsize iosboot)
	[ "$size" -le "$part" ] || die "payload $size bytes > iosboot $part"
	ask "write $f ($((size >> 20)) MiB) to iosboot" "(Later, from fastboot: fastboot flash iosboot FILE does the same.)"
	adb push "$f" /tmp/payload.bin </dev/null
	sh_ "dd if=/tmp/payload.bin of=\$(readlink -f /dev/block/by-name/iosboot) bs=4194304 2>&1 | tail -1; sync; rm /tmp/payload.bin"
	local a b
	a=$(sha256sum < "$f" | cut -d' ' -f1)
	b=$(sh_ "head -c $size /dev/block/by-name/iosboot | sha256sum" | cut -d' ' -f1)
	[ "$a" = "$b" ] || die "iosboot read-back differs"
	echo "iosboot: payload written (verified)"
}

storage() {
	need_recovery
	step_backup
	if [ -z "$(partnum iosroot)" ]; then
		step_copy
		step_gpt
	else
		say "2-3. iosroot already exists: copy and GPT steps skipped"
	fi
	step_format
}

case ${1:-install} in
status) status ;;
plan)
	need_recovery
	plan
	printf 'iOS root %d MiB (HFS+ blocks %d) at userdata start, sector %s\n' $((vol_blocks / 256)) "$vol_blocks" "$uf"
	printf 'userdata  #%s  %s..%s  (%d MiB)\n' "$ud" "$uf" $((root_f - 1)) $(( (root_f - uf) / 256 ))
	printf 'iosroot   #%s  %s..%s  (%d MiB)\n' $((ud + 1)) "$root_f" "$root_l" $(( (root_l - root_f + 1) / 256 ))
	printf 'iosboot   #%s  %s..%s  (%d MiB)\n' $((ud + 2)) "$boot_f" "$boot_l" $(( (boot_l - boot_f + 1) / 256 ))
	printf 'userdata type %s, unique GUID %s (kept)\n' "$ty" "$gu"
	;;
storage) storage ;;
image) build_image ;;
test)
	MENU_VERBOSE=${MENU_VERBOSE-1}
	build_image
	v=$(fastboot getvar partition-size:iosroot 2>&1 || true)
	grep -q '^partition-size:iosroot: *0x' <<<"$v" ||
		die "no iosroot partition (or the phone is not in fastboot): run the storage step first, Android must not see the iOS root in userdata"
	echo "Boots it once (nothing flashed)."
	ask "fastboot boot $bk/dualboot.img (phone in fastboot mode)"
	fastboot boot "$bk/dualboot.img"
	;;
flash) step_flash ;;
payload) step_payload "${2:-}" ;;
install)
	storage
	step_flash
	step_payload
	say "done. Reboot: the menu shows for ${MENU_TIMEOUT} s (default $MENU_DEFAULT); volume keys move, power selects."
	echo "The kernel in the iOS payload must have xnu 0187 (root on iosroot); older kernels look for the root on userdata."
	echo "After an Android update rewrites the boot partition, run: $0 flash (save the new stock boot as $bk/stock-boot.img first)."
	;;
*) sed -n '2,20p' "$0"; exit 1 ;;
esac
