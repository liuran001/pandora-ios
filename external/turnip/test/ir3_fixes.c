/* SPDX-License-Identifier: MIT */

/* The shader compiler's faults that mesa-ir3-fixes.patch corrects, each in a process of its own, named by argv[1]: without the
 * patch the compiler ends the process in some of them. After iola1999/hackios-xnu-userland e221e51 (tools/mesa/tests, MIT); here for
 * the chip that CHIP names. ir3-fixes.sh builds and runs it.
 */

#include <stdio.h>
#include <string.h>

#include "compiler/glsl_types.h"
#include "ir3.h"
#include "ir3_compiler.h"
#include "ir3_context.h"
#include "ir3_nir.h"
#include "ir3_shader.h"

/* Satisfy references that a patched Mesa may have when linked
 * standalone against libfreedreno_ir3 without libfreedreno_drm or air.
 */
struct fd_bo;
void fd_bo_del(struct fd_bo *bo);
void
fd_bo_del(struct fd_bo *bo)
{
   (void)bo;
}

void rwa_copy_rect_guard(const void *src, long stride, unsigned rows, unsigned len);
void
rwa_copy_rect_guard(const void *src, long stride, unsigned rows, unsigned len)
{
   (void)src;
   (void)stride;
   (void)rows;
   (void)len;
}

static unsigned failures;

static void
check(const char *name, bool pass)
{
   printf("%s: %s\n", pass ? "PASS" : "FAIL", name);
   failures += !pass;
}

static struct ir3_compiler *
a830(void)
{
   const struct fd_dev_id id = {.chip_id = CHIP};
   return ir3_compiler_create(NULL, &id, fd_dev_info_raw(&id),
                              &(struct ir3_compiler_options){.disable_cache = true});
}

static struct ir3_shader *
finish_shader(struct ir3_compiler *compiler, nir_builder *b)
{
   if (b->shader->info.stage == MESA_SHADER_COMPUTE)
      NIR_PASS(_, b->shader, nir_lower_compute_system_values, NULL);
   nir_shader_gather_info(b->shader, nir_shader_get_entrypoint(b->shader));
   nir_validate_shader(b->shader, "ir3-a830-fixes input");
   struct ir3_shader_options options = {0};
   ir3_finalize_nir(compiler, &options.nir_options, b->shader);
   struct ir3_shader *shader = ir3_shader_from_nir(compiler, b->shader, &options);
   ir3_nir_post_finalize(shader);
   return shader;
}

/* What create_variant() sets up, for a variant whose ir3 the case reads afterwards. */
static struct ir3_shader_variant *
new_variant(struct ir3_compiler *compiler, struct ir3_shader *shader)
{
   nir_shader *nir = shader->nir;
   struct ir3_shader_variant *v = rzalloc(NULL, struct ir3_shader_variant);
   v->compiler = compiler;
   v->shader = shader;
   v->shader_id = shader->id;
   v->type = nir->info.stage;
   v->mergedregs = compiler->mergedregs;
   v->name = ralloc_strdup(v, nir->info.name);
   v->const_state = rzalloc(v, struct ir3_const_state);
   v->const_state->consts_ubo.idx = -1;
   v->const_state->driver_params_ubo.idx = -1;
   v->const_state->primitive_map_ubo.idx = -1;
   v->const_state->primitive_param_ubo.idx = -1;
   v->const_state->num_app_ubos = MAX2(1, nir->info.num_ubos);
   if (mesa_shader_stage_is_compute(v->type)) {
      v->cs.force_linear_dispatch = shader->cs.force_linear_dispatch;
      for (unsigned i = 0; i < 3; i++)
         v->local_size[i] = nir->info.workgroup_size[i];
      v->local_size_variable = nir->info.workgroup_size_variable;
   }
   return v;
}

