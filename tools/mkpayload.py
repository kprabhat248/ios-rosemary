#!/usr/bin/env python3
"""Pack an xnu kernel Mach-O + ADT into the payload the sweet shim boots.

  mkpayload.py KERNEL ADT OUT [--cmdline "..."] [--ramdisk IMAGE]

The kernel is linked as a PIE with LC_DYLD_CHAINED_FIXUPS. Nobody else
(no kmutil, no iBoot) resolves those for us, and xnu only rebases static
kernelcaches itself, so the chains are walked here and every pointer is
rewritten to its unslid target. The shim then only copies flat segments.

Payload layout (little endian, all offsets from payload start):
  0x000  char  magic[8] = "SWEETXNU"
  0x008  u32   version = 1, nsegs
  0x010  u64   virt_base      kernel VA that maps to phys_base
  0x018  u64   entry_va       LC_UNIXTHREAD pc
  0x020  u64   adt_off, adt_size
  0x030  u64   kernel_end_va  end of the highest segment (page aligned)
  0x038  u64   phys_base      kernel-managed RAM (same values as the ADT's dram-base/size)
  0x040  u64   mem_size
  0x048  char  cmdline[608]
  0x2a8  seg[nsegs] { u64 vmaddr, vmsize, file_off(in payload), file_size }

--ramdisk appends IMAGE as one more segment right after the kernel and moves
kernel_end past it, so the shim needs no changes: the image lands below the
ADT and boot_args, inside topOfKernelData (never handed to the VM), and the
ADT gets /chosen/memory-map "RAMDisk" = <phys, size> for IOFindBSDRoot to
turn into md0 (boot with rd=md0).
"""
import argparse, os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import adt  # noqa: E402

LC_SEGMENT_64, LC_UNIXTHREAD, LC_DYLD_CHAINED_FIXUPS = 0x19, 0x5, 0x80000034
PAGE = 0x4000
BOOT_LINE_LENGTH = 608
CMDLINE = 0x48
SEG_TABLE = CMDLINE + BOOT_LINE_LENGTH	# 0x2a8


def parse_macho(buf):
    magic, cputype, cpusub, ftype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<8I', buf, 0)
    assert magic == 0xfeedfacf, 'not a 64-bit Mach-O'
    segs, entry, fixups = [], None, None
    off = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', buf, off)
        if cmd == LC_SEGMENT_64:
            name = buf[off + 8:off + 24].split(b'\0')[0].decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<4Q', buf, off + 24)
            segs.append(dict(name=name, vmaddr=vmaddr, vmsize=vmsize, fileoff=fileoff, filesize=filesize))
        elif cmd == LC_UNIXTHREAD:
            flavor, count = struct.unpack_from('<II', buf, off + 8)
            # arm_thread_state64: x0..x28, fp, lr, sp, pc, cpsr
            entry, = struct.unpack_from('<Q', buf, off + 16 + 32 * 8)
        elif cmd == LC_DYLD_CHAINED_FIXUPS:
            fixups = struct.unpack_from('<II', buf, off + 8)	# dataoff, datasize
        off += size
    return dict(cputype=cputype, cpusub=cpusub & 0xff, segs=segs, entry=entry, fixups=fixups)


def apply_chained_fixups(buf, m):
    """Rewrite every chained rebase in buf (the whole file) to its plain target VA."""
    if not m['fixups']:
        return 0
    data_off, _ = m['fixups']
    _, starts_off, _, _, imports_count, _, _ = struct.unpack_from('<7I', buf, data_off)
    assert imports_count == 0, 'kernel has binds; only rebases are supported'
    image_base = m['segs'][0]['vmaddr']		# __TEXT, holds the mach header
    seg_count, = struct.unpack_from('<I', buf, data_off + starts_off)
    nfix = 0
    for i in range(seg_count):
        seg_info, = struct.unpack_from('<I', buf, data_off + starts_off + 4 + 4 * i)
        if not seg_info:
            continue
        base = data_off + starts_off + seg_info
        size, page_size, fmt, seg_offset, max_valid, page_count = struct.unpack_from('<IHHQIH', buf, base)
        starts = struct.unpack_from('<%dH' % page_count, buf, base + 22)
        seg = m['segs'][i]
        for p, start in enumerate(starts):
            if start == 0xffff:
                continue
            assert not start & 0x8000, 'DYLD_CHAINED_PTR_START_MULTI not supported'
            loc = seg['fileoff'] + p * page_size + start
            while True:
                raw, = struct.unpack_from('<Q', buf, loc)
                target, nxt, stride = decode(raw, fmt, image_base)
                struct.pack_into('<Q', buf, loc, target)
                nfix += 1
                if not nxt:
                    break
                loc += nxt * stride
    return nfix


def decode(raw, fmt, image_base):
    """Return (unslid target VA, next, stride) for one chained pointer."""
    if fmt in (2, 6):		# DYLD_CHAINED_PTR_64 / _64_OFFSET
        assert not raw >> 63, 'bind in kernel'
        target = raw & ((1 << 36) - 1)
        high8 = (raw >> 36) & 0xff
        nxt = (raw >> 51) & 0xfff
        if fmt == 6:
            target += image_base
        return target | (high8 << 56), nxt, 4
    if fmt == 8:		# DYLD_CHAINED_PTR_64_KERNEL_CACHE
        target = raw & ((1 << 30) - 1)
        nxt = (raw >> 51) & 0xfff
        return image_base + target, nxt, 4
    if fmt in (1, 7, 9, 12):	# arm64e variants (stock VMAPPLE kernel only; PAC is not re-signed)
        auth = raw >> 63
        nxt = (raw >> 51) & 0x7ff
        stride = 4 if fmt in (7, 12) else 8
        if auth:
            target = raw & 0xffffffff
        else:
            target = raw & ((1 << 43) - 1)
            target |= ((raw >> 43) & 0xff) << 56
        if fmt in (7, 9, 12) or auth:
            target += image_base
        return target, nxt, stride
    raise ValueError(f'unsupported chained pointer format {fmt}')


