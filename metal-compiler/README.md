# Metal for Mali-G76 (MT6785 / Helio G95, rosemary)

Goal: run the iOS userland's graphics path — **Metal** — on the rosemary port's
Mali-G76 3EEMC4 GPU (Bifrost ISA, firmware `mali_kbase` driver from the Xiaomi
tree).

## The pipeline

User decision (2026-10): cut the "AIR -> SPIR-V" hop. `air2nir` is the
reusable front-end and NIR is the hinge:

```
  .metallib / MSL
       |
  Apple `metal` CLI            (MSL -> .air, LLVM bitcode)
       |
  air2nir (Rust + llvm-sys)    AIR LLVM IR -> Mesa NIR   ** GPU-AGNOSTIC **
       |                       (reusable for any Mesa back-end: bifrost,
       |                        valhall, freedreno/Adreno, v3d, ...)
       v
  NIR (the hinge — no GPU knowledge)
       |
  back-end per GPU, one directory each, 1 tiny facade:
    bifrost/   bifrost_preprocess_nir + bifrost_compile_shader_nir -> ISA blob
    (future back-ends: adreno/, v3d/, ...)
       |
  .mali ISA blob -> mali_kbase on the phone
```

Legacy hop kept for reference only: metal2vulkan (AIR -> SPIR-V ->
`nir_spirv`) — the direct AIR->NIR path replaces it.

## Directory

| dir     | holds                                                      |
|---------|------------------------------------------------------------|
| `msl/`  | Metal shaders we author (tests)                            |
| `air/`  | Apple CLI output (.air bitcode, .metallib, .ll text IR)    |
| `air2nir/` | the Rust front-end: AIR -> NIR (llvm-sys, GPU-agnostic) |
| `air2spirv/` | legacy AIR->SPIR-V converter (metal2vulkan, kept for reference) |
| `bifrost/` | Mesa Panfrost Bifrost compiler (standalone build)       |
| `harness/` | C smoke tests driving the back ends directly           |
| `tools/`| drivers: `mc` (compile), `mdis` (disassemble), `mrun` (goldens) |
| `tests/`| shader-in / ISA-out goldens + regression                   |
| `gref/` | golden reference: same shader via Linux panfrost on the actual G76 |

## Milestones

1. **Toolchain ground proof** — `xcrun metal` -> `.air` -> `llvm-dis` (done:
    tri.metal -> tri.air -> AIR pipeline works).
2. **NIR leg (M2)** — DONE: `harness/nirfbasic` hand-builds a compute kernel
   in NIR, runs `bifrost_preprocess_nir` + `bifrost_compile_shader_nir`
   (arch=7 = Bifrost 7 = G76) and emits **128 bytes of real G76 Bifrost ISA**
   (`STORE.i128` visible in `pan_disassemble`). Run with
   `harness/build-nirfbasic.sh`.
3. **air2nir v1.1** — DONE: real AIR bitcode from Apple's `metal` CLI
   (`air/tri.air`, `air/vec.air`) parses with llvm-sys, `ck_main` /
   `vec4_kernel` walk maps zext/gep/load/fmul/fadd/fdiv/store + i32
   add/sub 1:1 onto NIR through the `air2nir/shim/nirrt.c` facade, and
   compiles to **160 bytes of real G76 ISA** (vector: `gid<<4` +
   `LOAD.i128` + 4-lane `FMA.f32 x*2+1` + `STORE.i128`). Run:
   `LLVM_SYS_231_PREFIX=$(brew --prefix llvm) cargo run -C air2nir --
   ../air/vec.air`. v1 notes: i32 kernel params -> gid sysval, buffer
   bases 0 until the descriptor layer exists; SSA keyed by value-pointer
   identity (AIR bitcode names are empty).
4. vs/fs stages (v2): panvk-style var/IO lowering in the shim
   (`nir_lower_io` + `nir_assign_io_var_locations` +
   `pan_nir_lower_fs_outputs/fs_inputs`, ref panvk_vX_shader.c).
5. Kernel side: submit `.mali` blobs via mali_kbase (or our own kbase shim),
   framebuffer output via Metal driver shim.
6. Metal API: `libMTLCompiler` wrapper so the device's `MTLDevice` dispatch
   goes through the Rust-lib to our compiler.

## macOS build facts (reproducibility)

- Mesa config: meson with `-Dtools=panfrost -Dopengl=false ...`; env +
  flags in the build notes (`bifrost/`). Real `libnir.a` requires
  `with_gfx_compute` (patched into root `meson.build`: any
  `-Dtools` counts, else nir compiles as a stub).
- Mali-G76 constants: `PAN_PROD_ID(7,2,1)`, gpu_id `0x72111000`
  (`pan_arch()` = 7 = Bifrost 7), compile `inputs.arch = 7`.
- **The ABI trap**: the harness must compile with Mesa's exact macro set
  (`/tmp/mesa-defs.txt`, saved in `harness/mesa-defs.txt`). The one that
  matters is `-DHAVE_FUNC_ATTRIBUTE_PACKED`: it turns `ENUM_PACKED` into
  `__attribute__((packed))`, making `nir_instr_type` 1 byte and
  `sizeof(nir_instr)` 32. Compile without it and you're 8 bytes off every
  nir.h read (null defs, bogus op numbers). Regenerate with
  `ninja -C build -t commands src/compiler/nir/libnir.a.p/nir.c.o |
  tr ' ' '\n' | grep '^-D' | sort`.
- c11 headers on macOS: `-DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC
  -DHAVE_TIMESPEC_GET -DHAVE_CLOCK_GETTIME`.
- panfrost headers use `PRAGMA_DIAGNOSTIC_ERROR(-Wpadded)`; patched to
  IGNORED in the mesa checkout (macOS host only; layout identical).
- Panfrost Bifrost doesn't take raw `store_ssbo` — it takes the lowered
  `store_global` (same as panvk does). New NIR user code should emit
  `nir_store_global(build, data, address)`.
- Use Apple clang (XcodeDefault.xctoolchain) + `-isysroot
  ...MacOSX26.5.sdk`; the CommandLineTools default trips on 27.0-sdk
  tapi files.

## First leg commands (proved already)

```
xcrun metal -c msl/tri.metal -o air/tri.air         # MSL -> AIR (bitcode)
llvm-dis air/tri.air -o air/tri.air.ll              # AIR -> LLVM IR (readable)
xcrun metallib -o air/tri.metallib air/tri.air      # AIR -> metallib (ship form)
```