static struct ir3_shader_variant *
compile(struct ir3_compiler *compiler, struct ir3_shader *shader)
{
   struct ir3_shader_variant *v = new_variant(compiler, shader);
   int ret = ir3_compile_shader_nir(compiler, shader, v);
   check("shader compiles", ret == 0);
   if (ret) {
      ralloc_free(v);
      return NULL;
   }
   void *binary = ir3_shader_assemble(v);
   check("shader assembles", binary != NULL);
   if (binary)
      ir3_shader_disasm(v, binary, stdout);
   return v;
}

static unsigned
count_opc(struct ir3_shader_variant *v, opc_t opc)
{
   unsigned n = 0;
   foreach_block (block, &v->ir->block_list) {
      foreach_instr (instr, &block->instr_list)
         n += instr->opc == opc;
   }
   return n;
}

static nir_builder
compute_builder(struct ir3_compiler *compiler, const char *name)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE, ir3_get_compiler_options(compiler), "%s", name);
   b.shader->info.workgroup_size[0] = 64;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;
   b.shader->info.num_ssbos = 1;
   return b;
}

static void
store_result(nir_builder *b, nir_def *value)
{
   nir_def *offset = nir_imul_imm(b, nir_load_local_invocation_index(b),
                                  value->num_components * 4);
   nir_store_ssbo(b, value, nir_imm_int(b, 0), offset,
                  .write_mask = BITFIELD_MASK(value->num_components), .align_mul = 4);
}