def add_ramdisk_to_adt(adt_blob, phys, size):
    """Return the ADT with /chosen/memory-map RAMDisk = <phys, size> (two uintptr_t)."""
    root, _ = adt.parse(adt_blob)
    chosen = next(c for c in root.children if c.name == 'chosen')
    mmap = next(c for c in chosen.children if c.name == 'memory-map')
    assert mmap.prop('RAMDisk') is None, 'ADT already has a RAMDisk'
    mmap.props.append(('RAMDisk', 0, struct.pack('<2Q', phys, size)))
    return adt.serialize(root)


def adt_dram(adt_blob):
    """Kernel-managed RAM <base, size> from the ADT's /chosen dram-base/dram-size."""
    root, _ = adt.parse(adt_blob)
    chosen = next(c for c in root.children if c.name == 'chosen')
    return (struct.unpack('<Q', chosen.prop('dram-base'))[0],
            struct.unpack('<Q', chosen.prop('dram-size'))[0])


def beacon_patch(buf, m, dash_pa):
    """Rewrite __start's `b _start_first_cpu` into a beacon: paint a 32 px
    white dash at physical dash_pa into the framebuffer, then re-encode the
    same branch. Runs before xnu swaps VBAR, with the MMU and caches off
    (the loader's convention), so PA stores land in DRAM directly and the
    dash is visible on the phone screen the moment the kernel's first
    instructions execute. Only x8/x10 are touched (caller-saved; the loader
    passes live x0 and LR only). Verified against LLVM as of v30."""
    entry = m['entry']
    seg = next(s for s in m['segs'] if s['vmaddr'] <= entry < s['vmaddr'] + s['filesize'])
    off = seg['fileoff'] + (entry - seg['vmaddr'])
    first, = struct.unpack_from('<I', buf, off)
    assert 0x14000000 <= first < 0x16000000, '__start is not a b'
    target = entry + (first & 0x3FFFFFF) * 4
    stub = [0x9280000A,		# movn  x10, #0
            0x529F0008,		# movz  w8,  #0xF800
            0x72AF7CA8,		# movk  w8,  #0x7BE5, lsl #16   -- baked; see below
            ] + [0xF800850A] * 16	# str x10, [x8], #8
    # Re-encode the movk pair for a caller-supplied dash_pa (bits 47..16).
    lo = dash_pa & 0xFFFF
    hi = (dash_pa >> 16) & 0xFFFF
    stub[1] = 0x52800008 | (lo << 5)
    stub[2] = 0x72A00008 | (hi << 5)
    # Tail branch to the original target from the stub's end.
    here = entry + len(stub) * 4
    stub.append(0x14000000 | ((target - here) >> 2 & 0x3FFFFFF))
    nop, = struct.unpack_from('<I', buf, off + 4 * (len(stub) + 1))
    assert nop == 0xD503201F, f'__start padding is not nop cave (at +{len(stub)+1})'
    for i, word in enumerate(stub):
        struct.pack_into('<I', buf, off + 4 * i, word)
    return dict(entry=hex(entry), target=hex(target), dash_pa=hex(dash_pa),
                words=len(stub), fileoff=hex(off))


