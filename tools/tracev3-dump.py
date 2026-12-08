#!/usr/bin/env python3
"""Print os_log messages from iOS tracev3 files, format strings taken from the dyld shared cache.

  tools/tracev3-dump.py DSC TRACEV3... [--grep REGEX] [--lib REGEX] [--exe BINARY]... [--proc]

DSC is the device's dyld_shared_cache_arm64 (its .01, .02... subcaches beside it). iOS keeps no
uuidtext, so messages from shared-cache code are formatted with the cache's own strings; messages
whose format string lives in a program (main executable) are printed as "<exe+0xOFF>" with their
arguments, unless --exe names that program (thin arm64 Mach-O, e.g. copied from the root): a process
is matched to the --exe binary in which most of its offsets land on format-like C strings, and is then
labelled with its name. --proc prefixes the firehose process id. Prints: level, library or program, message. --grep keeps lines matching REGEX, --lib keeps messages
from libraries matching REGEX. Get the files with tools/hfs-pull.py OUT /private/var/db/diagnostics.

Layout after mandiant/macos-UnifiedLogs (Apache-2.0): chunk headers, LZ4 chunksets, firehose
preamble/entries/items. Only log entries (activity type 4) are decoded; no timestamps or process
names. --proc prints the pid taken from the catalog (else the firehose process id).
"""
import bisect, glob, os, re, struct, sys

LEVELS = {0: 'Default', 1: 'Info', 2: 'Debug', 0x10: 'Error', 0x11: 'Fault'}


def lz4_block(src, size):
    out = bytearray()
    i = 0
    n = len(src)
    while i < n:
        tok = src[i]
        i += 1
        lit = tok >> 4
        if lit == 15:
            while True:
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        out += src[i:i + lit]
        i += lit
        if i >= n or len(out) >= size:
            break
        off = src[i] | src[i + 1] << 8
        i += 2
        ml = tok & 15
        if ml == 15:
            while True:
                b = src[i]
                i += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        st = len(out) - off
        if off >= ml:
            out += out[st:st + ml]
        else:
            for k in range(ml):
                out.append(out[st + k])
    return bytes(out)


def chunks(data):
    p = 0
    while p + 16 <= len(data):
        tag, sub, size = struct.unpack('<IIQ', data[p:p + 16])
        yield tag, data[p + 16:p + 16 + size]
        p = (p + 16 + size + 7) & ~7


class DSC:
    def __init__(self, path):
        self.maps = []          # (address, size, file data, file offset)
        self.images = []        # (address, name)
        files = [path] + sorted(f for f in glob.glob(path + '.*') if re.search(r'\.\d+$', f))
        for f in files:
            d = open(f, 'rb').read()
            moff, mcnt = struct.unpack('<II', d[0x10:0x18])
            for i in range(mcnt):
                a, s, fo = struct.unpack('<QQQ', d[moff + 32 * i:moff + 32 * i + 24])
                self.maps.append((a, s, d, fo))
            if f == path:
                ioff, icnt = struct.unpack('<II', d[0x1c0:0x1c8])
                for i in range(icnt):
                    a, _, _, po = struct.unpack('<QQQI', d[ioff + 32 * i:ioff + 32 * i + 28])
                    self.images.append((a, d[po:d.index(b'\0', po)].decode().rsplit('/', 1)[-1]))
        self.maps.sort()
        self.base = self.maps[0][0]
        self.images.sort()
        self.image_addrs = [a for a, _ in self.images]

    def cstr(self, addr):
        for a, s, d, fo in self.maps:
            if a <= addr < a + s:
                o = fo + addr - a
                e = d.index(b'\0', o)
                return d[o:e].decode('utf-8', 'replace')
        return None

    def image(self, addr):
        i = bisect.bisect_right(self.image_addrs, addr) - 1
        return self.images[i][1] if i >= 0 else '?'


