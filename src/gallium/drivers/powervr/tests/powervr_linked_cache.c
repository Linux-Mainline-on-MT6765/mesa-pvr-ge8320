/* Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

/* Compile/link real GLSL and NIR against a mock screen and pre-mapped USC
 * pool. Count accepted native hits and actual compiler calls separately.
 */
#include <stdio.h>
#include <unistd.h>
#include "common/pvr_device_info.h"
#include "hwdef/rogue_hw_defs.h"
#include "nir/nir_builder.h"
#include "glapi/glapi/gen/api_exec_decl.h"
#include "main/context.h"
#include "main/shaderobj.h"
#include "main/shader_types.h"
#include "state_tracker/st_context.h"
#include "state_tracker/st_program.h"
#include "powervr_context.h"
#include "powervr_disk_cache.h"
#include "powervr_sampler.h"
#include "powervr_screen.h"
#include "powervr_state.h"
#include "util/hash_table.h"
#include "util/u_inlines.h"
#include "util/u_upload_mgr.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
#define WRAP(name) extern __typeof__(name) __wrap_##name, __real_##name

static struct pvr_device_info dev;
static struct pvr_device_runtime_info runtime = { .cdm_max_local_mem_size_regs = 4096 };
static unsigned backend, hits, compiles, installs, processes, branches;
static unsigned fail_upload;
static unsigned install_rejects, ra_failures, oversized_edits;
static unsigned limits[8];
static bool inject_ra_failure, oversized_layout;
static uint64_t base;
static struct mesa_blake3 witness;
static cache_key ids[2];

WRAP(pvr_drm_info);
const struct pvr_device_info *__wrap_pvr_drm_info(const struct pvr_drm *drm)
{
   return &dev;
}
WRAP(pvr_drm_runtime);
const struct pvr_device_runtime_info *__wrap_pvr_drm_runtime(const struct pvr_drm *drm)
{
   return &runtime;
}
WRAP(pvr_drm_vma_addr);
pvr_dev_addr_t __wrap_pvr_drm_vma_addr(const struct pvr_drm_vma *vma)
{
   return PVR_DEV_ADDR(base);
}

WRAP(pco_process_ir_checked);
bool __wrap_pco_process_ir_checked(pco_ctx *ctx, pco_shader *shader, unsigned limit)
{
   processes++;
   if (processes <= ARRAY_SIZE(limits))
      limits[processes - 1] = limit;
   if (inject_ra_failure && !limit) {
      ra_failures++;
      return false;
   }
   return __real_pco_process_ir_checked(ctx, shader, limit);
}

WRAP(powervr_compile_artifact);
enum powervr_compile_status
__wrap_powervr_compile_artifact(struct powervr_screen *s,
                                const struct powervr_link *link,
                                bool disable_preamble,
                                struct powervr_artifact **out)
{
   compiles++;
   const enum powervr_compile_status status =
      __real_powervr_compile_artifact(s, link, disable_preamble, out);
   if (oversized_layout && status == POWERVR_COMPILE_OK &&
       (*out)->data[1].common.uses.preamble && !oversized_edits) {
      (*out)->data[1].common.shareds = ROGUE_MAX_PIXEL_SHARED_REGISTERS + 1;
      oversized_edits++;
   }
   return status;
}

#ifdef ENABLE_SHADER_CACHE
static const void *roundtrip;

WRAP(disk_cache_put_nocopy);
void __wrap_disk_cache_put_nocopy(struct disk_cache *cache, const cache_key id,
                                  void *data, size_t size,
                                  struct cache_item_metadata *metadata)
{
   if (roundtrip) {
      const uint8_t *original = roundtrip;
      uint32_t length;
      memcpy(&length, original + 12, sizeof(length));
      CHECK(size == util_le32_to_cpu(length) && !memcmp(original, data, size));
      roundtrip = NULL;
      free(data);
   } else {
      __real_disk_cache_put_nocopy(cache, id, data, size, metadata);
   }
}
#endif

WRAP(powervr_disk_load);
struct powervr_artifact *
__wrap_powervr_disk_load(struct powervr_screen *s, const struct powervr_link *link,
                          const cache_key id, void **blob)
{
   backend++;
   memcpy(ids[!!link->stages[2]], id, CACHE_KEY_SIZE);
   struct powervr_artifact *a = __real_powervr_disk_load(s, link, id, blob);
   hits += !!a;
#ifdef ENABLE_SHADER_CACHE
   if (a) {
      roundtrip = *blob;
      powervr_disk_store(s, link, id, a);
      CHECK(!roundtrip);
   }
#endif
   return a;
}