def paint_patch(buf, m, fb, stride):
    """v37: retarget the compiled-in QEMU-fb paint in _start_first_cpu's head
    to the phone framebuffer. The bake writes a 32x64 white block at
    x0 = 0x9c9c1800, row stride 4320 (movk pair + mov x4) and would be invisible
    on rosemary. Rewrites the three constants so the same paint lands on the
    phone fb (top-left corner visible the moment start.s runs past the head).
    Sites are inside the same `b _start_first_cpu` target the beacon computes;
    each original word is asserted before rewriting."""
    entry = m['entry']
    seg = next(s for s in m['segs'] if s['vmaddr'] <= entry < s['vmaddr'] + s['filesize'])
    off = seg['fileoff'] + (entry - seg['vmaddr'])
    first, = struct.unpack_from('<I', buf, off)
    assert 0x14000000 <= first < 0x16000000, '__start is not a b'
    sfc = entry + (first & 0x3FFFFFF) * 4
    off_sfc = seg['fileoff'] + (sfc - seg['vmaddr'])
    want = {0x18: 0xF2B39380,		# movk x0, #0x9c9c, lsl #16
            0x1c: 0xF2830000,		# movk x0, #0x1800, lsl #0
            0x28: 0xD2821C04}		# mov  x4, #0x10e0
    new = {0x18: 0xF2A00000 | (((fb >> 16) & 0xFFFF) << 5),
           0x1c: 0xF2800000 | ((fb & 0xFFFF) << 5),
           0x28: 0xD2800000 | (stride << 5) | 4}
    for k, w in want.items():
        got, = struct.unpack_from('<I', buf, off_sfc + k)
        assert got == w, f'v37 paint site sfc+{k:#x} mismatch: {got:#010x} != {w:#010x}'
    for k, w in new.items():
        struct.pack_into('<I', buf, off_sfc + k, w)

    # 2) Bootstrap page table L2 entries:
    fb_block = fb & ~0x01FFFFFF
    # Rosemary framebuffer 0x7bd20000 straddles TWO 32-MB L2 blocks:
    # Block 61 (0x7a000000): covers rows 0..690
    # Block 62 (0x7c000000): covers rows 691..2400 (including bottom green progress bar at y=2368)
    # Map both blocks directly into L2 table at x25 + 0x8000.
    w_check, = struct.unpack_from('<I', buf, off_sfc + 0x24c)
    if w_check == 0xF2E0000A: # movk x10, #0, lsl #48
        l2_two_blocks = [
            0xd2af400a,  # mov  x10, #0x7a000000
            0xd280c0ab,  # mov  x11, #0x605
            0xf2af400b,  # movk x11, #0x7a00, lsl #16
            0xf2e00c0b,  # movk x11, #0x60, lsl #48
            0xd280c0ac,  # mov  x12, #0x605
            0xf2af800c,  # movk x12, #0x7c00, lsl #16
            0xf2e00c0c,  # movk x12, #0x60, lsl #48
            0x9140232d,  # add  x13, x25, #0x8, lsl #12 (x25 + 0x8000)
            0x9107a1ad,  # add  x13, x13, #0x1e8 (index 61 * 8)
            0xa90031ab,  # stp  x11, x12, [x13] (stores both entries 61 and 62!)
            0xd5033b9f,  # dsb  ish
            0xd503201f,  # nop
            0xd503201f,  # nop
            0xd503201f,  # nop
        ]
        for i, w in enumerate(l2_two_blocks):
            struct.pack_into('<I', buf, off_sfc + 0x24c + i * 4, w)

    # 3) _early_fb pointer in __DATA
    for s in m['segs']:
        if s['name'] == '__DATA':
            early_fb_va = 0xfffffe0007b616d8
            if s['vmaddr'] <= early_fb_va < s['vmaddr'] + s['filesize']:
                early_fb_off = s['fileoff'] + (early_fb_va - s['vmaddr'])
                cur_val, = struct.unpack_from('<Q', buf, early_fb_off)
                if cur_val == 0x9c000000:
                    struct.pack_into('<Q', buf, early_fb_off, fb)

    # 4) sweet_early_map_final in __TEXT_EXEC
    # Rosemary framebuffer 0x7bd20000 straddles TWO 32-MB L2 blocks:
    # Block 61 (0x7a000000): covers rows 0..690
    # Block 62 (0x7c000000): covers rows 691..2400 (including bottom green progress bar at y=2368)
    # Map both blocks directly into TTBR1 L2 table:
    # [x0, #0x8]: Block 61 (SWEET_EARLY_FB_VA = 0xfffffe0002000000)
    # [x0, #0x10]: Block 62 (0xfffffe0004000000)
    for s in m['segs']:
        if s['name'] == '__TEXT_EXEC':
            map_final_va = 0xfffffe0007483c90
            if s['vmaddr'] <= map_final_va < s['vmaddr'] + s['filesize']:
                map_final_off = s['fileoff'] + (map_final_va - s['vmaddr'])
                w_check, = struct.unpack_from('<I', buf, map_final_off + 8)  # 0xfffffe0007483c98: mov x8, #0x605
                if w_check == 0xd280c0a8:
                    b1_imm = (fb_block >> 16) & 0xffff
                    b2_imm = ((fb_block + 0x02000000) >> 16) & 0xffff
                    map_final_two_blocks = [
                        0xd280c0a8,  # mov  x8, #0x605
                        0xf2a00008 | (b1_imm << 5),  # movk x8, #0x7a00, lsl #16
                        0xf2e00c08,  # movk x8, #0x60, lsl #48
                        0xaa0803e9,  # mov  x9, x8
                        0xf2a00009 | (b2_imm << 5),  # movk x9, #0x7c00, lsl #16
                        0xa900a408,  # stp  x8, x9, [x0, #0x8]
                        0xd5033a9f,  # dsb  ishst
                    ]
                    for i, w in enumerate(map_final_two_blocks):
                        struct.pack_into('<I', buf, map_final_off + i * 4, w)

    # 5) sweet_early_relocate argument at arm_vm_init: 0xfffffe0007483dd8
    for s in m['segs']:
        if s['name'] == '__TEXT_EXEC':
            reloc_arg_va = 0xfffffe0007483dd8
            if s['vmaddr'] <= reloc_arg_va < s['vmaddr'] + s['filesize']:
                reloc_arg_off = s['fileoff'] + (reloc_arg_va - s['vmaddr'])
                w_reloc, = struct.unpack_from('<I', buf, reloc_arg_off)
                if w_reloc == 0xF2A04000:
                    imm16 = (0x02000000 + (fb & 0x01FFFFFF)) >> 16
                    struct.pack_into('<I', buf, reloc_arg_off, 0xF2A00000 | ((imm16 & 0xFFFF) << 5))

    # 6) sweet_early console stride retargeting (4320 -> 4352, stride_pixels = 1088)
    stride_pixels = stride // 4
    if stride_pixels != 1080:
        row32 = stride_pixels * 32
        step2 = stride_pixels * 2
        stride_sites = [
            (0xfffffe0007484d24, 0x5290e00b, 0x5280000b | ((row32 & 0xffff) << 5)),
            (0xfffffe0007484d4c, 0x1110e14a, 0x1100000a | ((stride_pixels & 0xfff) << 10) | (10 << 5)),
            (0xfffffe0007484ddc, 0x5280870b, 0x5280000b | ((stride_pixels & 0xffff) << 5)),
            (0xfffffe0007484de0, 0x5290e00d, 0x5280000d | ((row32 & 0xffff) << 5)),
            (0xfffffe0007484e14, 0x1110e14a, 0x1100000a | ((stride_pixels & 0xfff) << 10) | (10 << 5)),
            (0xfffffe0007484e40, 0x5280870d, 0x5280000d | ((stride_pixels & 0xffff) << 5)),
            (0xfffffe0007484ef0, 0x1110e18e, 0x1100000e | ((stride_pixels & 0xfff) << 10) | (12 << 5)),
            (0xfffffe0007484f9c, 0x1121c18c, 0x1100000c | ((step2 & 0xfff) << 10) | (12 << 5)),
            (0xfffffe0007485028, 0x9110e1ad, 0x9100000d | ((stride_pixels & 0xfff) << 10) | (13 << 5)),
            (0xfffffe0007485148, 0x5290e00c, 0x5280000c | ((row32 & 0xffff) << 5)),
            (0xfffffe0007485170, 0x1110e18c, 0x1100000c | ((stride_pixels & 0xfff) << 10) | (12 << 5)),
            (0xfffffe00074851b8, 0x5280870a, 0x5280000a | ((stride_pixels & 0xffff) << 5)),
            (0xfffffe00074851bc, 0x5290e00c, 0x5280000c | ((row32 & 0xffff) << 5)),
            (0xfffffe00074851e4, 0x1110e129, 0x11000009 | ((stride_pixels & 0xfff) << 10) | (9 << 5)),
            (0xfffffe0007485344, 0x5290e00c, 0x5280000c | ((row32 & 0xffff) << 5)),
        ]
        for s in m['segs']:
            if s['name'] == '__TEXT_EXEC':
                for va, want_w, new_w in stride_sites:
                    if s['vmaddr'] <= va < s['vmaddr'] + s['filesize']:
                        off = s['fileoff'] + (va - s['vmaddr'])
                        w, = struct.unpack_from('<I', buf, off)
                        if w == want_w:
                            struct.pack_into('<I', buf, off, new_w)

    # 6b) Rosemary UFS LUN 2 patch (sweet_ufs root on LUN 2 instead of LUN 0)
    for s in m['segs']:
        if s['name'] == '__TEXT_EXEC':
            for va, want_w, new_w in [
                (0xfffffe00074e7104, 0xd503201f, 0x52800056),  # nop -> mov w22, #2
                (0xfffffe00074e71ac, 0x390062bf, 0x390062b6),  # strb wzr, [x21, #0x18] -> strb w22, [x21, #0x18]
                # 6c) Console un-mute (prevent XNU from muting console output to display)
                (0xfffffe000745aec0, 0x34000068, 0x14000003),  # cbz w8 (sweet_console_muted) -> b +12 (never mute)
                (0xfffffe000745aed8, 0x350004e8, 0xd503201f),  # cbnz w8 (_disableConsoleOutput) in _cnputs -> nop
                (0xfffffe000745f99c, 0xb9075d09, 0xd503201f),  # str w9 (_disableConsoleOutput = 1) in _gc_enable -> nop
                (0xfffffe0007a7ae74, 0x35000588, 0xd503201f),  # cbnz w8 (_disable_kprintf_output) in _kprintf -> nop
                # 6d) Bypass 30-second waitForMatchingService timeout in IOFindBSDRoot
                (0xfffffe0007a40d84, 0xd2958001, 0xd2800001),  # mov x1, #0xac00 -> mov x1, #0 (0s timeout)
                (0xfffffe0007a40d88, 0xf2bf8461, 0xd503201f),  # movk x1, #0xfc23 -> nop
                (0xfffffe0007a40d8c, 0xf2c000c1, 0xd503201f),  # movk x1, #0x6 -> nop
                # 6e) Bypass dlil_init msleep thread wait loop (prevents single-CPU deadlock)
                (0xfffffe0007576284, 0x340002a8, 0x14000015),  # cbz w8 -> b 0xfffffe00075762d8
                # 6f) Bypass 30-second waitForService("IORTC") in IOKitInitializeTime
                (0xfffffe00079abf90, 0x94005459, 0xd503201f),  # bl waitForService -> nop
                # 6g) Bypass infinite wait in core_analytics_family_match
                (0xfffffe000797dd0c, 0x92800001, 0xd2800001),  # mov x1, #-1 -> mov x1, #0
                # 6h) Bypass skmem_sysctl_init write fault
                (0xfffffe0007652548, 0xa9bf7bfd, 0xd65f03c0),  # stp x29, x30, ... -> ret
                # 6i) Bypass cs_system_enforcement (trust cache & range code signing in shared region)
                (0xfffffe000777b3f4, 0xf0ffd508, 0x52800000),  # adrp x8, ... -> mov w0, #0
                (0xfffffe000777b3f8, 0xb9479108, 0xd65f03c0),  # ldr w8, ...  -> ret
                # 6j) Bypass shared_region uid != 0 check (dyld_shared_cache_arm64 owned by uid 99)
                (0xfffffe0007899738, 0x35004208, 0x1400000e),  # cbnz w8, err -> b 0xfffffe0007899770
                # 6k) Bypass csr_check in shared_region setup
                (0xfffffe0007899744, 0x34000160, 0x1400000b),  # cbz w0, ok   -> b 0xfffffe0007899770
                # 6l) Disable PEHaltRestart (prevent PSCI / SoC reset)
                (0xfffffe00079fbd7c, 0x52800001, 0xd65f03c0),  # mov w1, #0   -> ret
                # 6m) Disable reboot_kernel (prevent shutdown of userland / halt_all_cpus)
                (0xfffffe0007808044, 0xd10183ff, 0x52800000),  # sub sp, ...  -> mov w0, #0
                (0xfffffe0007808048, 0xa90167fa, 0xd65f03c0),  # stp x26, ... -> ret
                # 6n) Disable reboot syscall (prevent daemons/launchd from requesting reboot)
                (0xfffffe00078283d8, 0xd10103ff, 0x52800000),  # sub sp, ...  -> mov w0, #0
                (0xfffffe00078283dc, 0xa90157f6, 0xd65f03c0),  # stp x22, ... -> ret
                # 6o) Disable display fade-out in vsync (prevent screen from dimming to black)
                (0xfffffe0007a69218, 0x3955a288, 0x52800008),  # ldrb w8, ... -> mov w8, #0
                # 6p) Force fPowerOff = false in RequestPowerChange (never turn off panel)
                (0xfffffe0007a69bfc, 0x3915a117, 0x3915a11f),  # strb w23, ... -> strb wzr, ...
                # 6q) Disable Qualcomm sweet_touch_init call site (handled by unified rosemary_input)
                (0xfffffe00074e7688, 0x940006b8, 0xd503201f),  # bl _sweet_touch_init -> nop
            ]:
                if s['vmaddr'] <= va < s['vmaddr'] + s['filesize']:
                    off = s['fileoff'] + (va - s['vmaddr'])
                    w, = struct.unpack_from('<I', buf, off)
                    if w == want_w:
                        struct.pack_into('<I', buf, off, new_w)

    # 6r) Inject MediaTek rosemary_input driver at _sweet_keys_init (0xfffffe00074e8860)
    input_bin_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'rosemary_input.bin')
    if os.path.exists(input_bin_path):
        input_code = open(input_bin_path, 'rb').read()
        target_va = 0xfffffe00074e8860
        for s in m['segs']:
            if s['name'] == '__TEXT_EXEC':
                if s['vmaddr'] <= target_va < s['vmaddr'] + s['filesize']:
                    off = s['fileoff'] + (target_va - s['vmaddr'])
                    buf[off:off + len(input_code)] = input_code
                    print(f"Injected rosemary_input ({len(input_code)} bytes) at VA {hex(target_va)} / off {hex(off)}")

    # 7) Early boot thread / percpu / timebase NULL safety:
    # Before thread bootstrap (Stage 4), TPIDR_EL1 is NULL.
    # Any access to per-CPU data, CPU number, preemption level, or timebase
    # dereferences [NULL + offset] and causes a Data Abort (esr 0x96000006).
    # Patch these functions so they safely return 0/timer when TPIDR_EL1 is 0.
    tpidr_patches = [
        # _current_percpu_base: return 0 if TPIDR_EL1 == 0
        (0xfffffe0007480040, [
            0xd2800000,  # mov  x0, #0
            0xd538d088,  # mrs  x8, TPIDR_EL1
            0xb4000068,  # cbz  x8, +12 (to ret)
            0xf9411100,  # ldr  x0, [x8, #0x220]
            0xd65f03c0,  # ret
            0xd65f03c0,  # ret
        ]),
        # _cpu_number: return 0 if TPIDR_EL1 == 0 or CpuDatap == 0
        (0xfffffe0007480524, [
            0x52800000,  # mov   w0, #0
            0xd538d088,  # mrs   x8, TPIDR_EL1
            0xb4000088,  # cbz   x8, +16 (to ret)
            0xf9411508,  # ldr   x8, [x8, #0x228]
            0xb4000048,  # cbz   x8, +8 (to ret)
            0x79c00100,  # ldrsh w0, [x8]
            0xd65f03c0,  # ret
        ]),
        # _cpu_has_SIGPdebug_pending: return 0 if TPIDR_EL1 == 0
        (0xfffffe0007480020, [
            0x52800000,  # mov   w0, #0
            0xd538d088,  # mrs   x8, TPIDR_EL1
            0xb40000a8,  # cbz   x8, +20 (to ret)
            0xf9411508,  # ldr   x8, [x8, #0x228]
            0xb4000068,  # cbz   x8, +12 (to ret)
            0xb9404908,  # ldr   w8, [x8, #0x48]
            0x53041100,  # ubfx  w0, w8, #4, #1
            0xd65f03c0,  # ret
        ]),
        # _get_preemption_level: return 0 if TPIDR_EL1 == 0
        (0xfffffe0007486a40, [
            0xd538d080,  # mrs   x0, TPIDR_EL1
            0xb4000040,  # cbz   x0, +8 (to ret)
            0xb9423000,  # ldr   w0, [x0, #0x230]
            0xd65f03c0,  # ret
        ]),
        # _ml_get_timebase: direct CNTVCT_EL0 read
        (0xfffffe00074910ec, [
            0xd53be040,  # mrs   x0, CNTVCT_EL0
            0xd65f03c0,  # ret
        ]),
        # _ml_get_speculative_timebase: direct CNTVCT_EL0 read
        (0xfffffe000749114c, [
            0xd53be040,  # mrs   x0, CNTVCT_EL0
            0xd65f03c0,  # ret
        ]),
        # __disable_preemption: no-op if TPIDR_EL1 == 0
        (0xfffffe0007486998, [
            0xd538d088,  # mrs  x8, TPIDR_EL1
            0xb4000088,  # cbz  x8, +16 (to ret)
            0xb9423109,  # ldr  w9, [x8, #0x230]
            0x1100052a,  # add  w10, w9, #0x1
            0xb902310a,  # str  w10, [x8, #0x230]
            0xd65f03c0,  # ret
        ]),
        # __enable_preemption: no-op if TPIDR_EL1 == 0
        (0xfffffe00074869e0, [
            0xd538d088,  # mrs  x8, TPIDR_EL1
            0xb40000a8,  # cbz  x8, +20 (to ret)
            0xb9423109,  # ldr  w9, [x8, #0x230]
            0x34000069,  # cbz  w9, +12 (to ret)
            0x51000529,  # sub  w9, w9, #0x1
            0xb9023109,  # str  w9, [x8, #0x230]
            0xd65f03c0,  # ret
        ]),
    ]
    for s in m['segs']:
        if s['name'] == '__TEXT_EXEC':
            # Disable iotrace
            for va in [0xfffffe00074864b4, 0xfffffe0007345c50]:
                if s['vmaddr'] <= va < s['vmaddr'] + s['filesize']:
                    off = s['fileoff'] + (va - s['vmaddr'])
                    w, = struct.unpack_from('<I', buf, off)
                    if w == 0xa9ba6ffc:
                        struct.pack_into('<I', buf, off, 0xd65f03c0)  # ret
            # Apply TPIDR_EL1 safety patches
            for va, words in tpidr_patches:
                if s['vmaddr'] <= va < s['vmaddr'] + s['filesize']:
                    off = s['fileoff'] + (va - s['vmaddr'])
                    for i, w in enumerate(words):
                        struct.pack_into('<I', buf, off + i * 4, w)

    return dict(entry=hex(entry), target=hex(sfc), fileoff=hex(off_sfc),
                fb=hex(fb), stride=stride)


