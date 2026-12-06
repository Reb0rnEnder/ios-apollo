#!/usr/bin/env bash
# Port workspace for moving xnu/patches (written for xnu-8796.141.3, macOS 13.5) to another xnu,
# first xnu-10063.141.1 (macOS 14.6 = iPadOS 17.7.x kernels; also UniXNU's ipados-17.7.11 profile).
#
#   tools/xnu-port.sh setup [DIR]    clone apple-oss-distributions/xnu (partial, blobs on demand) into DIR
#                                    (default ../xnu-port), branch port-10063 = xnu-10063.141.1 + dxb's
#                                    patches/15.0 (the ones that apply, as dxb's build.sh does) in one commit
#   tools/xnu-port.sh replay [DIR]   apply xnu/patches-10063/ (ported) then the rest of xnu/patches/ in order on
#                                    port-10063, one commit each; prints clean / merged (3-way) / FAIL <files>.
#                                    Stops at the first FAIL: port that patch by hand in DIR (git apply --3way,
#                                    fix, commit with the patch's name), then `export` it, then replay again.
#                                    Patches that only need offsets/fuzz are applied with GNU patch and saved
#                                    regenerated to xnu/patches-10063/ ("fuzzed": review them).
#   tools/xnu-port.sh export N [DIR] write DIR's commit named N (e.g. 0004-sweet-machine-config.patch) to
#                                    xnu/patches-10063/N
#
# The staging scripts (0019 libpthread, 0020 BearSSL, 0026 HFS) are not run here; for 14.6 their pins must
# become libpthread-519.120.4 and hfs-650.140.2 (distribution-macOS macos-146 release.json).
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
cmd=${1:-}
DIR=${2:-$here/../xnu-port}
TAG=xnu-10063.141.1
DXB_REPO=https://github.com/blacktop/darwin-xnu-build
DXB_SHA=663906528d1cd5ea8fde7de6f16de73db9511549
PORTED=$here/xnu/patches-10063

case $cmd in
setup)
	[ -d "$DIR/.git" ] || git clone -q --filter=blob:none --no-checkout https://github.com/apple-oss-distributions/xnu.git "$DIR"
	cd "$DIR"
	git checkout -q -f "$TAG"
	git checkout -q -B port-10063
	tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
	git -C "$tmp" init -q && git -C "$tmp" fetch -q --depth 1 "$DXB_REPO" "$DXB_SHA" && git -C "$tmp" checkout -q FETCH_HEAD
	for p in "$tmp"/patches/15.0/*.patch; do
		if git apply --check "$p" 2>/dev/null; then git apply --index "$p"; echo "dxb $(basename "$p"): applied"
		else echo "dxb $(basename "$p"): skipped (as dxb does)"; fi
	done
	git commit -q -m "dxb patches/15.0 at ${DXB_SHA:0:7}" --allow-empty
	echo "port-10063 ready in $DIR"
	;;
replay)
	cd "$DIR"
	git checkout -q -f port-10063
	base=$(git log --format=%H --grep='^dxb patches/15.0' -1)
	git reset -q --hard "$base"
	for p in "$here"/xnu/patches/*.patch; do
		n=$(basename "$p")
		src=$p; [ -f "$PORTED/$n" ] && src=$PORTED/$n
		[ -f "$PORTED/$n.drop" ] && { echo "$n dropped ($(head -1 "$PORTED/$n.drop"))"; continue; }
		if git apply --index "$src" 2>/dev/null; then r=clean
		elif git apply --index --3way "$src" >/dev/null 2>&1; then r=merged
		elif git reset -q --hard HEAD && patch -p1 -s --dry-run --fuzz=2 -f < "$src" >/dev/null 2>&1; then
			# offsets / small context drift (patches without blob ids cannot merge 3-way): applied with
			# GNU patch, regenerated into xnu/patches-10063/ so the next replay is clean. Review those.
			patch -p1 -s --fuzz=2 -f --no-backup-if-mismatch < "$src" >/dev/null
			git add -A
			mkdir -p "$PORTED"
			git diff --cached > "$PORTED/$n"
			r="fuzzed (regenerated: review xnu/patches-10063/$n)"
		else
			r="FAIL $(git diff --name-only --diff-filter=U | tr '\n' ' ')"
			git reset -q --hard HEAD
			echo "$n $r"
			echo "stopped: port $n by hand in $DIR, commit it as \"$n\", then: $0 export $n $DIR"
			exit 1
		fi
		git commit -q -m "$n" --no-verify --allow-empty
		echo "$n $r"
	done
	echo "all patches applied"
	;;
export)
	n=${2:?patch name}; DIR=${3:-$here/../xnu-port}
	cd "$DIR"
	c=$(git log --format=%H --grep="^$n\$" -1)
	[ -n "$c" ] || { echo "no commit named $n in $DIR" >&2; exit 1; }
	mkdir -p "$PORTED"
	git diff "$c~1" "$c" > "$PORTED/$n"
	echo "$PORTED/$n"
	;;
*) sed -n '2,21p' "$0"; exit 1 ;;
esac
