#!/usr/bin/env python3
"""Build the dual-boot image: our shim as the kernel, Android's kernel and ramdisk behind a boot menu.

  mkdualboot.py STOCK_BOOT.img SHIM_IMAGE OUT.img [--xnu payload.bin] [--default android|ios]
                [--timeout SECONDS] [--ios-part NAME] [--max-size BYTES]

STOCK_BOOT.img is Android's own boot image (boot header v2, as on the phone). Its header, kernel
command line and dtb are kept as they are, so ABL prepares the FDT for Android exactly as it does
when it boots the stock image (bootargs, androidboot.*, the dtbo overlays); the shim (shim/build.sh's
out/Image) replaces the kernel and the ramdisk becomes a SWEETDB1 container (shim/menu.c):

  0x00 "SWEETDB1", u32 version 1, u32 default entry (0 Android, 1 iOS), u32 timeout in s, u32 flags
  0x18 u64 kernel off/size, u64 ramdisk off/size, u64 xnu payload off/size (0 = read from ios_part)
  0x48 char ios_part[36]
  every part 4 KiB aligned, offsets from the container's start; the kernel at 0x2000 or later, so that
  0x800-0x1fff is free: the shim copies its copy-and-jump code there (shim/menu.c).

--xnu embeds an xnu payload (tools/mkpayload.py); without it the iOS entry reads the payload from
the GPT partition --ios-part (default iosboot: `fastboot flash iosboot shim/out/payload.bin`).
The image must fit the boot partition (--max-size, default 128 MiB).
"""
import argparse, gzip, hashlib, struct, sys

HDR_V2 = struct.Struct('<8s10I16s512s32s1024sIQIIQ')
assert HDR_V2.size == 1660
CONTAINER = struct.Struct('<8s4I6Q36s')
ALIGN = 4096


def pad(b, n=None):
    n = n or ALIGN
    return b + b'\0' * (-len(b) % n)


