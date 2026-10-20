#!/bin/bash
# Build the shim and wrap it in an Android boot.img v2 for the selected board.
#
#   BOARD=sweet|rosemary [DTB=<path>] [./build.sh [payload.bin]]
#
# sweet:  original recipe (base 0, pagesize 4096, console=null) — unchanged.
# rosemary: MT6785 LK recipe (base 0x40078000, pagesize 2048, bootopt
#           cmdline, dtb = the device's own boot.img dtb by default).
# $1 = XNU payload (tools/mkpayload.py) if given, else an empty newc cpio.
#
# Toolchain: aarch64-linux-gnu-gcc when present (upstream/CI), otherwise the
# Xcode clang driving Homebrew lld + llvm utilities (macOS) — same flags.
set -euo pipefail
cd "$(dirname "$0")"

BOARD="${BOARD:-sweet}"
PAYLOAD="${1:-}"
case "$BOARD" in
  sweet|rosemary) ;;
  *) echo "error: BOARD must be sweet or rosemary (got '$BOARD')" >&2; exit 1 ;;
esac
OUT="out/$BOARD"
mkdir -p out "$OUT"

DEFINES=""
[ "$BOARD" = rosemary ] && DEFINES="-DBOARD_ROSEMARY"
[ "${MIN:-0}" = 1 ] && DEFINES="$DEFINES -DSHIM_MIN"

# --- toolchain discovery -------------------------------------------------
find_tool() {
	if command -v "$1" >/dev/null 2>&1; then command -v "$1"; return 0; fi
	for p in "$(brew --prefix llvm 2>/dev/null)" /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin; do
		[ -x "$p/$1" ] && { echo "$p/$1"; return 0; }
	done
	echo "error: $1 not found (install llvm or binutils-aarch64-linux-gnu)" >&2
	exit 1
}

LLVMCC=""
NO_LOOKUP=""
if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
	CC=aarch64-linux-gnu-gcc
	LINK=aarch64-linux-gnu-gcc
	NM=aarch64-linux-gnu-nm
	OBJCOPY=aarch64-linux-gnu-objcopy
	READELF=aarch64-linux-gnu-readelf
	NO_WARN_RWX="-Wl,--no-warn-rwx-segments"	# GNU ld only (lld has no such warning)
else
	LLVMCC="$(xcrun --find clang)"
	CC="$LLVMCC -target aarch64-none-elf"
	LINK="$LLVMCC -target aarch64-none-elf -fuse-ld=lld"
	NM="$(find_tool llvm-nm)"
	OBJCOPY="$(find_tool llvm-objcopy)"
	READELF="$(find_tool llvm-readobj)"
	NO_WARN_RWX=""
	# Clang's SimplifyCFG turns switches/if-chains over string constants
	# into .rodata pointer tables (ABS64) — link-time VAs that break an
	# image linked at 0 and loaded anywhere. The ABS64 check below is the
	# hard gate; this flag removes the main source of them. (gcc, the
	# other toolchain, does not accept -mllvm and does not form them.)
	NO_LOOKUP="-mllvm -switch-to-lookup=false"
fi

CFLAGS="-O2 -ffreestanding -nostdlib -fno-pic -mgeneral-regs-only -mstrict-align -fno-stack-protector -Wall -Wextra $DEFINES"

SRCS="start.S shim.c console.c mmu.c fdt.c loader.c ufs.c uart.c cache.c"
for f in $SRCS; do
	case "$f" in
	*.S) $CC $CFLAGS -c "$f" -o "$OUT/${f%.*}.o" ;;		# -mllvm: C only
	*)   $CC $CFLAGS $NO_LOOKUP -c "$f" -o "$OUT/${f%.*}.o" ;;
	esac
done

# The image runs wherever LK puts it with no relocation pass: only the
# header's image_size (start.o, linked at 0) may be an absolute address.
# Catch every load-time-resolved class, not just ABS64: GLOB_DAT/GOT forms
# (weak references) and jump slots are link-time VAs just as fatal here.
abs=$($READELF -r "$OUT"/shim.o "$OUT"/console.o "$OUT"/mmu.o "$OUT"/fdt.o \
	"$OUT"/loader.o "$OUT"/ufs.o "$OUT"/uart.o "$OUT"/cache.o \
	| grep -cE "ABS64|GLOB_DAT|JUMP_SLOT|GOT_PAGE|GOT_LO12" || true)