WRAP(powervr_pool_upload_usc);
bool __wrap_powervr_pool_upload_usc(struct powervr_pool *pool, const void *code,
                                    uint64_t size, struct powervr_pool_alloc *out)
{
   if (fail_upload && !--fail_upload)
      return false;
   return __real_powervr_pool_upload_usc(pool, code, size, out);
}

WRAP(powervr_install_artifact);
struct powervr_variant *
__wrap_powervr_install_artifact(struct powervr_screen *s,
                                const struct powervr_variant_key *key,
                                struct powervr_artifact *a)
{
   struct powervr_variant *v = __real_powervr_install_artifact(s, key, a);
   if (!v) {
      install_rejects++;
      return NULL;
   }
   installs++;
   if (a->code[1]) {
      blake3_hash id;
      _mesa_blake3_compute(a->code[1], a->bytes[1], id);
      CHECK(v->fs_bytes && v->fs_bytes == a->bytes[1] &&
            v->fs_entry == a->data[1].common.entry_offset &&
            !memcmp(v->fs_id, id, BLAKE3_OUT_LEN));
   }
   struct powervr_pool_alloc *uploads[] = { &v->vs_usc, &v->fs_usc, &v->cs_usc };
   for (unsigned i = 0; i < 3; i++) {
      if (!a->bytes[i])
         continue;
      const uint8_t *map = uploads[i]->map;
      unsigned n = a->bytes[i];
      CHECK(uploads[i]->dev_addr.addr == base + uploads[i]->offset);
      CHECK(!memcmp(map, a->code[i], n));
      CHECK(!memcmp(map + n, (uint8_t[32]){ 0 }, 32));
      _mesa_blake3_update(&witness, map, n);
      for (unsigned j = 0; j + 2 < n;) {
         if ((map[j + 1] & 128) && (map[j + 2] & 126) == 96)
            branches++;
         j += (map[j] & 15) ? (map[j] & 15) * 2 : 32;
      }
   }
   return v;
}

static nir_def *
scratch_roundtrip(nir_builder *b, nir_def *value)
{
   b->shader->scratch_size = 16;
   nir_def *offset = nir_imm_int(b, 12);
   nir_store_scratch(b, value, offset, .align_mul = 4, .write_mask = 1);
   return nir_load_scratch(b, 1, 32, offset, .align_mul = 4);
}

