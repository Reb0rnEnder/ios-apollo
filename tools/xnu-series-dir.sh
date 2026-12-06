#!/usr/bin/env bash
# The kernel patch series for one macOS (= xnu) release, copied into DIR for darwin-xnu-build.
#
#   tools/xnu-series-dir.sh MACOS_VERSION DIR
#
#   13.5 (xnu-8796.141.3): xnu/patches/*.patch and *.sh as they are.
#   14.6 (xnu-10063.141.1): xnu/patches/*.patch, each replaced by xnu/patches-10063/NAME when that exists and
#        left out when xnu/patches-10063/NAME.drop exists; plus the patches only in xnu/patches-10063 (1000-*);
#        the staging scripts (*.sh) only from xnu/patches-10063 (pinned to macOS 14.6 sources).
# Prints the names of the patches it copied (what xnu.yml checks were all applied).
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
ver=${1:?macOS version}; dir=${2:?dir}
mkdir -p "$dir"
case $ver in
13.5)
	cp "$here"/xnu/patches/*.patch "$here"/xnu/patches/*.sh "$dir"/
	(cd "$here/xnu/patches" && ls *.patch)
	;;
14.6)
	p10=$here/xnu/patches-10063
	for p in "$here"/xnu/patches/*.patch; do
		n=$(basename "$p")
		[ -f "$p10/$n.drop" ] && continue
		if [ -f "$p10/$n" ]; then cp "$p10/$n" "$dir/$n"; else cp "$p" "$dir/$n"; fi
		echo "$n"
	done
	for p in "$p10"/*.patch; do
		n=$(basename "$p")
		[ -f "$here/xnu/patches/$n" ] && continue
		cp "$p" "$dir/$n"
		echo "$n"
	done
	cp "$p10"/*.sh "$dir"/
	;;
*)
	echo "no patch series for macOS $ver (13.5 or 14.6)" >&2
	exit 1
	;;
esac
