#!/usr/bin/env bash
# Port workspace for moving xnu/patches (written for xnu-8796.141.3, macOS 13.5) to another xnu,
# first xnu-10063.141.1 (macOS 14.6 = iPadOS 17.7.x kernels; also UniXNU's ipados-17.7.11 profile).
#
#   tools/xnu-port.sh setup [DIR]    clone apple-oss-distributions/xnu (partial, blobs on demand) into DIR
#                                    (default ../xnu-port), branch port-10063 = xnu-10063.141.1 + the sources
#                                    staged by xnu/patches-10063/*.sh (pthread, BearSSL, HFS), one commit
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

# 0 (true) when the patch modifies a file that is not in the tree (e.g. staged sources missing): GNU patch -f
# would skip such a file without a reject.
missing_targets() {
	local f
	while read -r f; do
		[ -e "$f" ] || { echo "  missing target: $f" >&2; return 0; }
	done < <(grep -E '^(---) a/' "$1" | sed 's|^--- a/||; s|\t.*||' | sort -u)
	return 1
}

# GNU patch with rejects; succeeds only if every rejected hunk is a pure addition to a */conf/files* build
# list (line order there does not matter), whose added lines are then appended to that file.
conf_append() {
	missing_targets "$1" && return 1
	local rej; rej=$(mktemp)
	patch -p1 -s --fuzz=2 -f --no-backup-if-mismatch -r "$rej" < "$1" >/dev/null 2>&1
	python3 - "$rej" <<'PY'
import re, sys
text = open(sys.argv[1]).read()
if not text.strip():
    sys.exit(0)
cur = None; adds = {}; ok = True
for line in text.splitlines():
    m = re.match(r'^\+\+\+ b/(\S+)', line) or re.match(r'^\+\+\+ (\S+)', line)
    if m:
        cur = m.group(1); continue
    if line.startswith('--- ') or line.startswith('@@') or line.startswith('***') or line.startswith('diff '):
        continue
    if cur is None or not re.search(r'(^|/)conf/files', cur):
        ok = False; break
    if line.startswith('-'):
        ok = False; break
    if line.startswith('+'):
        adds.setdefault(cur, []).append(line[1:])
if not ok or not adds:
    sys.exit(1)
for f, lines in adds.items():
    body = open(f).read()
    if not body.endswith('\n'):
        body += '\n'
    open(f, 'w').write(body + '\n'.join(lines) + '\n')
PY
	local rc=$?; rm -f "$rej"; return $rc
}

case $cmd in
setup)
	[ -d "$DIR/.git" ] || git clone -q --filter=blob:none --no-checkout https://github.com/apple-oss-distributions/xnu.git "$DIR"
	cd "$DIR"
	git checkout -q -f "$TAG"
	git checkout -q -B port-10063
	# As dxb's build.sh: every *.sh first (our staging scripts), then the patches in name order (ours, 0xxx,
	# before dxb's own). Without Xcode, a stand-in TargetConditionals.h (compile checks only).
	fake=$(mktemp -d); trap 'rm -rf "$fake"' EXIT
	if ! command -v xcrun >/dev/null; then
		mkdir -p "$fake/sdk/usr/include"
		echo '/* stand-in: xnu-port.sh without Xcode */' > "$fake/sdk/usr/include/TargetConditionals.h"
		printf '#!/bin/sh\necho %s/sdk\n' "$fake" > "$fake/xcrun"; chmod +x "$fake/xcrun"
		export PATH=$fake:$PATH
	fi
	for sc in "$PORTED"/*.sh; do
		echo "staging: $(basename "$sc")"
		MACHINE_CONFIG=SWEET MACOS_VERSION=14.6 bash "$sc"
	done
	git add -A && git commit -q -m "base: $TAG + staged sources" --allow-empty
	echo "port-10063 ready in $DIR"
	;;
replay)
	cd "$DIR"
	git checkout -q -f port-10063
	base=$(git log --format=%H --grep='^base: ' -1)
	git reset -q --hard "$base"
	for p in "$here"/xnu/patches/*.patch; do
		n=$(basename "$p")
		src=$p; [ -f "$PORTED/$n" ] && src=$PORTED/$n
		[ -f "$PORTED/$n.drop" ] && { echo "$n dropped ($(head -1 "$PORTED/$n.drop"))"; continue; }
		if git apply --index "$src" 2>/dev/null; then r=clean
		elif git apply --index --3way "$src" >/dev/null 2>&1; then
			# CI (dxb) applies with plain git apply: keep the merged result as the 10063 version
			mkdir -p "$PORTED"
			if git diff --cached --quiet; then
				# already in this xnu: nothing to apply (empty patch files break dxb's git apply)
				echo "already upstream in $TAG" > "$PORTED/$n.drop"; rm -f "$PORTED/$n"
				r="already applied upstream (dropped: xnu/patches-10063/$n.drop)"
			else
				git diff --cached > "$PORTED/$n"
				r="merged (regenerated: xnu/patches-10063/$n)"
			fi
		elif git reset -q --hard HEAD && git clean -fdq && ! missing_targets "$src" && patch -p1 -s --dry-run --fuzz=2 -f < "$src" >/dev/null 2>&1; then
			# offsets / small context drift (patches without blob ids cannot merge 3-way): applied with
			# GNU patch, regenerated into xnu/patches-10063/ so the next replay is clean. Review those.
			patch -p1 -s --fuzz=2 -f --no-backup-if-mismatch < "$src" >/dev/null
			git add -A
			mkdir -p "$PORTED"
			git diff --cached > "$PORTED/$n"
			r="fuzzed (regenerated: review xnu/patches-10063/$n)"
		elif git reset -q --hard HEAD && git clean -fdq && conf_append "$src"; then
			git add -A
			mkdir -p "$PORTED"
			git diff --cached > "$PORTED/$n"
			r="fuzzed+appended (only conf/files additions rejected: review xnu/patches-10063/$n)"
		else
			git reset -q --hard HEAD && git clean -fdq
			r="FAIL $(git diff --name-only --diff-filter=U | tr '\n' ' ')"
			git reset -q --hard HEAD && git clean -fdq
			echo "$n $r"
			echo "stopped: port $n by hand in $DIR, commit it as \"$n\", then: $0 export $n $DIR"
			exit 1
		fi
		git commit -q -m "$n" --no-verify --allow-empty
		echo "$n $r"
	done
	# patches that exist only for this xnu (e.g. 1000-*): after the series, in name order
	for p in "$PORTED"/*.patch; do
		n=$(basename "$p")
		[ -f "$here/xnu/patches/$n" ] && continue
		if git apply --index "$p" 2>/dev/null; then git commit -q -m "$n" --no-verify; echo "$n clean (10063 only)"
		else echo "$n FAIL (10063 only)"; exit 1; fi
	done
	echo "all patches applied; dxb's patches/15.0 on top (dxb skips what does not apply):"
	tmp=$(mktemp -d)
	git -C "$tmp" init -q && git -C "$tmp" fetch -q --depth 1 "$DXB_REPO" "$DXB_SHA" && git -C "$tmp" checkout -q FETCH_HEAD
	for p in "$tmp"/patches/15.0/*.patch; do
		git apply --check "$p" 2>/dev/null && echo "  dxb $(basename "$p"): applies" || echo "  dxb $(basename "$p"): skipped"
	done
	rm -rf "$tmp"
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