def traparm_patch(buf, m):
    """v38: keep the shim's trap handler alive through the real jump.
    _start_first_cpu's first post-paint block installs the kernel's own
    VBAR_EL1 (sfc+0x58, msr VBAR_EL1,x0). From that instant every later
    fault goes to the kernel's (still-unmapped, MMU-off) vector table and
    wedges silently — which is exactly the v30-v37 death shape. Replacing
    the msr with `movz x9,#0x42` (no restore) leaves the shim's VBAR armed
    for the MMU-off path.
    NOTE: sfc+0x33C (msr vbar_el1,x0 before MMU enable) is left intact so
    that before the MMU turns on, VBAR_EL1 is switched to the kernel's
    valid virtual vector table."""
    entry = m['entry']
    seg = next(s for s in m['segs'] if s['vmaddr'] <= entry < s['vmaddr'] + s['filesize'])
    off = seg['fileoff'] + (entry - seg['vmaddr'])
    first, = struct.unpack_from('<I', buf, off)
    assert 0x14000000 <= first < 0x16000000, '__start is not a b'
    sfc = entry + (first & 0x3FFFFFF) * 4
    off_site = seg['fileoff'] + (sfc - seg['vmaddr']) + 0x58
    want, = struct.unpack_from('<I', buf, off_site)
    assert want == 0xD518C000, f'v38 traparm site mismatch: {want:#010x} != 0xD518C000 (msr VBAR_EL1,x0)'
    struct.pack_into('<I', buf, off_site, 0xD2800849)		# movz x9, #0x42
    return dict(entry=hex(entry), sfc=hex(sfc), fileoff=hex(off_site),
                was='msr VBAR_EL1,x0', now='movz x9,#0x42')


