/* nirfbasic.c — NIR -> Bifrost ISA smoke test (G76 = Bifrost 7).
 *
 * Hand-builds a tiny compute kernel with nir_builder, feeds Mesa's
 * bifrost_compile_shader_nir, prints the ISA bytes + disassembly.
 * Proves the back-end leg works before air2nir feeds it real AIR. */

#include <stdio.h>
#include <string.h>

#include "util/u_dynarray.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/bifrost/bifrost_compile.h"

/* G76: PAN_PROD_ID(7,2,1); PAN_ARCH_MAJOR(gpu_id)=7 -> pan_arch(...)=7 */
#define G76_ARCH 7
#define G76_GPU_ID 0x72111000u

int
main(void)
{
   const nir_shader_compiler_options *opts =
      pan_get_nir_shader_compiler_options(G76_ARCH, MESA_SHADER_KERNEL, false);
   nir_shader *nir = nir_shader_create(NULL, MESA_SHADER_KERNEL, opts);

   nir_function *f = nir_function_create(nir, "k");
   f->is_entrypoint = true;
   nir_function_impl *impl = nir_function_impl_create(f);
   nir_builder b = nir_builder_create(impl);
   b.cursor = nir_before_block(nir_start_block(impl));

   /* global[0..3] = vec4(1,2,3,4)  (src0=value, src1=address).
    * Panfrost lowers ssbo stores to unbounded store_global; the back end
    * only understands the lowered form. */
   nir_def *v4 = nir_imm_vec4(&b, 1.0f, 2.0f, 3.0f, 4.0f);
   nir_store_global(&b, v4, nir_imm_int(&b, 0), .align_mul = 16);

   bifrost_preprocess_nir(nir, G76_ARCH);

   struct pan_compile_inputs inputs = {.arch = G76_ARCH};
   struct util_dynarray binary = {0, 0, 0, 0};
   struct pan_shader_info info = {0};
   bifrost_compile_shader_nir(nir, &inputs, &binary, &info);

   fprintf(stderr, "compiled %zu bytes\n", (size_t)binary.size);
   pan_disassemble(stdout, binary.data, binary.size, G76_GPU_ID, false);

   FILE *out = fopen("/tmp/nirfbasic.bi.bin", "wb");
   fwrite(binary.data, 1, binary.size, out);
   fclose(out);
   util_dynarray_fini(&binary);
   return binary.size ? 0 : 1;
}
