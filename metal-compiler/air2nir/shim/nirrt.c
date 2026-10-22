/* nirrt.c/h — tiny stable NIR-builder facade for air2nir.
 *
 * Compiled with Mesa's exact -D set (mesa-defs); air2nir (Rust) drives it
 * through the extern C API below, so the front-end stays GPU-agnostic:
 * swap this TU + link line for another back end, keep the Rust half.
 * Shapes are the ones proven by harness/nirfbasic.c (M2). */

#include "nirrt.h"

#include <stdio.h>
#include <string.h>

#include "util/u_dynarray.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/bifrost/bifrost_compile.h"

struct nirrt_sh {
   nir_shader *nir;
   nir_builder *b;
   /* pan_compile_inputs / binary are per-compile, not stored here */
};

nirrt_sh *
nirrt_shader_new(unsigned arch, int stage)
{
   struct nirrt_sh *s = calloc(1, sizeof(*s));

   const nir_shader_compiler_options *opts =
      pan_get_nir_shader_compiler_options(arch, (mesa_shader_stage)stage, false);
   s->nir = nir_shader_create(NULL, (mesa_shader_stage)stage, opts);

   nir_function *f = nir_function_create(s->nir, "entry");
   f->is_entrypoint = true;
   nir_function_impl *impl = nir_function_impl_create(f);

   s->b = malloc(sizeof(*s->b));
   *s->b = nir_builder_create(impl);
   (*s->b).cursor = nir_before_block(nir_start_block(impl));
   return s;
}

void
nirrt_shader_free(nirrt_sh *s)
{
   free(s->b);
   free(s);
}

/* thread_position_in_grid.x as u32 */
nirrt_def
nirrt_sysval_global_id_x(nirrt_sh *s)
{
   nir_def *gid = nir_load_global_invocation_id((*s).b, 32);
   return nir_channel((*s).b, gid, 0);
}

nirrt_def
nirrt_ishl_imm_u32(nirrt_sh *s, nirrt_def v, unsigned shift)
{
   return nir_ishl_imm((*s).b, v, shift);
}

nirrt_def
nirrt_imm_f32(nirrt_sh *s, float x)
{
   return nir_imm_float((*s).b, x);
}

/* x broadcast to `comps` components (splat constants from AIR). */
nirrt_def
nirrt_splat_f32(nirrt_sh *s, float x, unsigned comps)
{
   if (comps == 1)
      return nir_imm_float((*s).b, x);
   nir_def *v = nir_imm_float((*s).b, x);
   return nir_replicate((*s).b, v, comps);
}

/* Unaligned-agnostic global load: comps x 32-bit at addr. */
nirrt_def
nirrt_load_global_f32(nirrt_sh *s, nirrt_def addr_u32, unsigned comps,
                      unsigned align_mul)
{
   return nir_load_global((*s).b, comps, 32, addr_u32, .align_mul = align_mul);
}

nirrt_def
nirrt_fmul_f32(nirrt_sh *s, nirrt_def a, nirrt_def b)
{
   return nir_fmul((*s).b, a, b);
}

nirrt_def
nirrt_fadd_f32(nirrt_sh *s, nirrt_def a, nirrt_def b)
{
   return nir_fadd((*s).b, a, b);
}

nirrt_def
nirrt_fdiv_f32(nirrt_sh *s, nirrt_def a, nirrt_def b)
{
   return nir_fdiv((*s).b, a, b);
}

nirrt_def
nirrt_iadd_u32(nirrt_sh *s, nirrt_def a, nirrt_def b)
{
   return nir_iadd((*s).b, a, b);
}

nirrt_def
nirrt_isub_u32(nirrt_sh *s, nirrt_def a, nirrt_def b)
{
   return nir_isub((*s).b, a, b);
}

void
nirrt_store_global_f32(nirrt_sh *s, nirrt_def val, nirrt_def addr_u32,
                       unsigned align_mul)
{
   nir_store_global((*s).b, val, addr_u32, .align_mul = align_mul);
}

/* Compile to ISA: bifrost_preprocess_nir + bifrost_compile_shader_nir.
 * Returns bytes written (0 on failure). Disassembles into disasm_path when
 * non-NULL, and returns the raw ISA bytes in *isa (free via nirrt_isa_free). */
int
nirrt_compile(nirrt_sh *s, unsigned arch, unsigned gpu_id, const char *disasm_path,
             void **isa, size_t *isa_size)
{
   bifrost_preprocess_nir(s->nir, arch);

   struct pan_compile_inputs inputs = {.arch = arch};
   struct util_dynarray binary = {0, 0, 0, 0};
   struct pan_shader_info info = {0};
   bifrost_compile_shader_nir(s->nir, &inputs, &binary, &info);

   size_t n = binary.size;
   if (isa)
      *isa = binary.size ? malloc(binary.size) : NULL;
   if (isa && binary.size)
      memcpy(*isa, binary.data, binary.size);
   *isa_size = (size_t)binary.size;

   if (disasm_path && binary.size) {
      FILE *out = fopen(disasm_path, "w");
      if (out) {
         pan_disassemble(out, binary.data, binary.size, gpu_id, false);
         fclose(out);
      }
   }

   util_dynarray_fini(&binary);
   return (int)n;
}

void
nirrt_isa_free(void *isa)
{
   free(isa);
}