def zero_band_patch(buf, m):
    """v39: bisect the post-paint hang. After the SP setup, _start_first_cpu
    zeroes an 8192-byte bootzone built from `adrp x25, ...` (sfc+0x68) with
    `mov x1,x25; mov x0,#0; str x0,[x1],#8` x1024. v38 proved the wall is a
    pure hang, so the only witness is a visible side effect: point x25 at
    the phone fb (0x7BD20000) and the same stores draw an 8-row BAND across
    the fb top — it appears iff the kernel reaches this loop. One word,
    assert-then-rewrite; x25's later bootzone uses all land on the fb too
    (harmless for a diag build)."""
def zero_band_patch(buf, m):
    """v41: fully non-corruptive zero-band witness. The zero loop consumes
    x25 only through `mov x1,x25` (sfc+0xBC, 0xAA1903E1); x25 stays the real
    bootzone — the page-table builder that follows (mov x1,x25 again at
    sfc+0x128 and every petal store) keeps its original base. So patch the
    loop's own x1 to the phone fb: same stores land in the fb, drawing a
    ~2-row blue/red band across fb row 0 — the loop provably runs — while
    EVERYTHING after runs intact (the kernel may simply boot). The store
    value comes from v40: mov x0,#0 -> movz x0,#0xFFFF,lsl #16 at sfc+0xB8
    so the band is visible on the black console."""
    entry = m['entry']
    seg = next(s for s in m['segs'] if s['vmaddr'] <= entry < s['vmaddr'] + s['filesize'])
    off = seg['fileoff'] + (entry - seg['vmaddr'])
    first, = struct.unpack_from('<I', buf, off)
    assert 0x14000000 <= first < 0x16000000, '__start is not a b'
    sfc = entry + (first & 0x3FFFFFF) * 4
    off_x1 = seg['fileoff'] + (sfc - seg['vmaddr']) + 0xBC
    want, = struct.unpack_from('<I', buf, off_x1)
    assert want == 0xAA1903E1, f'v41 band-x1 site mismatch: {want:#010x} != 0xAA1903E1 (mov x1,x25)'
    struct.pack_into('<I', buf, off_x1, 0xD2AF7A41)		# movz x1, #0x7BD2, lsl #16
    # v40 color (kept): x0 = the loop's store value, sfc+0xB8.
    off_v0 = seg['fileoff'] + (sfc - seg['vmaddr']) + 0xB8
    want0, = struct.unpack_from('<I', buf, off_v0)
    assert want0 == 0xD2800000, f'v40 color site mismatch: {want0:#010x} != 0xD2800000 (mov x0,#0)'
    struct.pack_into('<I', buf, off_v0, 0xD2BFFFE0)		# movz x0, #0xFFFF, lsl #16
    return dict(entry=hex(entry), sfc=hex(sfc), x1fileoff=hex(off_x1),
                x1was='mov x1,x25', x1now='movz x1,#0x7BD2,lsl#16',
                v0fileoff=hex(off_v0), v0was='mov x0,#0', v0now='movz x0,#0xFFFF,lsl#16')



