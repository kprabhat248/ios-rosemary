"""Per-board ADT configuration for mkadt.py (docs/02-ARCHITECTURE §3).

One table, two boards. Every MMIO address, geometry and frequency comes from
the board's live FDT: sweet's (upstream) and the rosemary M0 recon
(research/M0-CONFIRMED.md). Node names and the XNU match keys that live
outside this table — 'sweet-fbcon', 'sweet-ufs', arm-io's 'sweet-io',
disp0's 'sweet,display' — deliberately stay identical on both boards: the
xnu patches match them by string (0003/0016/0018/0028/0046/0058) and only
the root compatible is slated to switch, via the BOARD_COMPAT define of
docs/02, together with the patch that consumes it.
"""

BOARDS = {
    'sweet': dict(
        # root compatible[2:]; [0]/[1] (D22AP/iPhone10,3) and AppleARM are
        # identity, not board.
        compat=('xiaomi,sweet', 'qcom,sm7150'),
        gicd=0x17a00000, gicd_size=0x10000,
        gicr=0x17a60000, gicr_size=0x100000,
        fb=0x9c000000, fb_size=0x1700000,
        fb_w=1080, fb_h=2400, fb_stride=1080 * 4,
        ufs=0x01d84000, ufs_size=0x3000, ufs_compat='qcom,ufshc',
        timebase=19200000, vtimer_intid=19,
        # Kernel-managed RAM: above every Qualcomm XPU carve-out (NOTES.md).
        # --highmem: the whole upper DDR bank (live FDT memory node
        # <0x80000000 2G>, <0x1_00000000 0xfcc00000>).
        phys_base=0xb0000000, mem_size=0x4d000000,
        high_phys_base=0x100000000, high_mem_size=0xfcc00000,
        # CPU map: 0-5 Cortex-A55 @1.8GHz, 6-7 Cortex-A76 @2.3GHz (A76s last)
        a76_cores=(6, 7), clock_a55=1804800000, clock_a76=2304000000,
        mem_freq=1866000000, bus_freq=100000000,
        ecid=0x5357454554000001,   # 'SWEET' + 1, synthetic
        firmware='sweet-shim',
    ),
    'rosemary': dict(
        # Redmi Note 10S (secret), MT6785 Helio G95 — single 6G bank
        # 0x40000000..0x1C0000000, all carve-outs in the low 2G, so the
        # kernel runs in the high half with nothing under it (docs/02 §4).
        compat=('xiaomi,rosemary', 'mtk,mt6785', 'xiaomi,sweet'),
        # 'xiaomi,sweet' above is not board truth; it is the xnu match key.
        # The platform expert (0016) claims the root by IONameMatch
        # 'xiaomi,sweet' and the kernel's driver catalog cannot carry a
        # second entry for the same IOClass: every attempt (duplicate row,
        # array-shaped IONameMatch) boots to a silent hang right after
        # "ATM subsystem is initialized" on every tree, sweet included
        # (QEMU A/B, research/log.md 2026-10-21). The key is appended last
        # so readers see rosemary as the most specific name.
        gicd=0x0c000000, gicd_size=0x40000,
        gicr=0x0c040000, gicr_size=0x200000,
        fb=0x7bd20000, fb_size=0x17e8000,
        fb_w=1080, fb_h=2400, fb_stride=4352,  # mtkfb x_virt=1088 * 4 (M0, scanout FB)
        ufs=0x11270000, ufs_size=0x2300, ufs_compat='mediatek,mt8183-ufshci',
        timebase=13000000, vtimer_intid=27,   # 13MHz MTK timer, DT <GIC_PPI 11>
        phys_base=0x100000000, mem_size=0xc0000000,
        high_phys_base=0x100000000, high_mem_size=0xc0000000,
        # CPU map: 0-1 Cortex-A76 @2.05GHz FIRST, 2-7 Cortex-A55 @2.0GHz —
        # opposite order from sweet; MPIDR is Aff1 (core << 8) on both.
        a76_cores=(0, 1), clock_a55=2000000000, clock_a76=2050000000,
        mem_freq=2133000000, bus_freq=100000000,
        ecid=0x524f53454d000001,   # 'ROSEM' + 1, synthetic (forensics)
        firmware='rosemary-shim',
    ),
}