static nir_shader *
make_shader(struct powervr_screen *screen, mesa_shader_stage stage, unsigned seed,
            bool depth, bool direct_tex, bool scratch, unsigned num_ubos,
            bool sample_pos)
{
   nir_builder b = nir_builder_init_simple_shader(stage, screen->base.nir_options[stage],
                                                  "fixture %u", seed);
   nir_shader *nir = b.shader;
   nir->info.internal = false;
   memset(nir->info.source_blake3, seed, sizeof(nir->info.source_blake3));
   nir_def *zero = nir_imm_int(&b, 0);
   if (stage == MESA_SHADER_VERTEX) {
      nir_def *attr = nir_load_input(&b, 4, 32, zero, .dest_type = nir_type_float32,
         .io_semantics = { .location = VERT_ATTRIB_GENERIC0, .num_slots = 1 });
      if (scratch)
         attr = nir_fadd(&b, attr, scratch_roundtrip(&b, nir_channel(&b, attr, 0)));
      if (num_ubos) {
         nir_def *uniform = nir_load_ubo(&b, 4, 32, zero, zero, .align_mul = 16, .range = 16);
         attr = nir_fadd(&b, attr, nir_fmul(&b, uniform, uniform));
         nir->info.num_ubos = num_ubos;
      }
      nir_store_output(&b, attr, zero, .src_type = nir_type_float32,
         .io_semantics = { .location = VARYING_SLOT_POS, .num_slots = 1 });
      if (direct_tex) {
         nir_tex_instr *tex = nir_tex_instr_create(nir, 2);
         tex->op = nir_texop_txl;
         tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
         tex->dest_type = nir_type_float32;
         tex->coord_components = 2;
         tex->texture_index = tex->sampler_index = 2;
         tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(&b, attr, 2));
         tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(&b, 0));
         nir_def_init(&tex->instr, &tex->def, 4, 32);
         nir_builder_instr_insert(&b, &tex->instr);
         attr = &tex->def;
      }
      nir_store_output(&b, attr, zero, .base = 1, .src_type = nir_type_float32,
         .io_semantics = { .location = VARYING_SLOT_VAR0, .num_slots = 1 },
         .io_xfb = { .out = { { .num_components = 4 } } });
      nir->info.xfb_stride[0] = 4;
      nir->info.io_lowered = true;
      nir_gather_xfb_info_from_intrinsics(nir);
   } else if (stage == MESA_SHADER_FRAGMENT) {
      nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
      nir_def *val = nir_load_interpolated_input(&b, 4, 32, bary, zero,
         .dest_type = nir_type_float32,
         .io_semantics = { .location = VARYING_SLOT_VAR0, .num_slots = 1 });
      nir_tex_instr *tex = nir_tex_instr_create(nir, 1);
      tex->op = nir_texop_tex;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->dest_type = nir_type_float32;
      tex->coord_components = 2;
      tex->texture_index = 2;
      tex->sampler_index = direct_tex ? 2 : 1;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(&b, val, 2));
      nir_def_init(&tex->instr, &tex->def, 4, 32);
      nir_builder_instr_insert(&b, &tex->instr);
      nir_def *uniform = nir_load_ubo(&b, 4, 32, zero, zero, .align_mul = 16, .range = 16);
      nir_def *block = num_ubos == 1 ? uniform :
         nir_load_ubo(&b, 4, 32, nir_imm_int(&b, 1), nir_imm_int(&b, 16368),
                      .align_mul = 16, .range_base = 16368, .range = 16);
      nir_def *color = nir_fadd(&b, &tex->def, nir_fmul(&b, block, uniform));
      if (sample_pos)
         color = nir_fadd(&b, color, nir_channel(&b, nir_load_sample_pos(&b), 0));
      if (scratch)
         color = nir_fadd(&b, color, scratch_roundtrip(&b, nir_channel(&b, val, 0)));
      nir_store_output(&b, color, zero, .src_type = nir_type_float32,
         .io_semantics = { .location = FRAG_RESULT_DATA0, .num_slots = 1 });
      if (depth)
         nir_store_output(&b, nir_channel(&b, val, 0), zero, .src_type = nir_type_float32,
            .io_semantics = { .location = FRAG_RESULT_DEPTH, .num_slots = 1 });
      nir->info.num_ubos = num_ubos;
      nir->info.io_lowered = true;
   } else {
      nir->info.workgroup_size[0] = 8;
      nir->info.shared_size = 32;
      nir_def *lid = nir_load_local_invocation_index(&b);
      nir_def *offset = nir_imul_imm(&b, lid, 4);
      nir_def *val = nir_load_shared(&b, 1, 32, offset, .align_mul = 4);
      if (scratch)
         val = scratch_roundtrip(&b, val);
      nir_push_if(&b, nir_ine_imm(&b, val, 0));
      nir_store_ssbo(&b, lid, zero, offset, .align_mul = 4);
      nir_variable *image = nir_variable_create(nir, nir_var_image,
         glsl_image_type(GLSL_SAMPLER_DIM_2D, false, GLSL_TYPE_UINT), "fixture image");
      image->data.driver_location = 2;
      image->data.image.format = PIPE_FORMAT_R32_UINT;
      nir_image_deref_store(&b, &nir_build_deref_var(&b, image)->def,
         nir_vec4(&b, lid, zero, zero, zero), nir_undef(&b, 1, 32),
         nir_vec4(&b, val, zero, zero, zero), zero,
         .image_dim = GLSL_SAMPLER_DIM_2D, .format = PIPE_FORMAT_R32_UINT,
         .src_type = nir_type_uint32);
      nir_pop_if(&b, NULL);
   }
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   return nir;
}

static bool
mock_format_supported(struct pipe_screen *screen, enum pipe_format format,
                      enum pipe_texture_target target, unsigned samples,
                      unsigned storage_samples, unsigned bind)
{
   return true;
}

