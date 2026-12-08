#!/usr/bin/env bash
# iPadOS 17 payload (boot 13 recipe): iPad7,1 identity, boot 125's hardware options, no iOS 16 add-ons,
# edited launchd.plist (research/launchd-ipad17/launchd.txt: never launchd-undo.txt, that panics) and the
# containermanagerd feature-flag override. Kernel: xnu.yml run with macos_version=14.6.
#   tools/ipad17-payload.sh RUN_ID      -> shim/out/ipad17-payload.bin
# Write it from TWRP: printf 'yes\n' | tools/dualboot-install.sh payload shim/out/ipad17-payload.bin
set -euo pipefail
cd "$(dirname "$0")/.."
run=${1:?xnu 14.6 run id}
out=xnu/out/run-$run
[ -f "$out/kernel.development.sweet" ] || gh run download "$run" -n xnu-kernel -D "$out"
python3 tools/mkadt.py shim/out/ipad17.adt --device iPad7,1 --highmem --display-height 2502 \
    --touch-fw research/apollo-fw/novatek_nt36675_j3s_fw01.bin \
    --gmu-fw research/apollo-gpu/a650_gmu.bin --sqe-fw research/apollo-gpu/a650_sqe.fw \
    --zap-mdt research/apollo-gpu/a650_zap.mdt --zap-seg research/apollo-gpu/a650_zap.b02 \
    --wifi-fw research/apollo-wifi \
    --files-from tools/root-files/files.txt --files-from research/launchd-ipad17/launchd.txt \
    --files-from tools/root-files/containermanagerd-ipad17.txt \
    --option apollo_rtc=1 --option apollo_power=1 --option sweetbattery=1
# mkpayload truncates the cmdline beyond 607 characters without a word
python3 tools/mkpayload.py "$out/kernel.development.sweet" shim/out/ipad17.adt shim/out/ipad17-payload.bin \
    --cmdline 'debug=0xc serial=3 cpumask=0xf1 keepsyms=1 -enable_kprintf_spam -noprogress rd=ufsroot0 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin ufsrw=1 rootrw=1 launchd_unsecure_cache=1 wdt=-1 ufslogsecs=1 sweetfb_noconsole=1 sweetfb_height=2502 sweetfb_hz=60 sweetgpu=22 sweetgpukeep=1 sweetgpulevel=6 sweetwifi=12 sweetsc=usermanagerd,containermanagerd,backboardd sweetinject=- sweetfix=0 sweetnull=usermanagerd,containermanagerd,backboardd'
ls -la shim/out/ipad17-payload.bin