def commonpaint_patch(buf, m):
    """Instrument common_start (TCR/TTBR/MAIR/tlbi/ic/sctlr) with beacons.
    Each site is replaced with b cave_i; the cave stub runs the original
    instruction, writes a distinct value (1..N) to the beacon PA 0x7BE5F800,
    then branches back. The shim's RDBK row reports the last value written =
    the last site reached before the wall. Sites are single instructions in
    the (traparm-patched) kernel; this runs after traparm_patch so site2's
    original is movz x9,#0x42."""
    entry = m['entry']
    seg = next(s for s in m['segs'] if s['vmaddr'] <= entry < s['vmaddr'] + s['filesize'])
    first, = struct.unpack_from('<I', buf, seg['fileoff'] + (entry - seg['vmaddr']))
    assert 0x14000000 <= first < 0x16000000, '__start is not a b'
    sfc = entry + (first & 0x3FFFFFF) * 4
    sites_va = [0xfffffe000748d380, 0xfffffe000748d38c, 0xfffffe000748d39c,
                0xfffffe000748d3e4, 0xfffffe000748d3e8, 0xfffffe000748d3ec,
                0xfffffe000748d3f4, 0xfffffe000748d3f8, 0xfffffe000748d3fc,
                0xfffffe000748d400, 0xfffffe000748d428, 0xfffffe000748d43c]
    originals = [0xD5182041, 0x9400110C, 0xD5182020, 0xD518A200, 0xD5033FDF,
                 0xD508871F, 0xD508871F, 0xD508751F, 0xD5033F9F, 0xD5033FDF,
                 0xD2800849, 0xD5181000]
    assert len(sites_va) == len(originals)
    cave_vm = 0xfffffe0007487584
    execseg = next(s for s in m['segs'] if s['vmaddr'] <= cave_vm < s['vmaddr'] + s['vmsize'])
    cave_off = execseg['fileoff'] + (cave_vm - execseg['vmaddr'])
    BPA_LO, BPA_HI = 0xF800, 0x7BE5
    n = len(sites_va)
    for i in range(n * 7):
        w, = struct.unpack_from('<I', buf, cave_off + i * 4)
        assert w == 0xD503201F, 'cave word %d not nop: %#x' % (i, w)
    for idx, (va, orig) in enumerate(zip(sites_va, originals)):
        site_off = seg['fileoff'] + (va - seg['vmaddr'])
        got, = struct.unpack_from('<I', buf, site_off)
        assert got == orig, 'site %d (%#x) expected %#x got %#x' % (idx, va, orig, got)
        val = idx + 1
        stub_off = cave_off + idx * 7 * 4
        words = [orig,
                 0x52800001 | (BPA_LO << 5),
                 0x72A00001 | (BPA_HI << 5),
                 0x52800000 | ((val & 0xFFFF) << 5),
                 0x72A00000 | (((val >> 16) & 0xFFFF) << 5),
                 0xF9000020,
                 ]
        back = va + 4
        here = cave_vm + (idx * 7 + 6) * 4
        words.append(0x14000000 | (((back - (here + 4)) >> 2) & 0x3FFFFFF))
        for i, w in enumerate(words):
            struct.pack_into('<I', buf, stub_off + i * 4, w)
        cave_stub_vm = cave_vm + idx * 7 * 4
        branch = 0x14000000 | (((cave_stub_vm - (va + 4)) >> 2) & 0x3FFFFFF)
        struct.pack_into('<I', buf, site_off, branch)
    return dict(sites=[hex(v) for v in sites_va], values=list(range(1, n + 1)),
                cave=hex(cave_vm), n=n)