/* 0041: (last) belongs to general registers only. */
static void
case_last_use(struct ir3_compiler *compiler)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_FRAGMENT, ir3_get_compiler_options(compiler), "last_use");
   nir_def *in = nir_load_input(&b, 2, 32, nir_imm_int(&b, 0), .base = 0,
      .dest_type = nir_type_float32,
      .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
   b.shader->num_inputs = 1;
   /* kill reads p0; a dynamically indexed local array goes through a0.x. */
   nir_terminate_if(&b, nir_flt(&b, nir_channel(&b, in, 0), nir_imm_float(&b, 0.25)));
   nir_variable *arr = nir_local_variable_create(
      b.impl, glsl_array_type(glsl_float_type(), 4, 0), "arr");
   for (unsigned i = 0; i < 4; i++) {
      nir_deref_instr *elem = nir_build_deref_array_imm(&b, nir_build_deref_var(&b, arr), i);
      nir_store_deref(&b, elem, nir_fadd_imm(&b, nir_channel(&b, in, 0), (float)i), 1);
   }
   nir_def *index = nir_iand_imm(&b, nir_f2u32(&b, nir_channel(&b, in, 1)), 3);
   nir_deref_instr *dyn = nir_build_deref_array(&b, nir_build_deref_var(&b, arr), index);
   nir_def *c = nir_load_deref(&b, dyn);
   nir_store_output(&b, nir_fadd(&b, nir_channel(&b, in, 0), c), nir_imm_int(&b, 0),
      .base = 0, .write_mask = 1, .src_type = nir_type_float32,
      .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
   b.shader->num_outputs = 1;

   struct ir3_shader *shader = finish_shader(compiler, &b);
   struct ir3_shader_variant *v = compile(compiler, shader);
   if (v) {
      unsigned special = 0, special_last = 0;
      foreach_block (block, &v->ir->block_list) {
         foreach_instr (instr, &block->instr_list) {
            foreach_src (src, instr) {
               if (src->flags & (IR3_REG_IMMED | IR3_REG_CONST) || is_reg_gpr(src))
                  continue;
               special++;
               special_last += !!(src->flags & IR3_REG_LAST_USE);
            }
         }
      }
      printf("last-use: special sources=%u with (last)=%u\n", special, special_last);
      check("the shader reads a predicate or address register", special > 0);
      check("no predicate or address source carries (last)", special_last == 0);
      ralloc_free(v);
   }
   ir3_shader_destroy(shader);
}

/* 0042: a compile the backend cannot handle fails the variant and leaves the process. */
static void
case_fail_compile(struct ir3_compiler *compiler)
{
   nir_builder b = compute_builder(compiler, "unhandled");
   store_result(&b, nir_load_ray_launch_id(&b));
   struct ir3_shader *shader = finish_shader(compiler, &b);
   struct ir3_shader_key key = {0};
   struct ir3_shader_variant *v =
      ir3_shader_get_variant(shader, &key, false, false, NULL, NULL);
   check("an unhandled intrinsic gives no variant", v == NULL);
   v = ir3_shader_get_variant(shader, &key, false, false, NULL, NULL);
   check("asking again gives no variant either", v == NULL);
   ir3_shader_destroy(shader);
   printf("fail-compile: process still running\n");
}

/* 0042: a shader whose loop never ends fails cleanly instead of hitting UNREACHABLE. */
static void
case_fail_infinite_loop(struct ir3_compiler *compiler)
{
   nir_builder b = compute_builder(compiler, "infinite_loop");
   nir_loop *loop = nir_push_loop(&b);
   {
      store_result(&b, nir_imm_int(&b, 1));
   }
   nir_pop_loop(&b, loop);
   struct ir3_shader *shader = finish_shader(compiler, &b);
   struct ir3_shader_key key = {0};
   struct ir3_shader_variant *v =
      ir3_shader_get_variant(shader, &key, false, false, NULL, NULL);
   check("an infinite-loop shader gives no variant", v == NULL);
   ir3_shader_destroy(shader);
   printf("fail-infinite-loop: process still running\n");
}

/* 0042: a fixed workgroup with barrier that cannot fit returns 0 instead of exit(1);
 * a variable workgroup lets the caller bound the size instead of failing.
 */
static void
case_fail_max_waves(struct ir3_compiler *compiler)
{
   struct ir3_shader_variant v = {0};
   v.compiler = compiler;
   v.type = MESA_SHADER_COMPUTE;
   v.name = "barrier_too_deep";
   v.has_barrier = true;
   v.branchstack = compiler->branchstack_size;
   v.local_size[0] = 1024;
   v.local_size[1] = 1;
   v.local_size[2] = 1;

   v.local_size_variable = false;
   unsigned fixed_waves = ir3_get_reg_independent_max_waves(&v, false);
   printf("fail-max-waves: fixed=%u\n", fixed_waves);
   check("fixed workgroup exceeding branchstack waves returns 0", fixed_waves == 0);

   v.local_size_variable = true;
   unsigned var_waves = ir3_get_reg_independent_max_waves(&v, false);
   printf("fail-max-waves: variable=%u\n", var_waves);
   check("variable workgroup still reports available waves", var_waves > 0);
}

static nir_def *
txd_2d(nir_builder *b, nir_def *coord, nir_def *ddx, nir_def *ddy)
{
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 3);
   tex->op = nir_texop_txd;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->dest_type = nir_type_float32;
   tex->coord_components = 2;
   tex->texture_index = 0;
   tex->sampler_index = 0;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_ddx, ddx);
   tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_ddy, ddy);
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   BITSET_SET(b->shader->info.textures_used, 0);
   BITSET_SET(b->shader->info.samplers_used, 0);
   b->shader->info.num_textures = 1;
   return &tex->def;
}

/* 0043: in a compute shader each thread's explicit gradient is its own. */
static void
case_samgq(struct ir3_compiler *compiler)
{
   nir_builder b = compute_builder(compiler, "compute_txd");
   nir_def *id = nir_u2f32(&b, nir_load_local_invocation_index(&b));
   nir_def *coord = nir_vec2(&b, nir_fmul_imm(&b, id, 1.0 / 64), nir_imm_float(&b, 0.5));
   nir_def *ddx = nir_vec2(&b, nir_fmul_imm(&b, id, 1.0 / 256), nir_imm_float(&b, 0));
   nir_def *ddy = nir_vec2(&b, nir_imm_float(&b, 0), nir_fmul_imm(&b, id, 1.0 / 512));
   store_result(&b, txd_2d(&b, coord, ddx, ddy));
   struct ir3_shader *shader = finish_shader(compiler, &b);
   struct ir3_shader_variant *v = compile(compiler, shader);
   if (v) {
      unsigned samgq = count_opc(v, OPC_SAMGQ);
      unsigned samgp = count_opc(v, OPC_SAMGP0) + count_opc(v, OPC_SAMGP1) +
                       count_opc(v, OPC_SAMGP2) + count_opc(v, OPC_SAMGP3);
      printf("samgq: samgq=%u samgp0-3=%u\n", samgq, samgp);
      check("no samgq is left in the compute shader", samgq == 0);
      check("the gradients are taken per thread by samgp0-3", samgp == 4);
      ralloc_free(v);
   }
   ir3_shader_destroy(shader);
}