static void
link_glsl(struct powervr_context *ctx, bool warm)
{
   struct pipe_screen *screen = &ctx->screen->base;
   struct pipe_context *p = &ctx->base;
   struct pipe_caps *caps = (struct pipe_caps *)&screen->caps;
   caps->glsl_feature_level = 130;
   caps->essl_feature_level = 300;
   caps->max_texture_2d_size = 4096;
   caps->max_texture_cube_levels = 13;
   caps->max_render_targets = 4;
   caps->max_viewports = 1;
   caps->npot_textures = true;
   screen->is_format_supported = mock_format_supported;
   const mesa_shader_stage stages[] = { MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT };
   for (unsigned j = 0; j < ARRAY_SIZE(stages); j++) {
      const mesa_shader_stage i = stages[j];
      struct pipe_shader_caps *sc = (struct pipe_shader_caps *)&screen->shader_caps[i];
      sc->max_instructions = 16384;
      sc->max_inputs = sc->max_outputs = 16;
      sc->max_const_buffer0_size = 16384;
      sc->max_const_buffers = 16;
      sc->max_texture_samplers = sc->max_sampler_views = 16;
      sc->supported_irs = 1 << PIPE_SHADER_IR_NIR;
   }
   p->screen = screen;
   p->stream_uploader = p->const_uploader = u_upload_create_default(p);
   struct st_context *st = st_create_context(API_OPENGLES2, p, NULL, NULL,
                                              &(struct st_config_options){0},
                                              false, false);
   CHECK(st && _mesa_make_current(st->ctx, NULL, NULL));
   /* The cold program preserves these I/O names while deserialized NIR
    * falls back to slot names. That must not affect its native cache key.
    */
   const char *vs_src = "attribute vec4 pos; varying vec2 uv; uniform mat4 m;"
                        "void main() { gl_Position = m * pos; uv = pos.xy; }";
   const char *fs_src = "precision mediump float; varying vec2 uv; uniform sampler2D s;"
                        "void main() { gl_FragColor = texture2D(s, uv) * 0.75; }";
   const GLuint vs = _mesa_CreateShader(GL_VERTEX_SHADER);
   const GLuint fs = _mesa_CreateShader(GL_FRAGMENT_SHADER);
   _mesa_ShaderSource(vs, 1, &vs_src, NULL);
   _mesa_ShaderSource(fs, 1, &fs_src, NULL);
   _mesa_CompileShader(vs);
   _mesa_CompileShader(fs);
   const GLuint id = _mesa_CreateProgram();
   _mesa_AttachShader(id, vs);
   _mesa_AttachShader(id, fs);
   _mesa_LinkProgram(id);
   struct gl_shader_program *prog = _mesa_lookup_shader_program(st->ctx, id);
   CHECK(prog && prog->data->LinkStatus == (warm ? LINKING_SKIPPED : LINKING_SUCCESS));
   ctx->vs = prog->_LinkedShaders[MESA_SHADER_VERTEX]->Program->variants->driver_shader;
   ctx->fs = prog->_LinkedShaders[MESA_SHADER_FRAGMENT]->Program->variants->driver_shader;
}

/* gl_InstanceID must reach the backend as the zero-based hardware ID, without
 * the base instance that the API adds to instanced attributes only.
 */
static void
check_instance_id(struct powervr_screen *s)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX,
      s->base.nir_options[MESA_SHADER_VERTEX], "instance id");
   nir_variable *id = nir_create_variable_with_location(
      b.shader, nir_var_system_value, SYSTEM_VALUE_INSTANCE_ID, glsl_int_type());
   nir_variable *pos = nir_create_variable_with_location(
      b.shader, nir_var_shader_out, VARYING_SLOT_POS, glsl_vec4_type());
   nir_store_var(&b, pos, nir_vec4(&b, nir_i2f32(&b, nir_load_var(&b, id)),
                                   nir_imm_float(&b, 0), nir_imm_float(&b, 0),
                                   nir_imm_float(&b, 1)), 0xf);
   nir_lower_system_values(b.shader);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
   CHECK(BITSET_TEST(b.shader->info.system_values_read, SYSTEM_VALUE_INSTANCE_ID));
   CHECK(!BITSET_TEST(b.shader->info.system_values_read, SYSTEM_VALUE_BASE_INSTANCE));
   ralloc_free(b.shader);

   /* The hardware ID has no base, so no pass may assume that it does. */
   CHECK(!s->base.nir_options[MESA_SHADER_VERTEX]->instance_id_includes_base_index);
}