def read_boot(path):
    blob = open(path, 'rb').read()
    f = list(HDR_V2.unpack_from(blob))
    (magic, ksize, kaddr, rsize, raddr, ssize, saddr, tags, page, hver, osver,
     name, cmdline, bid, extra, dtbo_size, dtbo_off, hsize, dtb_size, dtb_addr) = f
    if magic != b'ANDROID!' or hver != 2:
        sys.exit(f'{path}: not a boot image with header version 2 (version {hver})')
    off = page
    parts = {}
    for key, size in (('kernel', ksize), ('ramdisk', rsize), ('second', ssize),
                      ('dtbo', dtbo_size), ('dtb', dtb_size)):
        parts[key] = blob[off:off + size]
        off += -(-size // page) * page
    return f, parts


def boot_id(kernel, ramdisk, second, dtbo, dtb):
    """mkbootimg's id: sha1 over every section and its size."""
    h = hashlib.sha1()
    for part in (kernel, ramdisk, second, dtbo, dtb):
        h.update(part)
        h.update(struct.pack('<I', len(part)))
    return h.digest().ljust(32, b'\0')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('stock')
    ap.add_argument('shim')
    ap.add_argument('out')
    ap.add_argument('--xnu')
    ap.add_argument('--default', choices=('android', 'ios'), default='android')
    ap.add_argument('--timeout', type=int, default=5)
    ap.add_argument('--ios-part', default='iosboot')
    ap.add_argument('--max-size', type=int, default=128 << 20)
    ap.add_argument('--verbose', action='store_true', help='Android: show the addresses and probes before the jump')
    ap.add_argument('--claim-size', action='store_true', help="shim header claims Android's image_size")
    a = ap.parse_args()

    hdr, parts = read_boot(a.stock)
    if parts['ramdisk'][:8] == b'SWEETDB1':
        sys.exit(f'{a.stock} is already a dual-boot image: give the stock Android boot image')
    kernel = parts['kernel']
    if kernel[:2] == b'\x1f\x8b':
        kernel = gzip.decompress(kernel)
    if kernel[0x38:0x3c] != b'ARM\x64':
        sys.exit(f'{a.stock}: the kernel is not an arm64 Image (compressed some other way, or appended dtb)')
    if parts['second'] or parts['dtbo']:
        sys.exit(f'{a.stock}: has a second stage or recovery dtbo; not handled')
    if not parts['dtb']:
        sys.exit(f'{a.stock}: no dtb in the boot image')
    shim = open(a.shim, 'rb').read()
    if shim[0x38:0x3c] != b'ARM\x64':
        sys.exit(f'{a.shim}: not the shim Image (shim/out/Image)')
    # --claim-size: the shim's header claims Android's image_size, so that ABL lays the FDT and ramdisk
    # out as for the stock kernel.
    # (2026-12-06) Optional, off by default: with the claim, writes to 0xa2300000 froze the CPU; the
    # test without it decides whether the claim was the cause.
    if a.claim_size:
        shim = bytearray(shim)
        android_size = struct.unpack_from('<Q', kernel, 16)[0]
        if android_size > struct.unpack_from('<Q', shim, 16)[0]:
            struct.pack_into('<Q', shim, 16, android_size)
        shim = bytes(shim)
    xnu = open(a.xnu, 'rb').read() if a.xnu else b''
    if xnu and xnu[:8] != b'SWEETXNU':
        sys.exit(f'{a.xnu}: not a SWEETXNU payload (tools/mkpayload.py)')
    if len(a.ios_part.encode()) > 35:
        sys.exit('--ios-part: at most 35 characters')

    body = b''
    offs = {}
    # header page, then a page the shim runs its copy-and-jump code from (memory ABL loaded for us)
    start = 2 * ALIGN
    for key, data in (('kernel', kernel), ('ramdisk', parts['ramdisk']), ('xnu', xnu)):
        offs[key] = (start + len(body), len(data)) if data else (0, 0)
        body += pad(data)
    head = CONTAINER.pack(b'SWEETDB1', 1, 1 if a.default == 'ios' else 0, a.timeout, 1 if a.verbose else 0,
                          *offs['kernel'], *offs['ramdisk'], *offs['xnu'], a.ios_part.encode())
    container = head.ljust(start, b'\0') + body

    k_off = offs['kernel'][0]
    assert container[k_off + 0x38:k_off + 0x3c] == b'ARM\x64', 'container: kernel not at its offset'
    r_off, r_len = offs['ramdisk']
    assert container[r_off:r_off + r_len] == parts['ramdisk'], 'container: ramdisk not at its offset'
    page = hdr[8]
    dtb = parts['dtb']
    hdr[1], hdr[3] = len(shim), len(container)
    hdr[13] = boot_id(shim, container, b'', b'', dtb)
    out = pad(HDR_V2.pack(*hdr), page) + pad(shim, page) + pad(container, page) + pad(dtb, page)
    if len(out) > a.max_size:
        sys.exit(f'{a.out}: {len(out)} bytes, more than the boot partition ({a.max_size}); '
                 'leave --xnu out and flash the payload to the iOS boot partition instead')
    open(a.out, 'wb').write(out)
    text_offset, image_size = struct.unpack_from('<QQ', kernel, 8)
    print(f'{a.out}: {len(out)} bytes ({len(out) / (1 << 20):.1f} MiB of {a.max_size >> 20} MiB)')
    print(f'  Android kernel {len(kernel)} bytes (text_offset {text_offset:#x}, image_size {image_size:#x}), '
          f'ramdisk {len(parts["ramdisk"])} bytes, dtb {len(dtb)} bytes')
    print(f'  iOS: ' + (f'payload embedded ({len(xnu)} bytes)' if xnu else f'payload read from partition "{a.ios_part}"'))
    print(f'  default {a.default}, timeout {a.timeout} s' + (' (waits for a key)' if not a.timeout else ''))


if __name__ == '__main__':
    main()