/* 0044: a constant range that starts more than 1 KiB into a 64-bit base. */
static void
case_ubo64(struct ir3_compiler *compiler)
{
   nir_builder b = compute_builder(compiler, "global_const_2k");
   b.shader->info.num_ubos = 1;
   nir_def *words = nir_load_ubo(&b, 2, 32, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                 .align_mul = 8, .range = 8);
   nir_def *base = nir_pack_64_2x32(&b, words);
   nir_def *value = nir_load_global_ir3(&b, 4, 32, base, nir_imm_int(&b, 2048),
      .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_SPECULATE | ACCESS_CAN_REORDER,
      .align_mul = 16);
   store_result(&b, value);
   struct ir3_shader *shader = finish_shader(compiler, &b);
   struct ir3_shader_variant *v = compile(compiler, shader);
   if (v) {
      unsigned ldgk = count_opc(v, OPC_LDG_K);
      printf("ubo64: ldg.k=%u\n", ldgk);
      check("the range is copied to constants by ldg.k", ldgk >= 1);
      ralloc_free(v);
   }
   ir3_shader_destroy(shader);
}

static unsigned
count_64bit_phis(nir_shader *s)
{
   unsigned n = 0;
   nir_foreach_function_impl (impl, s) {
      nir_foreach_block (block, impl) {
         nir_foreach_phi (phi, block)
            n += phi->def.bit_size == 64;
      }
   }
   return n;
}

/* 0045: an address that a loop advances stays a pair of 32-bit phis. */
static void
case_phi64(struct ir3_compiler *compiler)
{
   nir_builder b = compute_builder(compiler, "loop_pointer");
   b.shader->info.num_ubos = 1;
   nir_def *params = nir_load_ubo(&b, 3, 32, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                  .align_mul = 16, .range = 12);
   nir_variable *ptr = nir_local_variable_create(b.impl, glsl_uint64_t_type(), "ptr");
   nir_variable *i = nir_local_variable_create(b.impl, glsl_uint_type(), "i");
   /* Constant initial 64-bit address above 4 GiB triggers opt_split_alu_of_phi
    * on pack_64_2x32_split in nir_opt_if() unless nir_opt_if_avoid_64bit_phis
    * is set.
    */
   nir_store_var(&b, ptr, nir_imm_int64(&b, 0x100000000ULL), 1);
   nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
   nir_loop *loop = nir_push_loop(&b);
   {
      nir_def *iv = nir_load_var(&b, i);
      nir_break_if(&b, nir_uge(&b, iv, nir_channel(&b, params, 2)));
      nir_def *p = nir_load_var(&b, ptr);
      nir_def *x = nir_load_global(&b, 1, 32, p, .align_mul = 4);
      nir_store_global(&b, nir_iadd_imm(&b, x, 1), p, .write_mask = 1, .align_mul = 4);
      nir_store_var(&b, ptr, nir_iadd_imm(&b, p, 16), 1);
      nir_store_var(&b, i, nir_iadd_imm(&b, iv, 1), 1);
   }
   nir_pop_loop(&b, loop);
   NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
   struct ir3_shader *shader = finish_shader(compiler, &b);

   struct ir3_shader_variant *v = new_variant(compiler, shader);
   struct ir3_context *ctx = ir3_context_init(compiler, shader, v);
   check("the backend's NIR is built", ctx != NULL);
   if (ctx) {
      unsigned phis = count_64bit_phis(ctx->s);
      printf("phi64: 64-bit phis handed to the backend=%u\n", phis);
      if (phis)
         nir_print_shader(ctx->s, stdout);
      check("no 64-bit phi reaches the backend", phis == 0);
      ir3_context_free(ctx);
   }
   ralloc_free(v);
   v = compile(compiler, shader);
   ralloc_free(v);
   ir3_shader_destroy(shader);
}

