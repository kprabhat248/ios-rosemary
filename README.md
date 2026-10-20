# iOS on rosemary

Port of Apple's XNU + iOS userland to the **Xiaomi Redmi Note 10S**
(`rosemary`, MT6785 / Helio G95), forked from dipa-studio/ios-sweet — reusing
its shim, ADT builder and boot pipeline on different hardware.

```
shim/   ABL-stage boot shim: panel console, UFS storage probe (read-write,
        GPT walk, marker band in misc) and the iBoot-style loader that boots
        XNU from a SWEETXNU payload in the bootloader ramdisk.
tools/  ADT/bootimg/payload builders + QEMU test rig.
xnu/    xnu-8796 patches (SWEET machine config + per-board additions);
        kernel is built by .github/workflows/xnu.yml (macOS runners).
```

Board files: `shim/board/{sweet.h,rosemary.h}` (a build-time switch — both
boards share every .c).

## Hardware milestones (evidence in the research logs)

| M | What | Status |
|---|------|--------|
| 0 | Unlock, boot-the-shim plumbing, slot-a boot chain | done |
| 1 | Shim boots slot a through AVB; full diagnostics on the panel (console, heartbeat, big-hex) | done |
| 2 | UFS storage channel read-write: CT=1 host encoding, disk = LUN 2, GPT walk, WRITE(10) verified by readback, persisting marker band in misc's tail | done |
| 3 | Storage at scale: multi-block reads, partition checksum vs host | in progress (v26) |
| 4 | XNU kernel built for the ADT, iBoot hand-off, kernel console | blocked on CI artifact |
| 5 | iOS userland to the home screen, input, power | —

## Building the shim + flashing

```sh
make -C shim args # see shim/build.sh: MIN=0 BOARD=rosemary
python3 tools/mkbootv2.py ...   # gzip'd kernel + tiny ramdisk + DTB
avbtool.py add_hash_footer --partition_size 67108864 --partition_name boot
fastboot flash boot_a boot-a-vX-avb.img && fastboot flash misc misc-bcab-rearm-b.img
```

Slot `_b` keeps a working Android (InfinityX April) as rescue; every surgery
targets slot `_a` only, with a readback backup taken first.