[ "$abs" = 0 ] || { echo "error: $abs load-time relocations in C objects" >&2; exit 1; }

# -N (omagic): text writable, no page gaps; lld accepts it too.
$LINK $CFLAGS -static -T shim.ld -Wl,--build-id=none $NO_WARN_RWX -Wl,-N \
	"$OUT"/start.o "$OUT"/shim.o "$OUT"/console.o "$OUT"/mmu.o "$OUT"/fdt.o \
	"$OUT"/loader.o "$OUT"/ufs.o "$OUT"/uart.o "$OUT"/cache.o -o "$OUT/shim.elf"
$OBJCOPY -O binary "$OUT/shim.elf" "$OUT/Image"
# LK copies the file; pad to image_size so .bss/stacks exist as zeroed bytes.
size_hex=$($NM "$OUT/shim.elf" | awk '$3=="_end"{print $1}')
truncate -s "$((16#$size_hex))" "$OUT/Image"

# Ramdisk: an XNU payload if given as $1, else an empty newc cpio (a zero-size
# ramdisk is rejected on some bootloader builds; this also keeps LK's
# linux,initrd-* handoff, which loader.c reads, well-formed).
if [ -n "$PAYLOAD" ]; then
	cp "$PAYLOAD" "$OUT/ramdisk.bin"
else
	python3 - "$OUT/ramdisk.bin" <<'EOF'
import gzip, sys
name = b'.\0'
fields = (1, 0o40755, 0, 0, 2, 0, 0, 0, 0, 0, 0, len(name), 0)  # ino..check
blob = b'070701' + b''.join(('%08X' % f).encode() for f in fields) + name
blob += b'\0' * ((4 - len(blob) % 4) % 4)
open(sys.argv[1], 'wb').write(gzip.compress(blob, 9))
EOF
fi

# --- boot.img (per-board recipe) ----------------------------------------
if [ "$BOARD" = rosemary ]; then
	DTB_PATH="${DTB:-../../research/images/ibx-dtb}"
	[ -f "$DTB_PATH" ] || { echo "error: dtb $DTB_PATH missing" >&2; exit 1; }
	python3 ../tools/mkbootv2.py --kernel "$OUT/Image" --ramdisk "$OUT/ramdisk.bin" \
		--dtb "$DTB_PATH" --pagesize 2048 \
		--kernel-addr 0x40080000 --ramdisk-addr 0x47c80000 \
		--tags-addr 0x4bc80000 --dtb-addr 0x4bc80000 \
		--cmdline "bootopt=64S3,32N2,64N2" --os-version-hex 0x220001aa \
		-o "$OUT/shim-boot.img"
else
	DTB_ARGS=""
	[ -f ../dtb/boot_unpacked/dtb ] && DTB_ARGS="--dtb ../dtb/boot_unpacked/dtb"
	python3 ../tools/mkbootv2.py --kernel "$OUT/Image" --ramdisk "$OUT/ramdisk.bin" \
		$DTB_ARGS --pagesize 4096 \
		--kernel-addr 0x8000 --ramdisk-addr 0x1000000 \
		--tags-addr 0x100 --dtb-addr 0x1f00000 \
		--cmdline "console=null" --os-version-hex 0x22000000 \
		-o "$OUT/shim-boot.img"
fi

# Host render of the console layout (host cc — /usr/bin/cc on this box can't
# link against the CLT tbd, so prefer the Xcode SDK when xcrun has one).
if [ -f host_test.c ]; then
	HOSTCC="cc"
	xcrun --sdk macosx --show-sdk-path >/dev/null 2>&1 && HOSTCC="xcrun --sdk macosx cc"
	$HOSTCC -O1 -Wall $DEFINES -o "$OUT/host_test" console.c host_test.c && ./"$OUT/host_test" || true
fi
ls -l "$OUT/Image" "$OUT/shim-boot.img"
