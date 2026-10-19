#!/usr/bin/env python3
"""Pack an Android boot image (header v0-v2) — the inverse of unpack_bootv2.py.

The layout is byte-for-byte what mkbootimg emits (verified by round-tripping
LineageOS/InfinityX rosemary images): header, then kernel, ramdisk, second,
dtb, each page-aligned. Load addresses are absolute (written straight into
the header, which is what LK reads). No AVB footer: the device boots
unlocked/orange-state, and footer-less was the plan in docs/04.

  mkbootv2.py --kernel Image --ramdisk rd.bin --pagesize 2048 \\
      --kernel-addr 0x40080000 --ramdisk-addr 0x47c80000 \\
      --tags-addr 0x4bc80000 --dtb-addr 0x4bc08000 --dtb dtb \\
      --cmdline "bootopt=..." --os-version-hex 0x220001aa -o boot.img
"""
import argparse
import struct
import sys

u = lambda x: int(x, 0)


def page(n, ps):
    return (n + ps - 1) // ps * ps


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--kernel', required=True)
    p.add_argument('--ramdisk', required=True)
    p.add_argument('--second', default=None)
    p.add_argument('--dtb', default=None)
    p.add_argument('--pagesize', type=int, required=True)
    p.add_argument('--header-version', type=int, default=2, choices=(0, 1, 2))
    p.add_argument('--kernel-addr', type=u, required=True)
    p.add_argument('--ramdisk-addr', type=u, required=True)
    p.add_argument('--second-addr', type=u, default=0)
    p.add_argument('--tags-addr', type=u, required=True)
    p.add_argument('--dtb-addr', type=u, default=0)
    p.add_argument('--cmdline', default='')
    p.add_argument('--name', default='')
    p.add_argument('--os-version-hex', type=u, default=0)
    p.add_argument('-o', '--output', required=True)
    a = p.parse_args()

    parts = [('kernel', open(a.kernel, 'rb').read()),
             ('ramdisk', open(a.ramdisk, 'rb').read())]
    if a.header_version >= 1 or a.second:
        parts.append(('second', open(a.second, 'rb').read() if a.second else b''))
    dtb = open(a.dtb, 'rb').read() if a.dtb else b''
    sizes = dict((n, len(b)) for n, b in parts)
    sizes['dtb'] = len(dtb)

    hdr = bytearray(1660)  # v2 header size (unpack_bootv2.py's header_size)
    struct.pack_into('<8s10I', hdr, 0, b'ANDROID!',
                     sizes['kernel'], a.kernel_addr,
                     sizes['ramdisk'], a.ramdisk_addr,
                     sizes.get('second', 0), a.second_addr,
                     a.tags_addr, a.pagesize, a.header_version, a.os_version_hex)
    # Fixed-width fields: pad (slice assignment of a shorter slice would
    # shrink the bytearray instead of padding it).
    def field(buf, off, width, data):
        data = data[:width - 1] + b'\0'              # always NUL-terminated
        buf[off:off + width] = data + b'\0' * (width - len(data))

    field(hdr, 48, 16, a.name.encode())
    cmd = a.cmdline.encode()
    field(hdr, 64, 512, cmd[:511])                    # cmdline[512]
    field(hdr, 608, 1024, cmd[511:511 + 1023])        # extra_cmdline[1024]
    if a.header_version >= 1:                          # recovery_dtbo (unused): size, offset, header_size
        struct.pack_into('<IQI', hdr, 1632, 0, 0, 1648 if a.header_version == 1 else 1660)
    if a.header_version >= 2:
        struct.pack_into('<IQ', hdr, 1648, sizes['dtb'], a.dtb_addr)

    out = open(a.output, 'wb')
    ps = a.pagesize
    out.write(hdr)
    out.write(b'\0' * (page(len(hdr), ps) - len(hdr)))
    for _, blob in parts:
        out.write(blob)
        out.write(b'\0' * (page(len(blob), ps) - len(blob)))
    if dtb:
        out.write(dtb)
        out.write(b'\0' * (page(len(dtb), ps) - len(dtb)))
    out.close()
    total = page(len(hdr), ps) + sum(page(n, ps) for n in
                                     [sizes['kernel'], sizes['ramdisk'],
                                      sizes.get('second', 0), sizes['dtb']])
    print(f'{a.output}: {total} bytes (page {ps}, header v{a.header_version})',
          file=sys.stderr)


if __name__ == '__main__':
    main()
