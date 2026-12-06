#!/usr/bin/env python3
"""Copy files out of the iOS HFS+ root without mounting it: from the phone in recovery (adb) or a local image.

  tools/hfs-pull.py [--image IMG] OUT_DIR PATH...
  tools/hfs-pull.py [--image IMG] --ls PATH

Without --image it reads the phone's iosroot (falling back to userdata) block by block through
`adb exec-out dd` (TWRP cannot mount HFS+). Every PATH (a file or a folder, copied recursively)
lands under OUT_DIR with its path kept, e.g. OUT_DIR/private/var/db/diagnostics/... Reads the
volume header, the catalog and extents overflow B-trees, then each file's extents. Plain data
forks only: files compressed with decmpfs are reported and skipped. The journal is not replayed:
after a crash the newest catalog changes may still sit only in the journal (warned about).

Made to read logd's store (/private/var/db/diagnostics) after an iPadOS boot.
"""
import os, struct, subprocess, sys

DEVICES = ('/dev/block/by-name/iosroot', '/dev/block/by-name/userdata', '/dev/block/bootdevice/by-name/userdata')


class LocalReader:
    def __init__(self, path):
        self.f = open(path, 'rb')

    def read(self, off, size):
        self.f.seek(off)
        return self.f.read(size)


class AdbReader:
    """Reads with dd on the phone; 4 KiB aligned, joined runs."""
    BS = 4096

    def __init__(self):
        out = subprocess.run(['adb', 'shell', 'for d in %s; do [ -e $d ] && readlink -f $d && break; done' % ' '.join(DEVICES)],
                             capture_output=True, text=True, check=True).stdout.strip()
        if not out:
            sys.exit('no iosroot/userdata block device on the phone (is it in recovery?)')
        self.dev = out.splitlines()[0]
        print('reading', self.dev, file=sys.stderr)

    def read(self, off, size):
        first = off // self.BS
        last = (off + size + self.BS - 1) // self.BS
        data = subprocess.run(['adb', 'exec-out', f'dd if={self.dev} bs={self.BS} skip={first} count={last - first} 2>/dev/null'],
                              capture_output=True, check=True).stdout
        start = off - first * self.BS
        got = data[start:start + size]
        if len(got) != size:
            sys.exit(f'short read at {off}: {len(got)} of {size} bytes')
        return got


def fork(b):
    size, clump, blocks = struct.unpack('>QII', b[:16])
    ext = [struct.unpack('>II', b[16 + 8 * i:24 + 8 * i]) for i in range(8)]
    return size, blocks, [e for e in ext if e[1]]


class HFS:
    def __init__(self, r):
        self.r = r
        vh = r.read(1024, 512)
        sig, ver, attrs = struct.unpack('>2sHI', vh[:8])
        if sig not in (b'H+', b'HX'):
            sys.exit(f'no HFS+ volume header (signature {sig!r})')
        self.bs = struct.unpack('>I', vh[40:44])[0]
        if attrs & 0x2000:     # kHFSVolumeJournaledBit
            jib = struct.unpack('>I', vh[12:16])[0]
            info = r.read(jib * self.bs, 52)
            joff, jsize = struct.unpack('>QQ', info[36:52])
            hdr = r.read(joff, 32)
            magic, endian, start, end = struct.unpack('<IIQQ', hdr[:24])
            if magic == 0x4a4e4c78 and start != end:
                print('warning: the journal is not empty (unclean shutdown): newest changes may be missing', file=sys.stderr)
        self.overflow = {}
        ext = fork(vh[192:272])
        self.load_overflow(self.read_fork(3, *ext, b'\0'))
        self.cat = self.read_fork(4, *fork(vh[272:352]), b'\0')
        self.load_catalog()

    def read_fork(self, fid, size, blocks, extents, ftype=b'\0'):
        have = sum(c for _, c in extents)
        if have < blocks:
            extents = extents + self.overflow.get((fid, ftype[0]), [])
        out = bytearray()
        for start, count in extents:
            out += self.r.read(start * self.bs, count * self.bs)
            if len(out) >= size:
                break
        return bytes(out[:size])

    @staticmethod
    def leaves(tree):
        node_size = struct.unpack('>H', tree[32:34])[0]
        first = struct.unpack('>I', tree[24:28])[0]
        n = first
        while n:
            node = tree[n * node_size:(n + 1) * node_size]
            flink, blink, kind, height, nrec = struct.unpack('>IIbBH', node[:12])
            offs = [struct.unpack('>H', node[node_size - 2 * (i + 1):node_size - 2 * i])[0] for i in range(nrec + 1)]
            for i in range(nrec):
                yield node[offs[i]:offs[i + 1]]
            n = flink

    def load_overflow(self, tree):
        if not tree:
            return
        for rec in self.leaves(tree):
            klen, ftype, _, fid, start = struct.unpack('>HBBII', rec[:12])
            data = rec[2 + klen:2 + klen + 64]
            self.overflow.setdefault((fid, ftype), []).extend(
                e for e in (struct.unpack('>II', data[8 * i:8 * i + 8]) for i in range(8)) if e[1])

    def load_catalog(self):
        self.children = {}
        for rec in self.leaves(self.cat):
            klen, parent, nlen = struct.unpack('>HIH', rec[:8])
            name = rec[8:8 + 2 * nlen].decode('utf-16-be')
            data = rec[2 + klen:]
            rtype = struct.unpack('>H', data[:2])[0]
            if rtype == 1:
                self.children.setdefault(parent, {})[name] = ('d', struct.unpack('>I', data[8:12])[0], None, 0)
            elif rtype == 2:
                fid = struct.unpack('>I', data[8:12])[0]
                bsd_flags = data[41]           # permissions.ownerFlags
                self.children.setdefault(parent, {})[name] = ('f', fid, fork(data[88:168]), bsd_flags)

    def lookup(self, path):
        node = ('d', 2, None, 0)                # root folder id 2
        for part in [p for p in path.split('/') if p]:
            if node[0] != 'd' or part not in self.children.get(node[1], {}):
                return None
            node = self.children[node[1]][part]
        return node

    def walk(self, path, node):
        if node[0] == 'f':
            yield path, node
            return
        for name, child in sorted(self.children.get(node[1], {}).items()):
            yield from self.walk(path.rstrip('/') + '/' + name, child)


def main():
    args = sys.argv[1:]
    image = None
    if args[:1] == ['--image']:
        image, args = args[1], args[2:]
    if not args:
        sys.exit(__doc__)
    hfs = HFS(LocalReader(image) if image else AdbReader())
    if args[0] == '--ls':
        node = hfs.lookup(args[1])
        if node is None:
            sys.exit(f'{args[1]}: not found')
        for p, n in hfs.walk(args[1], node):
            print(f'{n[2][0]:>12} {p}')
        return
    out, paths = args[0], args[1:]
    total = 0
    for want in paths:
        node = hfs.lookup(want)
        if node is None:
            print(f'{want}: not found', file=sys.stderr)
            continue
        for p, n in hfs.walk(want, node):
            size, blocks, extents = n[2]
            if n[3] & 0x20:                     # UF_COMPRESSED
                print(f'skipped (decmpfs compressed): {p}', file=sys.stderr)
                continue
            data = hfs.read_fork(n[1], size, blocks, extents)
            dst = os.path.join(out, p.lstrip('/'))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, 'wb') as f:
                f.write(data)
            total += len(data)
            print(f'{len(data):>12} {p}')
    print(f'{total} bytes copied to {out}', file=sys.stderr)


main()