/* 0046: the lane of a compute thread comes from the hardware. */
static void
case_fiber(struct ir3_compiler *compiler)
{
   nir_builder b = compute_builder(compiler, "subgroup_invocation");
   store_result(&b, nir_load_subgroup_invocation(&b));
   struct ir3_shader *shader = finish_shader(compiler, &b);
   struct ir3_shader_variant *v = compile(compiler, shader);
   if (v) {
      unsigned fiber = count_opc(v, OPC_GETFIBERID);
      printf("fiber: getfiberid=%u\n", fiber);
      check("the lane is read with getfiberid", fiber >= 1);
      ralloc_free(v);
   }
   ir3_shader_destroy(shader);
}

/* 0047: the instruction behind a backward branch is where waiting fibers resume. */
static void
case_loop_exit_jp(struct ir3_compiler *compiler)
{
   nir_builder b = compute_builder(compiler, "scan_at_end_of_if");
   nir_def *id = nir_load_local_invocation_index(&b);
   nir_def *r;
   nir_push_if(&b, nir_ult_imm(&b, id, 40));
   nir_def *scan = nir_inclusive_scan(&b, id, .reduction_op = nir_op_iadd);
   nir_push_else(&b, NULL);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_pop_if(&b, NULL);
   r = nir_if_phi(&b, scan, zero);
   store_result(&b, r);
   struct ir3_shader *shader = finish_shader(compiler, &b);
   struct ir3_shader_variant *v = compile(compiler, shader);
   if (v) {
      unsigned backward = 0, missing = 0;
      struct ir3_instruction *prev = NULL;
      foreach_block (block, &v->ir->block_list) {
         foreach_instr (instr, &block->instr_list) {
            if (prev) {
               struct ir3_block *target = prev->cat0.target;
               struct ir3_instruction *first =
                  list_is_empty(&target->instr_list) ? NULL :
                  list_first_entry(&target->instr_list, struct ir3_instruction, node);
               if (first && first->ip <= prev->ip) {
                  backward++;
                  if (!(instr->flags & IR3_INSTR_JP)) {
                     missing++;
                     printf("no (jp) behind the backward branch at ip %u\n", prev->ip);
                  }
               }
            }
            prev = is_flow(instr) && instr->cat0.target ? instr : NULL;
         }
      }
      printf("loop-exit-jp: backward branches=%u without (jp) behind=%u\n", backward, missing);
      check("the scan loop branches backwards", backward >= 1);
      check("every backward branch is followed by (jp)", missing == 0);
      ralloc_free(v);
   }
   ir3_shader_destroy(shader);
}

static const struct {
   const char *name;
   void (*run)(struct ir3_compiler *compiler);
} cases[] = {
   {"last-use", case_last_use},
   {"fail-compile", case_fail_compile},
   {"fail-infinite-loop", case_fail_infinite_loop},
   {"fail-max-waves", case_fail_max_waves},
   {"samgq", case_samgq},
   {"ubo64", case_ubo64},
   {"phi64", case_phi64},
   {"fiber", case_fiber},
   {"loop-exit-jp", case_loop_exit_jp},
};

int
main(int argc, char **argv)
{
   if (argc != 2) {
      fprintf(stderr, "usage: %s <case>\n", argv[0]);
      return 2;
   }
   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      if (strcmp(argv[1], cases[i].name))
         continue;
      glsl_type_singleton_init_or_ref();
      struct ir3_compiler *compiler = a830();
      cases[i].run(compiler);
      ir3_compiler_destroy(compiler);
      glsl_type_singleton_decref();
      printf("%s failures=%u\n", argv[1], failures);
      return failures ? 1 : 0;
   }
   fprintf(stderr, "unknown case %s\n", argv[1]);
   return 2;
}