def build(kernel_path, adt_path, cmdline, ramdisk_path=None, beacon=None, paint=None, traparm=False, zeroband=False, commonpaint=False):
    buf = bytearray(open(kernel_path, 'rb').read())
    m = parse_macho(buf)
    nfix = apply_chained_fixups(buf, m)
    binfo = None
    pinfo = None
    tinfo = None
    zinfo = None
    cinfo = None
    if paint is not None:
        pinfo = paint_patch(buf, m, paint[0], paint[1])
    if traparm:
        tinfo = traparm_patch(buf, m)
    if zeroband:
        zinfo = zero_band_patch(buf, m)
    if commonpaint:
        cinfo = commonpaint_patch(buf, m)
    if beacon is not None:
        binfo = beacon_patch(buf, m, beacon)
    segs = [s for s in m['segs'] if s['vmsize']]
    text = m['segs'][0]
    assert text['name'] == '__TEXT' and text['fileoff'] == 0
    # virt_base: 32MB (16K-granule L2 block) below the mach header, so start.s's
    # block mapping that starts at the header's block begins exactly at phys_base.
    virt_base = text['vmaddr'] & ~(0x2000000 - 1)
    kernel_end = max(s['vmaddr'] + s['vmsize'] for s in segs)
    kernel_end = (kernel_end + PAGE - 1) & ~(PAGE - 1)

    adt_blob = open(adt_path, 'rb').read()
    # The ADT decides where the kernel's RAM is (mkadt.py --highmem).
    PHYS_BASE, MEM_SIZE = adt_dram(adt_blob)
    pieces = [(s['vmaddr'], s['vmsize'], buf[s['fileoff']:s['fileoff'] + s['filesize']]) for s in segs]
    ramdisk = None
    if ramdisk_path:
        image = open(ramdisk_path, 'rb').read()
        rd_size = (len(image) + PAGE - 1) & ~(PAGE - 1)
        rd_va = kernel_end
        kernel_end = rd_va + rd_size
        rd_pa = rd_va - virt_base + PHYS_BASE
        pieces.append((rd_va, rd_size, image))
        adt_blob = add_ramdisk_to_adt(adt_blob, rd_pa, rd_size)
        ramdisk = (hex(rd_pa), hex(rd_size))

    hdr_size = SEG_TABLE + 32 * len(pieces)
    out = bytearray(hdr_size)
    seg_table = []
    for vmaddr, vmsize, data in pieces:
        off = len(out)
        out += data
        out += b'\0' * (-len(out) & 0xf)
        seg_table.append((vmaddr, vmsize, off, len(data)))
    adt_off = len(out)
    out += adt_blob
    out += b'\0' * (-len(out) & 0xf)

    struct.pack_into('<8sII', out, 0, b'SWEETXNU', 1, len(pieces))
    struct.pack_into('<7Q', out, 0x10, virt_base, m['entry'], adt_off, len(adt_blob), kernel_end,
                     PHYS_BASE, MEM_SIZE)
    cl = cmdline.encode()[:BOOT_LINE_LENGTH - 1]
    out[CMDLINE:CMDLINE + len(cl)] = cl
    for i, t in enumerate(seg_table):
        struct.pack_into('<4Q', out, SEG_TABLE + 32 * i, *t)
    info = dict(cputype=hex(m['cputype']), cpusub=m['cpusub'], fixups=nfix, virt_base=hex(virt_base),
                entry=hex(m['entry']), kernel_end=hex(kernel_end), ramdisk=ramdisk, size=len(out),
                beacon=binfo, paint=pinfo, traparm=tinfo, zeroband=zinfo,
                segs=[(s['name'], hex(s['vmaddr']), hex(s['vmsize'])) for s in segs])
    return bytes(out), info


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('kernel'); ap.add_argument('adt'); ap.add_argument('out')
    ap.add_argument('--cmdline', default='debug=0xc serial=3 cpus=1 keepsyms=1')
    ap.add_argument('--ramdisk', help='root image for md0 (boot with rd=md0)')
    ap.add_argument('--beacon', type=lambda x: int(x, 0), default=None,
                    help='paint a white dash at this framebuffer physical address '
                         "from xnu's first instructions (the rosemary v30 probe)")
    ap.add_argument('--paint', type=lambda x: int(x, 0), default=None, metavar='FB',
                    help="v37: retarget _start_first_cpu's compiled-in QEMU-fb paint "
                         'to framebuffer FB (use with --paint-stride)')
    ap.add_argument('--paint-stride', type=lambda x: int(x, 0), default=4352,
                    help='row stride in bytes for --paint (rosemary: 4352)')
    ap.add_argument('--traparm', action='store_true',
                    help='v38: replace _start_first_cpu\'s msr VBAR_EL1 with movz x9,#0x42 '
                         'so the shim trap stays armed through the real jump')
    ap.add_argument('--zeroband', action='store_true',
                    help='v39: point the 8-KB bootzone zeroing loop at the phone fb '
                         '(8-row black band = kernel reached the loop)')
    ap.add_argument('--commonpaint', action='store_true',
                    help='v54: beacon common_start sites (TCR/TTBR/MAIR/tlbi/ic/sctlr) '
                         'to 0x7BE5F800')
    a = ap.parse_args()
    paint = (a.paint, a.paint_stride) if a.paint is not None else None
    blob, info = build(a.kernel, a.adt, a.cmdline, a.ramdisk, a.beacon, paint, a.traparm, a.zeroband, a.commonpaint)
    open(a.out, 'wb').write(blob)
    for k, v in info.items():
        if k != 'segs':
            print(f'{k}: {v}')
    if info.get('beacon'):
        print('beacon:', info['beacon'])
    for s in info['segs']:
        print('  ', *s)
