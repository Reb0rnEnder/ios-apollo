#!/usr/bin/env python3
"""launchd's job list with os_log mirrored to stderr for some daemons, as a file for the boot image.

  tools/launchd-oslog.py ROOT OUT_DIR NAME...

ROOT is the root image mounted read-only (its /System/Library/xpc/launchd.plist is the phone's). Every job whose
program's file name is one of NAME... gets ENV below (its os_log messages also go to stderr). Their
stderr is /dev/null; add the process names to the boot-arg sweetnull= and the kernel copies those writes into its
log (|name| lines). OUT_DIR gets launchd.plist + launchd.txt (mkadt.py --files-from) and the original +
launchd-undo.txt. Like tools/launchd-edit.py, which removes jobs instead.
"""
import os, plistlib, shutil, sys

# libsystem_trace's switches for a copy of os_log on stderr (17.7.11 strings); dyld passes them only when AMFI's
# dyld policy allows it: on our kernel boot-arg sweetinject must be set (sweetinject=- injects nothing)
ENV = {'OS_ACTIVITY_DT_MODE': 'YES', 'ACTIVITY_LOG_STDERR': '1', 'CFLOG_FORCE_STDERR': '1'}


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    root, out, names = sys.argv[1], sys.argv[2], set(sys.argv[3:])
    src = os.path.join(root, 'System/Library/xpc/launchd.plist')
    os.makedirs(out, exist_ok=True)
    shutil.copyfile(src, os.path.join(out, 'launchd-original.plist'))
    with open(src, 'rb') as f:
        pl = plistlib.load(f)
    done = []
    for group in pl.values():
        if not isinstance(group, dict):
            continue
        for path, job in group.items():
            if not isinstance(job, dict):
                continue
            prog = job.get('Program') or (job.get('ProgramArguments') or [''])[0]
            if os.path.basename(prog) in names:
                job.setdefault('EnvironmentVariables', {}).update(ENV)
                done.append(job.get('Label', path))
    if not done:
        sys.exit('no job runs any of ' + ', '.join(sorted(names)))
    dst = os.path.join(out, 'launchd.plist')
    with open(dst, 'wb') as f:
        plistlib.dump(pl, f, fmt=plistlib.FMT_BINARY)
    with open(os.path.join(out, 'launchd.txt'), 'w') as f:
        f.write(f'/System/Library/xpc/launchd.plist={os.path.abspath(dst)} 0:0:644\n')
    with open(os.path.join(out, 'launchd-undo.txt'), 'w') as f:
        f.write(f'/System/Library/xpc/launchd.plist={os.path.abspath(os.path.join(out, "launchd-original.plist"))} 0:0:644\n')
    print(f'os_log to stderr for {len(done)} jobs: {sorted(done)}; {dst} ({os.path.getsize(dst)} bytes)')


main()
