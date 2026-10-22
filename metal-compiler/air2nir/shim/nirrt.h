/* nirrt.h — NIR facade for air2nir (see nirrt.c). */

#ifndef NIRRT_H
#define NIRRT_H

#include <stddef.h>
#include <stdio.h>

typedef struct nirrt_sh nirrt_sh;
typedef struct nir_def *nirrt_def;

/* stage = mesa_shader_stage: 2=vertex, 5=fragment, 7=kernel (COMPUTE) */
nirrt_sh *nirrt_shader_new(unsigned arch, int stage);
void      nirrt_shader_free(nirrt_sh *s);

nirrt_def nirrt_sysval_global_id_x(nirrt_sh *s);
nirrt_def nirrt_ishl_imm_u32(nirrt_sh *s, nirrt_def v, unsigned shift);
nirrt_def nirrt_imm_f32(nirrt_sh *s, float x);
nirrt_def nirrt_splat_f32(nirrt_sh *s, float x, unsigned comps);
nirrt_def nirrt_load_global_f32(nirrt_sh *s, nirrt_def addr_u32,
                                unsigned comps, unsigned align_mul);
nirrt_def nirrt_fmul_f32(nirrt_sh *s, nirrt_def a, nirrt_def b);
nirrt_def nirrt_fadd_f32(nirrt_sh *s, nirrt_def a, nirrt_def b);
nirrt_def nirrt_fdiv_f32(nirrt_sh *s, nirrt_def a, nirrt_def b);
nirrt_def nirrt_iadd_u32(nirrt_sh *s, nirrt_def a, nirrt_def b);
nirrt_def nirrt_isub_u32(nirrt_sh *s, nirrt_def a, nirrt_def b);
void      nirrt_store_global_f32(nirrt_sh *s, nirrt_def val, nirrt_def addr,
                                 unsigned align_mul);

/* v2 stage I/O */
nirrt_def nirrt_load_input_f32(nirrt_sh *s, unsigned loc, unsigned comps);
void      nirrt_store_output_f32(nirrt_sh *s, nirrt_def val, unsigned loc,
                                 unsigned comps);
nirrt_def nirrt_imm_vec_f32(nirrt_sh *s, const float *xs, unsigned comps);
nirrt_def nirrt_pad_zero_f32(nirrt_sh *s, nirrt_def v, unsigned dst_comps);
nirrt_def nirrt_insert_imm_f32(nirrt_sh *s, nirrt_def vec, unsigned comps,
                               unsigned idx, float x);
nirrt_def nirrt_sysval_vertex_id(nirrt_sh *s);

int       nirrt_compile(nirrt_sh *s, unsigned arch, unsigned gpu_id,
                        const char *disasm_path, void **isa, size_t *isa_size);
void      nirrt_isa_free(void *isa);
#endif
