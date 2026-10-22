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
   struct pan_varying_layout varying_layout;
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

/* ---- v2: pipeline stage I/O (VS attributes / varyings / FS colors) ---- */

nirrt_def
nirrt_load_input_f32(nirrt_sh *s, unsigned loc, unsigned comps)
{
   return nir_load_input((*s).b, comps, 32, nir_imm_int((*s).b, 0),
                         .base = loc,
                         .io_semantics = (struct nir_io_semantics){
                            .location = loc,
                            .num_slots = 1,
                         });
}

void
nirrt_store_output_f32(nirrt_sh *s, nirrt_def val, unsigned loc,
                       unsigned comps)
{
   nir_store_output((*s).b, val, nir_imm_int((*s).b, 0),
                    .base = loc,
                    .write_mask = (0xfu >> (4 - comps)),
                    .component = 0,
                    .src_type = nir_type_float32,
                    .io_semantics = (struct nir_io_semantics){
                       .location = loc,
                       .num_slots = 1,
                    });
}

nirrt_def
nirrt_imm_vec_f32(nirrt_sh *s, const float *xs, unsigned comps)
{
   nir_def *ch[8];
   for (unsigned i = 0; i < comps; i++)
      ch[i] = nir_imm_float((*s).b, xs[i]);
   return nir_vec((*s).b, ch, comps);
}

/* Pad/grow a vector to dst comps; new components are 0.0 */
nirrt_def
nirrt_pad_zero_f32(nirrt_sh *s, nirrt_def v, unsigned dst_comps)
{
   nir_def *ch[8];
   for (unsigned i = 0; i < dst_comps; i++)
      ch[i] = (v->num_components > i) ? nir_channel((*s).b, v, i)
                                       : nir_imm_float((*s).b, 0.0f);
   return nir_vec((*s).b, ch, dst_comps);
}

/* Overwrite component idx of vec with scalar x (vec grows to comps). */
nirrt_def
nirrt_insert_imm_f32(nirrt_sh *s, nirrt_def vec, unsigned comps, unsigned idx,
                     float x)
{
   nir_def *ch[8];
   for (unsigned i = 0; i < comps; i++)
      ch[i] = (i == idx) ? nir_imm_float((*s).b, x)
                         : ((vec->num_components > i)
                               ? nir_channel((*s).b, vec, i)
                               : nir_imm_float((*s).b, 0.0f));
   return nir_vec((*s).b, ch, comps);
}

/* gl_VertexID (pan_nir_lower_vertex_id rewrites for arch <= 7). */
nirrt_def
nirrt_sysval_vertex_id(nirrt_sh *s)
{
   return nir_load_vertex_id((*s).b);
}

/* v2: identity viewport (scale 1 / offset 0) inlined for the loads
 * nir_lower_viewport_transform emits; the descriptor layer (v2.1) will
 * drive them per-draw instead. */
static bool
inline_viewport_sysvals(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_viewport_scale &&
       intr->intrinsic != nir_intrinsic_load_viewport_offset)
      return false;

   b->cursor = nir_before_instr(&intr->instr);
   float x = (intr->intrinsic == nir_intrinsic_load_viewport_scale) ? 1.0f : 0.0f;
   nir_def *ch[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < intr->def.num_components; i++)
      ch[i] = nir_imm_float(b, x);
   nir_def_replace(&intr->def, nir_vec(b, ch, intr->def.num_components));
   return true;
}

/* Compile to ISA: driver flow per pan_compiler.h — preprocess,
 * postprocess (runs pan_nir_lower_vs_outputs / fs_outputs with the
 * varying layout), then pan_shader_compile. Returns bytes written (0 on
 * failure). Disassembles into disasm_path when non-NULL, and returns the
 * raw ISA bytes in *isa (free via nirrt_isa_free). */
int
nirrt_compile(nirrt_sh *s, unsigned arch, unsigned gpu_id, const char *disasm_path,
             void **isa, size_t *isa_size)
{
   struct pan_compile_inputs inputs = {.arch = arch, .no_idvs = true};
   inputs.fau.promote_immediates = true;

   if (s->nir->info.stage == MESA_SHADER_VERTEX) {
      pan_varying_collect_formats(&s->varying_layout, s->nir, arch);
      pan_build_varying_layout_compact(&s->varying_layout, s->nir, arch);
      inputs.varying_layout = &s->varying_layout;
   }

   bifrost_preprocess_nir(s->nir, arch);

   struct pan_shader_info info = {0};
   pan_postprocess_nir(s->nir, &inputs, &info);

   NIR_PASS(_, s->nir, nir_shader_intrinsics_pass, inline_viewport_sysvals,
            nir_metadata_control_flow, NULL);

   struct util_dynarray binary = {0, 0, 0, 0};
   pan_shader_compile(s->nir, &inputs, &binary, &info);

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