int main(int argc, char **argv)
{
   setenv("PVR_TB_DIAG", "1", 1);
   const char *mode = argc > 1 ? argv[1] : "off";
   const bool scratch = !strncmp(mode, "scratch", 7);
   const bool preamble_vs = !strcmp(mode, "preamble-vs");
   const bool preamble_msaa = !strcmp(mode, "preamble-msaa");
   const bool preamble_cb0 = !strcmp(mode, "preamble-cb0") || preamble_msaa;
   const bool preamble = !strcmp(mode, "preamble") || preamble_cb0;
   const bool preamble_fallback_ra = !strcmp(mode, "preamble-fallback-ra");
   const bool preamble_fallback_layout =
      !strcmp(mode, "preamble-fallback-layout");
   const bool preamble_fallback = preamble_fallback_ra ||
                                 preamble_fallback_layout;
   const bool disabled = !strcmp(mode, "scratch") || !strcmp(mode, "off") ||
                         preamble || preamble_vs || preamble_fallback;
   const bool changed = !strcmp(mode, "changed");
   const bool new_format = !strcmp(mode, "format");
   const bool address = !strcmp(mode, "address");
   const bool new_size = !strcmp(mode, "size");
   const bool depth = strcmp(mode, "no-depth") != 0;
   const bool varyings = !strcmp(mode, "varyings");
   const bool retry = !strcmp(mode, "retry");
   const bool truncate = !strcmp(mode, "truncate");
   const bool badslot = !strcmp(mode, "badslot");
   const bool tex = !strncmp(mode, "tex-", 4);
   const bool tex_vs = !strncmp(mode, "tex-vs-", 7);
   const mesa_shader_stage tex_stage = tex_vs ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
   const bool prove = tex && !tex_vs;
   const bool image_bit = tex && (strstr(mode, "-10") || strstr(mode, "-11"));
   const bool sampler_bit = tex && (strstr(mode, "-01") || strstr(mode, "-11"));
   const bool disabled_ops = !strcmp(mode, "disabled-ops");
   const bool warm = !strcmp(mode, "warm") || !strcmp(mode, "alias") || disabled_ops ||
                     truncate || badslot || ((tex || scratch) && strstr(mode, "-warm"));
   const bool corrupt = !strcmp(mode, "corrupt");
   unsigned seed = getpid();
   base = UINT64_C(0x100000000) + ((uint64_t)seed << 16);
   _mesa_blake3_init(&witness);
   struct powervr_screen *s = rzalloc(NULL, struct powervr_screen);
   CHECK(s && !pvr_device_info_init(&dev, PVR_BVNC_PACK(22, 87, 104, 18)));
   CHECK(powervr_screen_programs_init(s));
   check_instance_id(s);
   ((struct pipe_caps *)&s->base.caps)->max_varyings = varyings ? 15 : 16;
   struct pipe_compute_caps *caps = (struct pipe_compute_caps *)&s->base.compute_caps;
   caps->max_block_size[0] = caps->max_block_size[1] = 128;
   caps->max_block_size[2] = 64;
   caps->max_threads_per_block = 128;
   caps->max_local_size = 16384;
   powervr_disk_init(s);
   struct disk_cache *cache = s->base.get_disk_shader_cache
                                 ? s->base.get_disk_shader_cache(&s->base) : NULL;
   CHECK(disabled == !cache);
   static uint8_t map[1 << 20];
   memset(map, 0xab, sizeof(map));
   powervr_pool_init(&s->usc_pool, s, DRM_PVR_HEAP_USC_CODE, sizeof(map), 64);
   struct powervr_pool_block block = {
      .pool = &s->usc_pool,
      .mem = { .map = map, .addr = PVR_DEV_ADDR(base) },
      .size = sizeof(map),
   };
   list_addtail(&block.link, &s->usc_pool.blocks);
   struct powervr_framebuffer_state fb = { .nr_atts = 1 };
   fb.base.samples = preamble_msaa ? 4 : 0;
   fb.att[0].format = new_format ? PIPE_FORMAT_B8G8R8A8_UNORM :
                      !strcmp(mode, "alias") ? PIPE_FORMAT_R8G8B8X8_UNORM :
                                              PIPE_FORMAT_R8G8B8A8_UNORM;
   powervr_fb_add_color_slot(&fb, 0, &dev);
   struct powervr_blend_state blend = { 0 };
   blend.base.alpha_to_coverage = preamble_msaa;
   blend.base.rt[0].colormask = changed ? 3 : 7;
   if (disabled_ops) {
      blend.base.rt[0].rgb_func = PIPE_BLEND_REVERSE_SUBTRACT;
      blend.base.rt[0].alpha_func = PIPE_BLEND_REVERSE_SUBTRACT;
      blend.base.rt[0].rgb_src_factor = PIPE_BLENDFACTOR_CONST_ALPHA;
      blend.base.rt[0].alpha_dst_factor = PIPE_BLENDFACTOR_CONST_ALPHA;
      blend.base.logicop_func = PIPE_LOGICOP_XOR;
   }
   struct powervr_vertex_elements_state elems = { .count = 1 };
   elems.elements[0].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
   struct powervr_context ctx = { .screen = s, .fb = &fb, .blend = &blend, .velems = &elems };
   const uint32_t cb0[8] = { seed };
   struct pipe_resource resource = { 0 };
   ctx.stage[MESA_SHADER_FRAGMENT].const_bufs[0] = (struct pipe_constant_buffer){
      .buffer_size = new_size ? sizeof(cb0) : 16,
      .user_buffer = address ? NULL : cb0,
      .buffer = address ? &resource : NULL,
   };
   if (preamble_vs)
      ctx.stage[MESA_SHADER_VERTEX].const_bufs[0] = ctx.stage[MESA_SHADER_FRAGMENT].const_bufs[0];
   struct pipe_context *p = &ctx.base;
   powervr_shader_context_init(p);
   if (!strncmp(mode, "gl-", 3)) {
      const bool gl_warm = !strcmp(mode, "gl-warm");
      link_glsl(&ctx, gl_warm);
      elems.elements[0].src_format = PIPE_FORMAT_R32G32B32_FLOAT;
      struct powervr_variant *gfx = powervr_variant_get(&ctx, ctx.vs, ctx.fs, false);
      CHECK(gfx && gfx->vs_data.vs.attribs[VERT_ATTRIB_GENERIC0].count == 3);
      CHECK(hits == gl_warm && compiles == !gl_warm);
      powervr_variant_unref(&ctx, gfx);

      /* One premultiplied blend, toggling only alpha-to-one. The two
       * binaries must stay distinct in both the L1 and the disk cache.
       */
      blend.base.rt[0] = (struct pipe_rt_blend_state){
         .colormask = PIPE_MASK_RGBA, .blend_enable = true,
         .rgb_func = PIPE_BLEND_ADD, .alpha_func = PIPE_BLEND_ADD,
         .rgb_src_factor = PIPE_BLENDFACTOR_ONE, .alpha_src_factor = PIPE_BLENDFACTOR_ONE,
         .rgb_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
         .alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
      };
      struct powervr_variant *off = powervr_variant_get(&ctx, ctx.vs, ctx.fs, false);
      CHECK(off && off->key.fs_no_alpha_to_one && off->fs_data.fs.uses.fbfetch);
      blend.base.alpha_to_one = true;
      struct powervr_variant *on = powervr_variant_get(&ctx, ctx.vs, ctx.fs, false);
      CHECK(on && !on->key.fs_no_alpha_to_one && on->fs_data.fs.uses.fbfetch);
      CHECK(memcmp(off->fs_id, on->fs_id, BLAKE3_OUT_LEN));
      blend.base.alpha_to_one = false;
      gfx = powervr_variant_get(&ctx, ctx.vs, ctx.fs, false);
      CHECK(gfx == off);
      powervr_variant_unref(&ctx, gfx);
      powervr_variant_unref(&ctx, on);
      powervr_variant_unref(&ctx, off);
      printf("%s hits=%u compile=%u\n", mode, hits, compiles);
      CHECK(hits == (gl_warm ? 3 : 0) && compiles == (gl_warm ? 0 : 3));
      return 0;
   }
   struct pipe_shader_state state = { .type = PIPE_SHADER_IR_NIR };
   state.ir.nir = make_shader(s, MESA_SHADER_VERTEX, seed, depth, tex_vs, scratch,
                             preamble_vs ? 1 : 0, false);
   ctx.vs = p->create_vs_state(p, &state);
   state.ir.nir = make_shader(s, MESA_SHADER_FRAGMENT, seed, depth, tex, scratch,
                             preamble_cb0 ? 1 : (preamble || preamble_fallback) ? 2 : 0,
                             preamble_msaa);
   ctx.fs = p->create_fs_state(p, &state);
   struct pipe_compute_state cs = { .prog = make_shader(s, MESA_SHADER_COMPUTE, seed, depth, tex, scratch, 0, false) };
   ctx.cs = p->create_compute_state(p, &cs);
   CHECK(ctx.vs && ctx.fs && ctx.cs);
   ctx.vs->serial += seed;
   ctx.fs->serial += seed;
   ctx.cs->serial += seed;
   struct pipe_resource real_tex = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_R8G8B8A8_UNORM,
   };
   struct powervr_sampler_view view = { .base = {
      .context = p, .texture = &real_tex, .target = PIPE_TEXTURE_2D,
      .format = PIPE_FORMAT_R8G8B8A8_UNORM,
   } };
   struct powervr_sampler_state sampler = { 0 };
   if (tex) {
      const struct powervr_shader_state *shader = tex_vs ? ctx.vs : ctx.fs;
      CHECK(shader->filtered_units == (prove ? BITFIELD_BIT(2) : 0));
      pipe_reference_init(&view.base.reference, 1);
      view.meta[PCO_IMAGE_META_PCK_INFO] = image_bit ? PCO_GE8320_TEX_FIXUP : 0;
      sampler.meta[PCO_SAMPLER_META_COMPARE_OP] = sampler_bit ? PCO_GE8320_TEX_FIXUP : 0;
      powervr_sampler_init(p);
      ctx.draw_dirty = 0;
      p->set_sampler_views(p, tex_stage, 2, 1, 0,
                            (struct pipe_sampler_view *[]){ &view.base });
      CHECK(!!(ctx.draw_dirty & POWERVR_DIRTY_KEY) == prove);
      ctx.draw_dirty = 0;
      p->bind_sampler_states(p, tex_stage, 2, 1, (void *[]){ &sampler });
      CHECK(!!(ctx.draw_dirty & POWERVR_DIRTY_KEY) == prove);
   }
   if (retry)
      fail_upload = 2;
   inject_ra_failure = preamble_fallback_ra;
   oversized_layout = preamble_fallback_layout;
   struct powervr_variant *gfx = powervr_variant_get(&ctx, ctx.vs, ctx.fs, true);
   CHECK(gfx && gfx->fs_data.fs.uses.depth_feedback == depth && gfx->fs_data.fs.uses.fbfetch);
   if (preamble) {
      CHECK(gfx->fs_data.common.uses.preamble &&
            !gfx->vs_data.common.uses.preamble &&
            !gfx->cs_data.common.uses.preamble);
      CHECK(gfx->fs_data.common.preamble.count &&
            (preamble_cb0 || gfx->fs_data.common.preamble_temps) &&
            gfx->fs_data.common.entry_offset != gfx->fs_data.common.preamble_offset);
      CHECK(!gfx->fs_data.common.scratch && !gfx->fs_data.common.spilled_temps);
      if (preamble_msaa) {
         CHECK(!gfx->key.fs_1x_no_a2c && !gfx->key.fs_no_alpha_to_one);
         CHECK(gfx->fs_data.fs.sample_locations.count == 2);
      }
   } else if (preamble_fallback) {
      CHECK(!gfx->fs_data.common.uses.preamble);
      CHECK(ra_failures == (preamble_fallback_ra ? 1 : 0));
      CHECK(oversized_edits == (preamble_fallback_layout ? 1 : 0));
      CHECK(install_rejects == (preamble_fallback_layout ? 1 : 0));
      CHECK(limits[1] == 0);
      CHECK(limits[3] == ROGUE_MAX_PIXEL_SHARED_REGISTERS);
   } else {
      CHECK(!gfx->fs_data.common.uses.preamble);
   }
   CHECK(gfx->vs_data.common.uses.preamble == preamble_vs);
   if (preamble_vs) {
      const pco_common_data *c = &gfx->vs_data.common;
      CHECK(c->preamble.count && c->entry_offset != c->preamble_offset);
      CHECK(!c->scratch && !c->spilled_temps);
   }
   const bool skipped = prove && !(image_bit && sampler_bit);
   CHECK(!!gfx->key.fs_skip_filtered == skipped);
   const pco_descriptor_set_data *sets = gfx->fs_data.common.desc_sets;
   CHECK(sets[0].used && sets[0].bindings[0].ubo_range_checked == address);
   CHECK(sets[0].bindings[0].is_inline_ubo == !address);
   CHECK(sets[0].bindings[1].used == !preamble_cb0 && sets[0].range.count < 128);
   CHECK(sets[2].used && sets[2].bindings[2].range.count == 12 &&
         sets[2].bindings[POWERVR_MAX_TEXTURE_UNITS + (tex ? 2 : 1)].range.count == 16);
   CHECK(gfx->vs_data.vs.xfb_info && gfx->vs_data.vs.xfb_info->output_count == 1);
   CHECK(gfx->fs_rt_mask == 1 && gfx->fs_data.fs.blend_opts.rt[0].colormask == blend.base.rt[0].colormask);
   CHECK(gfx->fs_data.fs.varyings[VARYING_SLOT_VAR0].count);
   struct powervr_variant *compute = powervr_compute_variant_get(&ctx, ctx.cs);
   CHECK(compute && compute->cs_data.common.desc_sets[1].used);
   const pco_common_data *stages[] = {
      &gfx->vs_data.common, &gfx->fs_data.common, &compute->cs_data.common,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(stages); i++) {
      const pco_common_data *common = stages[i];
      CHECK(!common->spill_info.count && !common->spilled_temps);
      CHECK(common->scratch == (scratch ? 16 : 0));
      CHECK(common->scratch_info.count == (scratch ? 3 : 0));
      if (scratch)
         CHECK(common->scratch_info.start + 3 == common->shareds);
   }
   CHECK(compute->cs_data.common.native_image_mask == BITFIELD_BIT(2) &&
         compute->cs_data.common.desc_sets[3].range.count == 36);
   CHECK(compute->cs_data.cs.shmem.count == 8 && !compute->cs_data.cs.global_shmem);
   CHECK(powervr_compute_variant_get(&ctx, ctx.cs) == compute);
   powervr_variant_unref(&ctx, compute);
   const unsigned settled = compiles;
   CHECK(powervr_variant_get(&ctx, ctx.vs, ctx.fs, true) == gfx);
   if (preamble_fallback)
      CHECK(compiles == settled);
   powervr_variant_unref(&ctx, gfx);
   CHECK(_mesa_hash_table_num_entries(s->programs) == 2);
   blake3_hash digest;
   char hex[BLAKE3_OUT_LEN * 2 + 1];
   _mesa_blake3_final(&witness, digest);
   _mesa_blake3_format(hex, digest);
   printf("%s pid=%u L1=2 backend=%u hits=%u compile=%u stages=%u installs=%u branches=%u USC=%s\n",
          mode, seed, backend, hits, compiles, processes, installs, branches, hex);
   fflush(stdout);
   CHECK(installs == 2 && backend == (disabled ? 0 : 2));
   const bool gfx_miss = changed || new_format || address || new_size || !depth ||
                         corrupt || (tex && !warm && image_bit && sampler_bit);
   CHECK(hits == (warm || retry ? 2 : gfx_miss ? 1 : 0));
   CHECK(compiles == (warm ? 0 : retry || gfx_miss ? 1 :
                      preamble_fallback ? 3 : 2));
   CHECK(processes == (warm ? 0 : retry || gfx_miss ? 2 :
                       preamble_fallback ? 5 : 3));