def items(data):
    """(kind, value) list from an entry's items area."""
    if len(data) < 2:
        return []
    n = data[1]
    p = 2
    out, pending = [], []
    for _ in range(n):
        if p + 2 > len(data):
            break
        t, s = data[p], data[p + 1]
        p += 2
        if t in (0x00, 0x02):
            out.append(('num', int.from_bytes(data[p:p + s], 'little', signed=True) if s else 0))
            p += s
        elif t in (0x10, 0x12):
            p += s                                      # precision: not an argument
        elif t in (0x20, 0x22, 0x40, 0x42, 0x30, 0x32, 0xf2):
            off, size = struct.unpack('<HH', data[p:p + 4])
            p += 4
            out.append(['str', size, t])
            pending.append(out[-1])
        elif t in (0x01, 0x05, 0x45, 0x85, 0x21, 0x25, 0x35, 0x81, 0xf1, 0x31, 0x41):
            p += 4
            out.append(('priv', '<private>'))
        else:
            p += s
            out.append(('?', f'<item {t:#x}>'))
    for it in pending:                                  # strings follow, in item order
        size, t = it[1], it[2]
        raw = data[p:p + size]
        p += size
        if t in (0x30, 0x32, 0xf2):
            it[:] = ['str', raw.hex()]
        else:
            it[:] = ['str', raw.split(b'\0')[0].decode('utf-8', 'replace') if size else '(null)']
    return [(k, v) for k, v, *_ in out]


FMT = re.compile(r'%(\{[^}]*\})?[-+ #0]*(\d+|\*)?(\.(\d+|\*))?(hh|h|ll|l|q|z|t|j|L)?([diouxXfFeEgGcsSpPaA@%])')


def render(fmt, args):
    vals = [v for k, v in args]
    it = iter(vals)

    def sub(m):
        if m.group(6) == '%':
            return '%'
        if m.group(2) == '*':
            next(it, None)
        if m.group(4) == '*':
            next(it, None)
        v = next(it, '<?>')
        conv = m.group(6)
        if isinstance(v, int):
            if conv in 'xXp':
                return hex(v & 0xffffffffffffffff)
            if conv in 'uo':
                return str(v & 0xffffffffffffffff)
            if conv == 'c':
                return chr(v & 0xff)
            return str(v)
        return str(v)
    try:
        return FMT.sub(sub, fmt)
    except Exception:
        return fmt + ' ' + repr(vals)


