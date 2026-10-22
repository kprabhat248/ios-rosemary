#!/bin/bash
# build-nirfbasic.sh — link nirfbasic against the Mesa static libs on macOS.
#
# ABI notes (lost an afternoon to this, keep them):
#  - Compile with Mesa's OWN -D set (mesa-defs). The killer is
#    -DHAVE_FUNC_ATTRIBUTE_PACKED: it makes nir_instr_type an ENUM_PACKED
#    (packed, 1-byte) enum, so sizeof(nir_instr) = 32. Without it you get
#    40 and every read through nir.h lands 8 bytes off — null consts,
#    fake store ops, GC-slab-sounding ghosts. It was never the GC.
#  - c11 headers need -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC
#    -DHAVE_TIMESPEC_GET (mesa's meson equivalents).
#  - panfrost headers carry PRAGMA_DIAGNOSTIC_ERROR(-Wpadded); patched to
#    IGNORED in the mesa checkout (macOS host, layout identical anyway).
#  - mesa-defs: regenerate with
#      ninja -C build -t commands src/compiler/nir/libnir.a.p/nir.c.o \
#        | tr ' ' '\n' | grep '^-D' | sort > /tmp/mesa-defs.txt
set -euo pipefail
cd "$(dirname "$0")"

M=../bifrost/mesa
SDK=/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX26.5.sdk
LIBS=(
  $M/build/src/panfrost/compiler/bifrost/libpanfrost_bifrost.a
  $M/build/src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a
  $M/build/src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a
  $M/build/src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a
  $M/build/src/panfrost/compiler/midgard/libpanfrost_midgard.a
  $M/build/src/panfrost/compiler/libpanfrost_compiler.a
  $M/build/src/compiler/nir/libnir.a
  $M/build/src/compiler/libcompiler.a
  $M/build/src/compiler/spirv/libvtn.a
  $M/build/src/util/libmesa_util.a
  $M/build/src/util/libmesa_util_simd.a
  $M/build/src/util/blake3/libblake3.a
  $M/build/src/c11/impl/libmesa_util_c11.a
  $M/build/src/panfrost/model/libpanfrost_model_lib.a
  $M/build/src/panfrost/shared/libpanfrost_shared.a
  $M/build/src/panfrost/lib/libpanfrost_lib.a
  $M/build/src/panfrost/genxml/libpanfrost_decode.a
)
for v in 4 5 6 7 9 10 11 12 13 14; do
  LIBS+=($M/build/src/panfrost/lib/libpan-arch-v$v.a)
done
for v in 5 6 7 9 10 11 12 13 14; do
  LIBS+=($M/build/src/panfrost/lib/libpan-format-v$v.a)
done
LIBS+=(-lz)

# Use the same Apple clang + SDK the Mesa libs were built with.
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
CC=/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang

$CC -isysroot "$SDK" -g -o /tmp/nirfbasic nirfbasic.c \
  $(cat /tmp/mesa-defs.txt | tr '\n' ' ') \
  -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC -DHAVE_TIMESPEC_GET -DHAVE_CLOCK_GETTIME \
  -Wno-deprecated-declarations -Wno-unknown-warning-option \
  -I$M/build/src/compiler/nir -I$M/build/src/compiler -I$M/build/src/util \
  -I$M/build/include/gallium \
  -I$M/src -I$M/src/compiler -I$M/src/compiler/nir \
  -I$M/src/util -I$M/src/util/format -I$M/include \
  -I$M/build/src \
  -I$M/src/gallium/include -I$M/src/panfrost -I$M/src/panfrost/include \
  -I$M/build/src/panfrost -I$M/build/src/panfrost/genxml -I$M/include/drm-uapi \
  "${LIBS[@]}"

echo "built /tmp/nirfbasic"
/tmp/nirfbasic