#ifdef ENABLE_SHADER_CACHE
   if (!strcmp(mode, "exit-cold")) {
      CHECK(cache);
      /* Leave more writes queued than can finish before main returns.
       * The next process checks every entry, including the native shaders.
       */
      static uint8_t payload[64 * 1024];
      for (unsigned i = 0; i < 128; i++) {
         cache_key id;
         payload[0] = i;
         disk_cache_compute_key(cache, payload, sizeof(payload), id);
         disk_cache_put(cache, id, payload, sizeof(payload), NULL);
      }
      return 0;
   }
   if (cache) {
      disk_cache_wait_for_idle(cache);
      for (unsigned i = 0; i < 2; i++) {
         size_t size;
         uint8_t *blob = disk_cache_get(cache, ids[i], &size);
         CHECK(blob && size > 100 && !memcmp(blob, "PVGL", 4));
         if (!i && (truncate || badslot)) {
            if (badslot) {
               /* First slot length: exactly its header, no room for metadata.
                * Keep the digest valid so the decoder reaches the bad slot. */
               const unsigned digest_offset = 24 + CACHE_KEY_SIZE;
               const unsigned header = digest_offset + BLAKE3_OUT_LEN;
               memcpy(blob + header, (uint8_t[]){16, 0, 0, 0}, 4);
               _mesa_blake3_compute(blob + header, size - header, blob + digest_offset);
            }
            disk_cache_remove(cache, ids[i]);
            disk_cache_put(cache, ids[i], blob, size - truncate, NULL);
         }
         free(blob);
      }
      disk_cache_wait_for_idle(cache);
   }
#endif
   if (tex) {
      ctx.draw_dirty = 0;
      p->set_sampler_views(p, tex_stage, 2, 0, 1, NULL);
      CHECK(!!(ctx.draw_dirty & POWERVR_DIRTY_KEY) == prove);
      CHECK(!ctx.sampler_views[tex_stage][2]);
      ctx.draw_dirty = 0;
      p->bind_sampler_states(p, tex_stage, 2, 1, NULL);
      CHECK(!!(ctx.draw_dirty & POWERVR_DIRTY_KEY) == prove);
   }
   powervr_variant_unref(&ctx, gfx);
   powervr_variant_unref(&ctx, compute);
   p->delete_vs_state(p, ctx.vs);
   p->delete_fs_state(p, ctx.fs);
   p->delete_compute_state(p, ctx.cs);
   powervr_screen_programs_fini(s);
   CHECK(!block.refs);
   list_del(&block.link);
   powervr_pool_fini(&s->usc_pool);
   ralloc_free(s);
   return 0;
}
