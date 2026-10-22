#!/bin/bash
# setup-mesa.sh — fetch + configure the Mesa Bifrost compiler to build on a
# macOS host. Produced patch (mesa-darwin-host.patch) is the working-tree diff
# at patch-generation time; regenerate it when Mesa moves.
#
# G76 constants used by the standalone compiler:
#   PAN_PROD_ID(7,2,1)  ->  gpu_id 0x72111000  ->  pan_arch() = 7 (Bifrost 7)
set -euo pipefail
cd "$(dirname "$0")"

if [ ! -d mesa/.git ]; then
  git clone --depth 1 https://gitlab.freedesktop.org/mesa/mesa.git mesa
fi
cd mesa
git apply --check ../mesa-darwin-host.patch 2>/dev/null && git apply ../mesa-darwin-host.patch || echo "patch already applied or conflicts"

export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
export SDKROOT=$DEVELOPER_DIR/Platforms/MacOSX.platform/Developer/SDKs/MacOSX26.5.sdk
CLANG=$DEVELOPER_DIR/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang
export CC=$CLANG CXX=${CLANG%clang}clang++ OBJC=$CLANG OBJCXX=${CLANG%clang}clang++
export CFLAGS="-isysroot $SDKROOT" CXXFLAGS="-isysroot $SDKROOT" \
       OBJCFLAGS="-isysroot $SDKROOT" LDFLAGS="-isysroot $SDKROOT"

meson setup build -Dtools=panfrost -Dgallium-drivers="" -Dvulkan-drivers="" \
  -Dplatforms="" -Dglx=disabled -Degl=disabled -Dgbm=disabled \
  -Dlibunwind=disabled -Dzstd=disabled -Dopengl=false -Dbuild-tests=false \
  -Dgallium-rusticl=false -Dpanfrost-rust=false -Dpanfrost-disassemble=true

ninja -C build \
  src/compiler/nir/libnir.a \
  src/panfrost/compiler/libpanfrost_compiler.a \
  src/panfrost/compiler/bifrost/libpanfrost_bifrost.a \
  src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a \
  src/panfrost/shared/libpanfrost_shared.a \
  src/panfrost/lib/libpanfrost_lib.a \
  src/panfrost/genxml/libpanfrost_decode.a \
  src/panfrost/model/libpanfrost_model_lib.a
# extra targets used by harness/build-nirfbasic.sh:
#   src/panfrost/lib/libpan-format-v{5..14}.a
#   src/panfrost/lib/libpan-arch-v{4,5,6,7,9..14}.a
#   src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a
#   src/panfrost/compiler/midgard/{libpanfrost_midgard.a,libpanfrost_midgard_disasm.a}
#   src/compiler/{libcompiler.a,spirv/libvtn.a}
#   src/util/{libmesa_util.a,libmesa_util_simd.a,blake3/libblake3.a}
#   src/c11/impl/libmesa_util_c11.a
echo "mesa built on macOS"