def entries(fire):
    first_proc, second_proc = struct.unpack('<QI', fire[:12])
    pub_size = struct.unpack('<H', fire[16:18])[0]
    pub = fire[32:32 + max(0, pub_size - 16)]
    p = 0
    while p + 24 <= len(pub):
        atype, ltype, flags, fsl, tid, d1, d2, dsize = struct.unpack('<BBHIQIHH', pub[p:p + 24])
        if atype == 0:
            break
        body = pub[p + 24:p + 24 + dsize]
        p += 24 + dsize
        p = (p + 7) & ~7
        if atype != 4:
            continue
        q = 0
        if flags & 0x1:
            q += 8
        if flags & 0x40:
            q += 4
        if flags & 0x100:
            q += 4
        q += 4                                          # pc_id
        ftype = flags & 0xe
        large_off = large_sc = 0
        kind = 'main'
        if ftype == 0xc:
            if flags & 0x20:
                large_off = struct.unpack('<H', body[q:q + 2])[0]
                q += 2
            large_sc = struct.unpack('<H', body[q:q + 2])[0]
            q += 2
            kind = 'dsc'
        elif ftype == 0x8:
            q += 2
            kind = 'abs'
        elif ftype == 0x2 or ftype == 0x4:
            if flags & 0x20:
                large_off = struct.unpack('<H', body[q:q + 2])[0]
                q += 2
            kind = 'dsc' if ftype == 0x4 else 'main'
        elif ftype == 0xa:
            q += 16
            kind = 'uuid'
        if flags & 0x200:
            q += 2
        if flags & 0x400:
            q += 1
        if flags & 0x800:
            q += 4
        off = fsl
        if large_off:
            if large_off in (1, 2) and large_off > large_sc:
                off += 0x80000000 * large_off
            elif large_sc:
                off += 0x100000000 * (large_sc // 2)
            else:
                off += 0x100000000 * large_off
        elif large_sc:
            off += 0x100000000 * (large_sc // 2)
        yield ltype, kind, off, items(body[q:]), first_proc


def exe_string(data, off):
    if off >= len(data):
        return None
    e = data.find(b'\0', off)
    if e < 0 or e - off > 2000:
        return None
    raw = data[off:e]
    if len(raw) < 2 or (off and data[off - 1] != 0):
        return None
    try:
        s = raw.decode('utf-8')
    except UnicodeDecodeError:
        return None
    return s if all(c.isprintable() or c in '\n\t' for c in s) else None


PIDS = {}                                       # firehose first_proc_id -> pid, from catalogs


def catalog(body):
    sub_off, proc_off, nproc = struct.unpack('<HHH', body[:6])
    p = 24 + proc_off
    for _ in range(nproc):
        if p + 40 > len(body):
            return
        first, _second, pid = struct.unpack('<QII', body[p + 8:p + 24])
        nuuid = struct.unpack('<I', body[p + 36:p + 40])[0]
        p += 44 + 16 * nuuid
        nsub = struct.unpack('<I', body[p:p + 4])[0]
        p += 8 + 6 * nsub
        p += (8 - 6 * nsub % 8) % 8
        PIDS[first] = pid


def messages(paths):
    for path in paths:
        data = open(path, 'rb').read()
        for tag, body in chunks(data):
            if tag == 0x600b:
                try:
                    catalog(body)
                except struct.error:
                    pass
                continue
            if tag != 0x600d:
                continue
            if body[:4] == b'bv41':
                usize, csize = struct.unpack('<II', body[4:12])
                plain = lz4_block(body[12:12 + csize], usize)
            elif body[:4] == b'bv4-':
                plain = body[8:8 + struct.unpack('<I', body[4:8])[0]]
            else:
                continue
            for ctag, cbody in chunks(plain):
                if ctag == 0x6001:
                    yield from entries(cbody)


def main():
    args = sys.argv[1:]
    grep = lib = None
    show_proc = '--proc' in args
    if show_proc:
        args.remove('--proc')
    exes = {}
    while '--exe' in args:
        i = args.index('--exe')
        exes[os.path.basename(args[i + 1])] = open(args[i + 1], 'rb').read()
        del args[i:i + 2]
    if '--grep' in args:
        i = args.index('--grep')
        grep = re.compile(args[i + 1], re.I)
        del args[i:i + 2]
    if '--lib' in args:
        i = args.index('--lib')
        lib = re.compile(args[i + 1], re.I)
        del args[i:i + 2]
    if len(args) < 2:
        sys.exit(__doc__)
    dsc = DSC(args[0])
    owner = {}
    if exes:                                    # which program each process is
        votes, totals = {}, {}
        for ltype, kind, off, its, proc in messages(args[1:]):
            if kind == 'main':
                totals[proc] = totals.get(proc, 0) + 1
                for name, data in exes.items():
                    if exe_string(data, off) is not None:
                        votes.setdefault(proc, {}).setdefault(name, 0)
                        votes[proc][name] += 1
        for proc, v in votes.items():
            name, n = max(v.items(), key=lambda x: x[1])
            if n >= 0.9 * totals[proc]:
                owner[proc] = name
        print('processes matched: ' + ', '.join(f'{p:#x}={n}' for p, n in sorted(owner.items())), file=sys.stderr)
    for ltype, kind, off, its, proc in messages(args[1:]):
        if kind == 'dsc':
            addr = dsc.base + off
            fmt = dsc.cstr(addr) or f'<dsc+{off:#x}>'
            where = dsc.image(addr)
        elif kind == 'main' and proc in owner:
            where = owner[proc]
            fmt = exe_string(exes[where], off) or f'<main+{off:#x}>' + ' %@' * len(its)
        else:
            fmt = f'<{kind}+{off:#x}>' + ' %@' * len(its)
            where = f'proc{proc:#x}'
        if lib and not lib.search(where):
            continue
        line = f'{LEVELS.get(ltype, ltype)} {where}: {render(fmt, its)}'
        if show_proc:
            line = (f'[pid {PIDS[proc]}] ' if proc in PIDS else f'[{proc:#x}] ') + line
        if grep and not grep.search(line):
            continue
        print(line)

main()
