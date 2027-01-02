/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

/* Host packing assertions for the GE8320 reference values in the M1.4b
 * hardware sheet. No device access.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/macros.h"
#include "util/os_time.h"
#include "util/ralloc.h"
#include "util/u_math.h"

#include "drm-uapi/dma-buf.h"
#include "drm-uapi/drm_fourcc.h"
#include "frontend/winsys_handle.h"

#include "common/pvr_border.h"
#include "common/pvr_device_info.h"
#include "common/pvr_rogue_render.h"
#include "hwdef/rogue_hw_utils.h"
#define __pvr_address_type pvr_dev_addr_t
#define __pvr_get_address(pvr_dev_addr) (pvr_dev_addr).addr
#define __pvr_make_address(addr_u64) PVR_DEV_ADDR(addr_u64)

#include "csbgen/rogue/cr.h"
#include "csbgen/rogue/ipf.h"
#include "csbgen/rogue/kmd_stream.h"
#include "csbgen/rogue/pbestate.h"
#include "csbgen/rogue/ppp.h"
#include "csbgen/rogue/texstate.h"
#include "csbgen/rogue/vdm.h"

#include "common/pvr_rogue_format.h"
#include "util/format/u_format.h"

#include "powervr_batch.h"
#include "powervr_context.h"
#include "powervr_compute.h"
#include "powervr_pack.h"
#include "powervr_disk_cache.h"
#include "powervr_draw.h"
#include "powervr_fb.h"
#include "powervr_fence.h"
#include "powervr_format.h"
#include "powervr_layout.h"
#include "powervr_nir.h"
#include "powervr_resource.h"
#include "powervr_shader.h"
#include "powervr_ppp.h"
#include "powervr_sampler.h"
#include "powervr_screen.h"
#include "powervr_transfer.h"
#include "powervr_vdm.h"
#include "powervr_xfb.h"
#include "powervr_vs_pds.h"

#include "nir_builder.h"
#include "pco/pco.h"
#include "pco/pco_data.h"
#include "pco/pco_internal.h"
#include "pco/pvr_rogue_usc.h"

#include "pdsc/pdsc.h"
#include "pdsc/pdsc_internal.h"
#include "pdsc/pdsc_isa.h"
#include "pdsc/pdsc_precomp_programs.h"
#include "pds/pvr_pds.h"
#include "pdsc/programs/pdsc_kick_usc.h"

static unsigned failures;

#define CHECK(cond)                                                     \
   do {                                                                 \
      if (!(cond)) {                                                    \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
         failures++;                                                    \
      }                                                                 \
   } while (0)

#define CHECK_EQ(actual, expected)                                           \
   do {                                                                      \
      uint64_t _a = (uint64_t)(actual);                                       \
      uint64_t _e = (uint64_t)(expected);                                     \
      if (_a != _e) {                                                        \
         fprintf(stderr,                                                     \
                 "FAIL %s:%d: %s == 0x%" PRIx64 ", expected 0x%" PRIx64 "\n", \
                 __FILE__,                                                   \
                 __LINE__,                                                   \
                 #actual,                                                    \
                 _a,                                                         \
                 _e);                                                        \
         failures++;                                                         \
      }                                                                      \
   } while (0)

static void
test_rt_geometry(const struct pvr_device_info *info)
{
   struct pvr_rt_mtile_info mtile = { 0 };
   uint64_t stride, size;
   uint64_t tpc_stride;

   pvr_rogue_rt_mtile_info_setup(info, &mtile, 65, 49, 1);

   CHECK_EQ(mtile.num_tiles_x, 5);
   CHECK_EQ(mtile.num_tiles_y, 4);

   /* SIPF v1: 5x4 tiles, 5 bytes per region header, rounded to dwords. */
   CHECK_EQ(pvr_rogue_rt_get_isp_region_size(info, &mtile), 25);

   pvr_rogue_rt_get_region_headers_stride_size(info, &mtile, 1, &stride, &size);
   CHECK_EQ(stride, 128);
   CHECK_EQ(size, 128);

   pvr_rogue_rt_get_tail_ptr_stride_size(info, &mtile, 1, &stride, &tpc_stride);
   CHECK_EQ(stride, 0);
   CHECK_EQ(tpc_stride, 512);

   /* Native allocation pitch for the 65-pixel RGBA8 target. */
   CHECK_EQ(align(65 * 4, 64), 320);

   /* MLIST: 65536 global pages + 48 local pages. */
   CHECK_EQ(pvr_rogue_rt_get_mlist_size(65536ULL * 4096, 48ULL * 4096), 4096);
}

static void
test_pbe(const struct pvr_device_info *info)
{
   const uint64_t addr = 0x123456780ULL;
   uint32_t state[2];
   uint64_t regs[3];
   struct pvr_rogue_pbe_surf_params surf = {
      .addr = addr,
      /* The PBE stride is in pixels: 320-byte native pitch / 4. */
      .stride = 320 / 4,
      .width = 65,
      .height = 49,
      .depth = 1,
      .swizzle = { 0, 1, 2, 3 },
      .pbe_packmode = ROGUE_PBESTATE_PACKMODE_U8U8U8U8,
      .source_format = ROGUE_PBESTATE_SOURCE_FORMAT_8_PER_CHANNEL,
      .mem_layout = PVR_ROGUE_MEMLAYOUT_LINEAR,
      .nr_components = 4,
      .is_normalized = true,
      .gamma = PVR_ROGUE_PBE_GAMMA_NONE,
   };
   struct pvr_rogue_pbe_render_params render = {
      .max_x_clip = 64,
      .max_y_clip = 48,
   };

   pvr_rogue_setup_pbe_state(info, &surf, &render, state, regs);

   CHECK_EQ(state[0], (uint32_t)(addr >> 2));
   CHECK_EQ(state[1], ((uint32_t)((addr >> 34) & 0x3f)) | 0x82000);

   {
      struct ROGUE_PBESTATE_REG_WORD0 reg;

      ROGUE_PBESTATE_REG_WORD0_unpack(&regs[0], &reg);
      CHECK(reg.tilerelative);
      CHECK_EQ(reg.memlayout, ROGUE_PBESTATE_MEMLAYOUT_LINEAR);
      CHECK_EQ(reg.rotation, ROGUE_PBESTATE_ROTATION_TYPE_0_DEG);
      CHECK(!reg.y_flip);
      CHECK_EQ(reg.linestride, 39);
      CHECK_EQ(reg.swiz_chan0, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN0);
      CHECK_EQ(reg.swiz_chan1, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN1);
      CHECK_EQ(reg.swiz_chan2, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN2);
      CHECK_EQ(reg.swiz_chan3, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN3);
   }

   {
      struct ROGUE_PBESTATE_REG_WORD1 reg;

      ROGUE_PBESTATE_REG_WORD1_unpack(&regs[1], &reg);
      CHECK_EQ(reg.maxclip_x, 64);
      CHECK_EQ(reg.maxclip_y, 48);
      CHECK_EQ(reg.minclip_y, 0);
      CHECK_EQ(reg.zslice, 0);
      CHECK_EQ(reg.size_x, 0);
      CHECK_EQ(reg.size_y, 0);
      CHECK_EQ(regs[1], ((uint64_t)64 << 32) | 48);
   }

   CHECK_EQ(regs[2], 0);

   /* BGRA memory order swaps channels 0 and 2. */
   surf.swizzle[0] = 2;
   surf.swizzle[1] = 1;
   surf.swizzle[2] = 0;
   surf.swizzle[3] = 3;
   pvr_rogue_setup_pbe_state(info, &surf, &render, state, regs);

   {
      struct ROGUE_PBESTATE_REG_WORD0 reg;

      ROGUE_PBESTATE_REG_WORD0_unpack(&regs[0], &reg);
      CHECK_EQ(reg.swiz_chan0, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN2);
      CHECK_EQ(reg.swiz_chan1, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN1);
      CHECK_EQ(reg.swiz_chan2, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN0);
      CHECK_EQ(reg.swiz_chan3, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN3);
   }

   /* X8 forces one in the memory alpha lane. */
   surf.swizzle[0] = 0;
   surf.swizzle[1] = 1;
   surf.swizzle[2] = 2;
   surf.swizzle[3] = PIPE_SWIZZLE_1;
   pvr_rogue_setup_pbe_state(info, &surf, &render, state, regs);

   {
      struct ROGUE_PBESTATE_REG_WORD0 reg;

      ROGUE_PBESTATE_REG_WORD0_unpack(&regs[0], &reg);
      CHECK_EQ(reg.swiz_chan3, ROGUE_PBESTATE_SWIZ_ONE);
   }

   /* X8R8G8B8: the constant alpha must land in the unused X lane 0, not
    * overwrite green (lane 1) or blue (lane 3).
    */
   surf.swizzle[0] = 1;
   surf.swizzle[1] = 2;
   surf.swizzle[2] = 3;
   surf.swizzle[3] = PIPE_SWIZZLE_1;
   pvr_rogue_setup_pbe_state(info, &surf, &render, state, regs);

   {
      struct ROGUE_PBESTATE_REG_WORD0 reg;

      ROGUE_PBESTATE_REG_WORD0_unpack(&regs[0], &reg);
      CHECK_EQ(reg.swiz_chan0, ROGUE_PBESTATE_SWIZ_ONE);
      CHECK_EQ(reg.swiz_chan1, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN0);
      CHECK_EQ(reg.swiz_chan2, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN1);
      CHECK_EQ(reg.swiz_chan3, ROGUE_PBESTATE_SWIZ_SOURCE_CHAN2);
   }
}

static void
test_clear_color(void)
{
   union pipe_color_union color = {
      .f = { 1.0f, 0.0f, 0.5f, 1.0f },
   };
   uint32_t packed[4];

   powervr_get_hw_clear_color(PIPE_FORMAT_R8G8B8A8_UNORM, &color, packed);

   /* RGBA accumulation order, regardless of the memory format. */
   CHECK_EQ(packed[0], 0xff8000ff);
   CHECK_EQ(((uint8_t *)packed)[0], 255);
   CHECK_EQ(((uint8_t *)packed)[1], 0);
   CHECK_EQ(((uint8_t *)packed)[2], 128);
   CHECK_EQ(((uint8_t *)packed)[3], 255);

   /* The A1R5G5B5 PBE pack happens after the RGBA8 tile clear. */
   powervr_get_hw_clear_color(PIPE_FORMAT_B5G5R5A1_UNORM, &color, packed);
   CHECK_EQ(packed[0], 0xff8000ff);

   color = (union pipe_color_union){ .ui = { 1, 2, 3, 2 } };
   powervr_get_hw_clear_color(PIPE_FORMAT_R10G10B10A2_UINT, &color, packed);
   CHECK_EQ(packed[0], 0x80300801);
   color.ui[3] = 5;
   powervr_get_hw_clear_color(PIPE_FORMAT_R10G10B10A2_UINT, &color, packed);
   CHECK_EQ(packed[0], 0xc0300801);

   /* The packed clear words must unpack into the ReadPixels UINT32 stage. */
   const uint32_t colors[][4] = { { 755, 658, 183, 2 }, { 786, 131, 835, 1 } };
   const uint32_t words[] = { 0x8b7a4af3, 0x74320f12 };
   for (unsigned i = 0; i < ARRAY_SIZE(words); i++) {
      uint32_t stage[4];
      memcpy(color.ui, colors[i], sizeof(color.ui));
      powervr_get_hw_clear_color(PIPE_FORMAT_R10G10B10A2_UINT, &color, packed);
      CHECK_EQ(packed[0], words[i]);
      util_format_unpack_rgba(PIPE_FORMAT_R10G10B10A2_UINT, stage, packed, 1);
      CHECK(!memcmp(stage, colors[i], sizeof(stage)));
   }

   color = (union pipe_color_union){ .ui = { 256, UINT32_MAX, 42, 0 } };
   powervr_get_hw_clear_color(PIPE_FORMAT_R8G8B8A8_UINT, &color, packed);
   CHECK_EQ(packed[0], 0x002affff);
   color.ui[0] = 65536;
   powervr_get_hw_clear_color(PIPE_FORMAT_R16G16B16A16_UINT, &color, packed);
   CHECK_EQ(packed[0], 0xffffffff);
   CHECK_EQ(packed[1], 42);

   color = (union pipe_color_union){ .i = { -129, 128, -1, 0 } };
   powervr_get_hw_clear_color(PIPE_FORMAT_R8G8B8A8_SINT, &color, packed);
   CHECK_EQ(packed[0], 0x00ff7f80);
   color.i[0] = -32769;
   color.i[1] = 32768;
   powervr_get_hw_clear_color(PIPE_FORMAT_R16G16B16A16_SINT, &color, packed);
   CHECK_EQ(packed[0], 0x7fff8000);
   CHECK_EQ(packed[1], 0x0000ffff);
}

static void
test_integer_clear_shader(const struct pvr_device_info *info)
{
   const struct pvr_device_runtime_info runtime = { 0 };
   pco_ctx *pco = pco_ctx_create(info, &runtime, NULL);
   const struct pvr_clear_rt rt = {
      .format = PIPE_FORMAT_R10G10B10A2_UINT,
      .dwords = 1,
      .colormask = 0xf,
   };
   const union pipe_color_union clamped = { .ui = { 11, 777, 1023, 3 } };
   const union pipe_color_union requested = { .ui = { 11, 777, 1024, 4 } };
   const union pipe_color_union zero = { 0 };
   struct pvr_rogue_usc_binary ref = { 0 }, clear = { 0 }, black = { 0 };

   CHECK(pvr_rogue_uscgen_color_clear(pco, &clamped, &rt, 1, &ref));
   CHECK(pvr_rogue_uscgen_color_clear(pco, &zero, &rt, 1, &black));

   /* The integer inputs have subnormal float bit patterns. The shader must
    * keep their values under FTZ and clamp overflow before packing.
    */
   const unsigned fpstate = util_fpstate_get();
   util_fpstate_set_denorms_to_zero(fpstate);
   const bool ok = pvr_rogue_uscgen_color_clear(pco, &requested, &rt, 1, &clear);
   util_fpstate_set(fpstate);
   CHECK(ok);

   if (ref.shader && clear.shader) {
      CHECK_EQ(clear.code_size_B, ref.code_size_B);
      if (clear.code_size_B == ref.code_size_B)
         CHECK(!memcmp(clear.code, ref.code, ref.code_size_B));
   }
   if (ref.shader && black.shader)
      CHECK(ref.code_size_B != black.code_size_B ||
            memcmp(ref.code, black.code, ref.code_size_B));

   ralloc_free(ref.shader);
   ralloc_free(clear.shader);
   ralloc_free(black.shader);
   ralloc_free(pco);
}

static bool
use_gallium_abi(nir_shader *nir, pco_data *data, void *unused)
{
   return true; /* These fixtures have no descriptors to lower. */
}

static void
test_fragment_feedback(const struct pvr_device_info *info)
{
   enum {
      CF_BLEND = BITFIELD_BIT(0),
      CF_LOGICOP = BITFIELD_BIT(1),
      CF_FETCH = BITFIELD_BIT(2),
      CF_DISCARD = BITFIELD_BIT(3),
      CF_SAMPLE_MASK = BITFIELD_BIT(4),
      CF_DEPTH = BITFIELD_BIT(5),
      CF_A2C = BITFIELD_BIT(6),
      CF_MSAA = BITFIELD_BIT(7),
      CF_VK = BITFIELD_BIT(8),
   };
   const struct {
      uint32_t passtype;
      unsigned flags;
   } cases[] = {
      { ROGUE_TA_PASSTYPE_OPAQUE, 0 },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_DISCARD },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_A2C },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_SAMPLE_MASK },
      { ROGUE_TA_PASSTYPE_DEPTH_FEEDBACK, CF_DEPTH },
      { ROGUE_TA_PASSTYPE_TRANSLUCENT, CF_BLEND },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_MSAA },
      { ROGUE_TA_PASSTYPE_OPAQUE, CF_VK },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_VK | CF_A2C },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_BLEND | CF_DISCARD },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_BLEND | CF_SAMPLE_MASK },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_BLEND | CF_A2C },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_BLEND | CF_MSAA },
      { ROGUE_TA_PASSTYPE_TRANSLUCENT, CF_VK | CF_BLEND },
      { ROGUE_TA_PASSTYPE_TRANSLUCENT, CF_VK | CF_LOGICOP },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_LOGICOP },
      { ROGUE_TA_PASSTYPE_PUNCH_THROUGH, CF_FETCH },
   };
   const struct pvr_device_runtime_info runtime = { 0 };
   pco_ctx *pco = pco_ctx_create(info, &runtime, NULL);

   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      unsigned flags = cases[i].flags;
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                      pco_nir_options(),
                                                      "PPP feedback %u", i);
      b.shader->info.internal = false;
      nir_def *front = nir_load_front_face(&b, 1);
      nir_def *alpha = nir_bcsel(&b, front, nir_imm_float(&b, 0.25),
                                          nir_imm_float(&b, 0.75));
      const bool blend = flags & CF_BLEND;
      const bool depth = flags & CF_DEPTH;
      const bool a2c = flags & CF_A2C;
      const bool msaa = flags & CF_MSAA;
      const bool vk = flags & CF_VK;
      nir_variable *color = nir_variable_create(b.shader, nir_var_shader_out,
                                                glsl_vec4_type(), "color");
      color->data.location = FRAG_RESULT_DATA0;
      if (flags & CF_DISCARD)
         nir_discard_if(&b, front);
      if ((flags & CF_SAMPLE_MASK) || depth) {
         nir_variable *var = nir_variable_create(b.shader, nir_var_shader_out,
            depth ? glsl_float_type() : glsl_int_type(), "depth or mask");
         var->data.location = depth ? FRAG_RESULT_DEPTH
                                    : FRAG_RESULT_SAMPLE_MASK;
         nir_store_var(&b, var, depth ? alpha : nir_b2i32(&b, front), 1);
      }
      if (flags & CF_FETCH) {
         nir_io_semantics sem = {
            .location = FRAG_RESULT_DATA0,
            .fb_fetch_output = true,
         };
         nir_def *dst = nir_load_output(&b, 4, 32, nir_imm_int(&b, 0),
                                        .dest_type = nir_type_float,
                                        .io_semantics = sem);
         alpha = nir_fadd(&b, alpha, nir_channel(&b, dst, 0));
      }
      nir_store_var(&b, color, nir_vec4(&b, alpha, alpha, alpha, alpha), 0xf);

      pco_data data = { 0 };
      data.fs.z_replicate = ~0u;
      const struct powervr_variant_key key = {
         .fs_output_format = { PIPE_FORMAT_R8G8B8A8_UNORM },
         .blend_rt = {{
            .colormask = 0xf,
            .blend_enable = blend,
            .rgb_func = PIPE_BLEND_ADD,
            .alpha_func = PIPE_BLEND_ADD,
            .rgb_src = PIPE_BLENDFACTOR_ONE,
            .alpha_src = PIPE_BLENDFACTOR_ONE,
            .rgb_dst = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
            .alpha_dst = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
         }},
         .logicop_enable = flags & CF_LOGICOP,
         .logicop_func = PIPE_LOGICOP_XOR,
      };
      data.fs.output_formats[FRAG_RESULT_DATA0] = key.fs_output_format[0];
      powervr_blend_options(&data.fs, &key);
      const struct pco_lower_nir_opts opts = {
         .is_vulkan = vk,
         .fs_1x_no_a2c = !a2c && !msaa,
         .lower_resources = vk ? NULL : use_gallium_abi,
      };
      pco_preprocess_nir(pco, b.shader, &data);
      CHECK(pco_lower_nir_with_abi(pco, b.shader, &data, &opts));
      CHECK(pco_postprocess_nir(pco, b.shader, &data));

      unsigned feedback = 0, vm = 0, a2c_count = 0;
      nir_foreach_block(block, nir_shader_get_entrypoint(b.shader)) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            vm += intr->intrinsic == nir_intrinsic_load_savmsk_vm_pco;
            a2c_count += intr->intrinsic == nir_intrinsic_alpha_to_coverage;
            if (intr->intrinsic == nir_intrinsic_isp_feedback_pco) {
               CHECK(!nir_src_is_undef(intr->src[0]));
               CHECK_EQ(!nir_src_is_undef(intr->src[1]), depth);
               feedback++;
            }
         }
      }
      const bool expect_feedback =
         cases[i].passtype == ROGUE_TA_PASSTYPE_PUNCH_THROUGH ||
         cases[i].passtype == ROGUE_TA_PASSTYPE_DEPTH_FEEDBACK;
      CHECK_EQ(feedback, expect_feedback);
      CHECK_EQ(!!vm, expect_feedback);
      CHECK_EQ(!!a2c_count, a2c || msaa);
      CHECK_EQ(data.fs.uses.fbfetch,
               blend || (flags & (CF_LOGICOP | CF_FETCH)));
      CHECK(!(cases[i].passtype == ROGUE_TA_PASSTYPE_OPAQUE) ||
            !data.fs.uses.fbfetch);
      CHECK_EQ(data.fs.uses.discard, expect_feedback);
      CHECK_EQ(data.fs.uses.depth_feedback, depth);

      const struct powervr_ppp_params params = {
         .objtype = ROGUE_TA_OBJTYPE_TRIANGLE,
         .fs_passtype = powervr_ppp_fs_passtype(&data.fs),
         .vtxsize = 4,
      };
      uint32_t words[48];
      struct ROGUE_TA_STATE_ISPA ispa;
      powervr_ppp_pack_draw(words, &params);
      ROGUE_TA_STATE_ISPA_unpack(&words[2], &ispa);
      CHECK_EQ(ispa.objtype, ROGUE_TA_OBJTYPE_TRIANGLE);
      CHECK_EQ(ispa.passtype, cases[i].passtype);
      ralloc_free(b.shader);
   }
   ralloc_free(pco);
}

static void
test_internal_discard_feedback(const struct pvr_device_info *info)
{
   const struct pvr_device_runtime_info runtime = { 0 };
   pco_ctx *pco = pco_ctx_create(info, &runtime, NULL);
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                   pco_nir_options(),
                                                   "internal discard");
   b.shader->info.internal = true;
   nir_def *front = nir_load_front_face(&b, 1);
   nir_variable *color = nir_variable_create(b.shader, nir_var_shader_out,
                                             glsl_vec4_type(), "color");
   color->data.location = FRAG_RESULT_DATA0;
   nir_discard_if(&b, front);
   nir_def *one = nir_imm_float(&b, 1.0f);
   nir_store_var(&b, color, nir_vec4(&b, one, one, one, one), 0xf);

   pco_data data = { 0 };
   data.fs.z_replicate = ~0u;
   const struct powervr_variant_key key = {
      .fs_output_format = { PIPE_FORMAT_R8G8B8A8_UNORM },
   };
   data.fs.output_formats[FRAG_RESULT_DATA0] = key.fs_output_format[0];
   powervr_blend_options(&data.fs, &key);
   const struct pco_lower_nir_opts opts = {
      .is_vulkan = false,
      .fs_1x_no_a2c = true,
      .lower_resources = use_gallium_abi,
   };
   pco_preprocess_nir(pco, b.shader, &data);
   CHECK(pco_lower_nir_with_abi(pco, b.shader, &data, &opts));
   CHECK(pco_postprocess_nir(pco, b.shader, &data));

   unsigned feedback = 0;
   nir_foreach_block(block, nir_shader_get_entrypoint(b.shader)) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_isp_feedback_pco) {
            CHECK(!nir_src_is_undef(intr->src[0]));
            feedback++;
         }
      }
   }
   CHECK_EQ(feedback, 1);
   CHECK(data.fs.uses.discard);
   CHECK_EQ(powervr_ppp_fs_passtype(&data.fs), ROGUE_TA_PASSTYPE_PUNCH_THROUGH);
   ralloc_free(b.shader);
   ralloc_free(pco);
}

static void
test_pixel_merge(void)
{
   const struct powervr_framebuffer_state fb = {
      .nr_atts = 2,
      .nr_present = 1,
      .color_mask = BITFIELD_BIT(0),
   };
   struct powervr_variant variant = { 0 };
   variant.key.blend_rt[1].blend_enable = true;
   variant.fs_data.fs.blend_opts.rt[0].colormask = 0xf;
   variant.fs_data.fs.blend_opts.rt[1].colormask = 0xf;
   variant.fs_rt_mask = BITFIELD_MASK(2);
   CHECK(!powervr_draw_disables_pixel_merge(&variant, &fb)); /* hole */

   variant.key.blend_rt[0].blend_enable = true;
   variant.fs_rt_mask = BITFIELD_BIT(1);
   CHECK(!powervr_draw_disables_pixel_merge(&variant, &fb)); /* unwritten */

   variant.fs_rt_mask = BITFIELD_BIT(0);
   variant.fs_data.fs.blend_opts.rt[0].colormask = 0;
   CHECK(!powervr_draw_disables_pixel_merge(&variant, &fb)); /* masked out */
   variant.fs_data.fs.blend_opts.rt[0].colormask = 0xf;
   CHECK(powervr_draw_disables_pixel_merge(&variant, &fb)); /* live blend */

   variant.key.blend_rt[0].blend_enable = false;
   variant.key.logicop_enable = true;
   CHECK(powervr_draw_disables_pixel_merge(&variant, &fb)); /* live logic op */
   variant.fs_rt_mask = 0;
   CHECK(!powervr_draw_disables_pixel_merge(&variant, &fb)); /* colorless */

   variant.key.logicop_enable = false;
   CHECK(!variant.key.blend_rt[0].blend_enable);
   variant.fs_data.fs.uses.fbfetch = true;
   CHECK(powervr_draw_disables_pixel_merge(&variant, &fb)); /* fetched dest */
}

static void
test_ppp_depth_feedback(void)
{
   const struct powervr_ppp_params params = {
      .fs_passtype = ROGUE_TA_PASSTYPE_DEPTH_FEEDBACK,
      .dcmpmode = ROGUE_TA_CMPMODE_LESS,
      .dwritedisable = true,
      .fs_uses_z = true,
      .vtxsize = 4,
   };
   uint32_t words[48];
   struct ROGUE_TA_STATE_ISPA ispa;

   powervr_ppp_pack_draw(words, &params);
   ROGUE_TA_STATE_ISPA_unpack(&words[2], &ispa);
   CHECK_EQ(ispa.passtype, ROGUE_TA_PASSTYPE_DEPTH_FEEDBACK);
   CHECK_EQ(ispa.dcmpmode, ROGUE_TA_CMPMODE_LESS);
   CHECK(ispa.dwritedisable);
   CHECK(!ispa.dfbztestenable);
}

static void
test_ppp_terminate_edges(void)
{
   static const struct {
      uint32_t minx, miny, maxx, maxy;
      uint32_t left, top, right, bottom;
   } cases[] = {
      /* Exclusive pixel edges on both sides of a 16x16 boundary. */
      { 0, 0, 15, 15, 0, 0, 0, 0 },
      { 0, 0, 16, 16, 0, 0, 0, 0 },
      { 0, 0, 17, 17, 0, 0, 1, 1 },
      { 15, 15, 16, 16, 0, 0, 0, 0 },
      { 15, 15, 17, 17, 0, 0, 1, 1 },
      { 16, 16, 17, 17, 1, 1, 1, 1 },
      { 1, 2, 31, 33, 0, 0, 1, 2 },
      /* NPOT framebuffer edges: 1280x800 and one pixel less in each axis. */
      { 0, 0, 1280, 800, 0, 0, 79, 49 },
      { 0, 0, 1279, 799, 0, 0, 79, 49 },
      { 1264, 784, 1280, 800, 79, 49, 79, 49 },
      { 1265, 785, 1280, 800, 79, 49, 79, 49 },
      { 64, 32, 1279, 799, 4, 2, 79, 49 },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      uint32_t words[3];
      struct ROGUE_TA_STATE_TERMINATE0 term0;
      struct ROGUE_TA_STATE_TERMINATE1 term1;

      CHECK_EQ(powervr_ppp_pack_terminate_pixels(words, cases[i].minx,
                                                 cases[i].miny, cases[i].maxx,
                                                 cases[i].maxy), 3);
      ROGUE_TA_STATE_TERMINATE0_unpack(&words[1], &term0);
      ROGUE_TA_STATE_TERMINATE1_unpack(&words[2], &term1);
      CHECK_EQ(term1.clip_left, cases[i].left);
      CHECK_EQ(term0.clip_top, cases[i].top);
      CHECK_EQ(term0.clip_right, cases[i].right);
      CHECK_EQ(term0.clip_bottom, cases[i].bottom);
   }

   /* The full 1280x800 framebuffer is exactly the old full terminate. */
   uint32_t clipped[3], full[3];
   powervr_ppp_pack_terminate_pixels(clipped, 0, 0, 1280, 800);
   powervr_ppp_pack_terminate(full, 0, 0, 1280 / 16 - 1, 800 / 16 - 1);
   CHECK(!memcmp(clipped, full, sizeof(clipped)));
}

static uint32_t
pixel_event_data_dwords(void)
{
   pdsc_program *event = pdsc_precomp_pixel_event_variant(NULL, 0);
   CHECK(event);
   const uint32_t dwords = pdsc_program_data_size(event) / sizeof(uint32_t);
   ralloc_free(event);
   return dwords;
}

/* The two background triplets in the fragment stream are independent:
 * the second one is the partial-render restore program, not a copy of the
 * initial tag.
 */
static void
test_pr_background_words(const struct pvr_device_info *info)
{
   uint8_t stream[1024] = { 0 };
   struct powervr_frag_params params = {
      .pixel_event_data_dwords = pixel_event_data_dwords(),
   };
   const uint64_t bgnd[3] = { 0x1111111122222222ull, 0x3333333344444444ull,
                              0x5555555566666666ull };
   const uint64_t pr[3] = { 0x7777777788888888ull, 0x99999999aaaaaaaaull,
                            0xbbbbbbbbccccccccull };

   memcpy(params.bgnd_words, bgnd, sizeof(bgnd));
   memcpy(params.pr_bgnd_words, pr, sizeof(pr));
   const uint32_t len = powervr_vdm_pack_frag_stream(stream, &params, info);
   CHECK(len && len <= sizeof(stream));

   const uint64_t *words = (const uint64_t *)stream;
   const unsigned count = len / sizeof(uint64_t);
   unsigned bgnd_at = UINT32_MAX, pr_at = UINT32_MAX, repeats = 0;
   for (unsigned i = 0; i < count; ++i) {
      if (words[i] == bgnd[0])
         bgnd_at = i;
      else if (words[i] == pr[0])
         pr_at = i;
      else if (words[i] == bgnd[0] || words[i] == pr[0])
         repeats++;
   }
   CHECK(bgnd_at != UINT32_MAX && pr_at != UINT32_MAX);
   CHECK_EQ(repeats, 0);
   CHECK(bgnd_at < pr_at);
   for (unsigned w = 0; w < 3; ++w) {
      CHECK_EQ(words[bgnd_at + w], bgnd[w]);
      CHECK_EQ(words[pr_at + w], pr[w]);
   }

   /* Without a separate PR restore the second triplet repeats the first,
    * which is what the stream looked like before the split.
    */
   memcpy(params.pr_bgnd_words, bgnd, sizeof(bgnd));
   powervr_vdm_pack_frag_stream(stream, &params, info);
   unsigned seen = 0;
   for (unsigned i = 0; i < count; ++i)
      seen += words[i] == bgnd[0];
   CHECK_EQ(seen, 2);
}

static void
test_mrt_load_masks(void)
{
   struct powervr_batch *batch = rzalloc(NULL, struct powervr_batch);
   CHECK(batch);

   /* First use of two slots: both need their old contents. */
   powervr_batch_note_color(batch, BITFIELD_BIT(0) | BITFIELD_BIT(2), 0);
   CHECK_EQ(batch->rt_load_mask, BITFIELD_BIT(0) | BITFIELD_BIT(2));
   CHECK_EQ(batch->rt_store_mask, BITFIELD_BIT(0) | BITFIELD_BIT(2));

   /* A later slot joins the loads; an already defined slot does not. */
   powervr_batch_note_color(batch, BITFIELD_BIT(1) | BITFIELD_BIT(2), 0);
   CHECK_EQ(batch->rt_load_mask,
            BITFIELD_BIT(0) | BITFIELD_BIT(1) | BITFIELD_BIT(2));

   /* A first full clear of a slot drops its load, but it is still stored. */
   ralloc_free(batch);
   batch = rzalloc(NULL, struct powervr_batch);
   CHECK(batch);
   powervr_batch_note_color(batch, BITFIELD_BIT(0) | BITFIELD_BIT(2),
                            BITFIELD_BIT(0) | BITFIELD_BIT(2));
   CHECK_EQ(batch->rt_load_mask, 0);
   CHECK_EQ(batch->rt_store_mask, BITFIELD_BIT(0) | BITFIELD_BIT(2));

   /* Mixed clear: a written-but-uncleared target still loads. */
   powervr_batch_note_color(batch, BITFIELD_BIT(1), 0);
   CHECK_EQ(batch->rt_load_mask, BITFIELD_BIT(1));

   /* A partial write to an already stored target adds no load. */
   powervr_batch_note_color(batch, BITFIELD_BIT(0), 0);
   CHECK_EQ(batch->rt_load_mask, BITFIELD_BIT(1));

   ralloc_free(batch);
}

static void
test_ppp_terminate(void)
{
   uint32_t words[3];
   uint32_t count;
   struct ROGUE_TA_STATE_HEADER header;
   struct ROGUE_TA_STATE_TERMINATE0 term0;
   struct ROGUE_TA_STATE_TERMINATE1 term1;

   count = powervr_ppp_pack_terminate(words, 1, 2, 4, 3);
   CHECK_EQ(count, 3);

   ROGUE_TA_STATE_HEADER_unpack(&words[0], &header);
   CHECK(header.pres_terminate);

   ROGUE_TA_STATE_TERMINATE0_unpack(&words[1], &term0);
   CHECK_EQ(term0.clip_right, 4);
   CHECK_EQ(term0.clip_bottom, 3);
   CHECK_EQ(term0.clip_top, 2);

   ROGUE_TA_STATE_TERMINATE1_unpack(&words[2], &term1);
   CHECK_EQ(term1.render_target, 0);
   CHECK_EQ(term1.clip_left, 1);
}

static void
test_ppp_depth_bias(void)
{
   uint32_t words[40];
   struct ROGUE_TA_STATE_ISPCTL ispctl;
   struct ROGUE_TA_STATE_ISPDBSC ispdbsc;
   const struct powervr_ppp_params params = {
      .dbenable = true,
      .dbindex = 7,
      .scindex = 4,
   };

   powervr_ppp_pack_draw(words, &params);
   ROGUE_TA_STATE_ISPCTL_unpack(&words[1], &ispctl);
   ROGUE_TA_STATE_ISPDBSC_unpack(&words[3], &ispdbsc);
   CHECK(ispctl.dbenable);
   CHECK_EQ(ispdbsc.dbindex, 7);
   CHECK_EQ(ispdbsc.scindex, 4);

   powervr_ppp_pack_clear(words, &params);
   ROGUE_TA_STATE_ISPCTL_unpack(&words[1], &ispctl);
   CHECK(!ispctl.dbenable);
}

static void
test_geom_stream(const struct pvr_device_info *info)
{
   uint32_t stream[48 / 4] = { 0 };
   uint32_t len;

   pvr_rogue_geom_state_stream_init(info,
                                    &(struct pvr_rogue_geom_state_params){
                                       .ctrl_stream_addr =
                                          PVR_DEV_ADDR(0x1000),
                                       .border_colour_table_addr =
                                          PVR_DEV_ADDR(0x2000),
                                       .rgn_headers_stride = 128,
                                       .geometry_terminate = true,
                                       .force_new_state = false,
                                       .max_shared_registers = 8,
                                       .view_index = 0,
                                    },
                                    (uint8_t *)stream,
                                    sizeof(stream),
                                    &len);
   CHECK_EQ(len, 40);

   pvr_rogue_geom_state_stream_ext_init(info,
                                         (uint8_t *)stream,
                                         sizeof(stream),
                                         &len);
   CHECK_EQ(len, 48);

   {
      struct ROGUE_KMD_STREAM_HDR hdr;

      ROGUE_KMD_STREAM_HDR_unpack((uint64_t *)&stream[0], &hdr);
      CHECK_EQ(hdr.length, 40);
   }

   CHECK_EQ(stream[6], 0x202);

   {
      struct ROGUE_CR_TE_PSG psg;

      ROGUE_CR_TE_PSG_unpack(&stream[7], &psg);
      CHECK(psg.completeonterminate);
      CHECK_EQ(psg.region_stride, 0);
      CHECK_EQ(stream[7], 0x20000);
   }

   {
      struct ROGUE_KMD_STREAM_EXTHDR_GEOM0 ext;

      ROGUE_KMD_STREAM_EXTHDR_GEOM0_unpack(&stream[10], &ext);
      CHECK(ext.has_brn49927);
      CHECK_EQ(stream[10], 1);
   }

   {
      struct ROGUE_CR_TPU tpu;

      ROGUE_CR_TPU_unpack(&stream[11], &tpu);
      CHECK(tpu.tag_cem_4k_face_packing);
      CHECK_EQ(stream[11], 0x20);
   }
}

static void
test_index_list(void)
{
   struct util_dynarray vdm;

   /* Every basic GL topology has a hardware index-list encoding. */
   CHECK_EQ(powervr_vdm_primitive_topology(MESA_PRIM_POINTS),
            ROGUE_VDMCTRL_PRIMITIVE_TOPOLOGY_POINT_LIST);
   CHECK_EQ(powervr_vdm_primitive_topology(MESA_PRIM_LINES),
            ROGUE_VDMCTRL_PRIMITIVE_TOPOLOGY_LINE_LIST);
   CHECK_EQ(powervr_vdm_primitive_topology(MESA_PRIM_LINE_LOOP),
            ROGUE_VDMCTRL_PRIMITIVE_TOPOLOGY_LINE_LOOP);
   CHECK_EQ(powervr_vdm_primitive_topology(MESA_PRIM_LINE_STRIP),
            ROGUE_VDMCTRL_PRIMITIVE_TOPOLOGY_LINE_STRIP);
   CHECK_EQ(powervr_vdm_primitive_topology(MESA_PRIM_TRIANGLES),
            ROGUE_VDMCTRL_PRIMITIVE_TOPOLOGY_TRI_LIST);
   CHECK_EQ(powervr_vdm_primitive_topology(MESA_PRIM_TRIANGLE_STRIP),
            ROGUE_VDMCTRL_PRIMITIVE_TOPOLOGY_TRI_STRIP);
   CHECK_EQ(powervr_vdm_primitive_topology(MESA_PRIM_TRIANGLE_FAN),
            ROGUE_VDMCTRL_PRIMITIVE_TOPOLOGY_TRI_FAN);
   CHECK_EQ(powervr_vdm_primitive_topology(MESA_PRIM_QUADS), UINT32_MAX);

   util_dynarray_init(&vdm, NULL);

   /* Non-indexed, start = 4, count = 3. */
   powervr_vdm_emit_index(&vdm,
                          &(struct powervr_vdm_index){
                             .indexed = false,
                             .index_count = 3,
                             .instance_count = 1,
                             .start = 4,
                             .topology =
                                ROGUE_VDMCTRL_PRIMITIVE_TOPOLOGY_TRI_LIST,
                          });

   {
      const uint32_t *w = vdm.data;

      CHECK_EQ(vdm.size / sizeof(uint32_t), 3);
      CHECK_EQ(w[0], 0x6a000600);
      CHECK_EQ(w[1], 3);
      CHECK_EQ(w[2], 4);
   }

   util_dynarray_clear(&vdm);

   /* Indexed u16, first_index = 2, bias = -1. */
   powervr_vdm_emit_index(&vdm,
                          &(struct powervr_vdm_index){
                             .indexed = true,
                             .index_count = 3,
                             .instance_count = 1,
                             .index_bias = -1,
                             .first_index = 2,
                             .index_addr = PVR_DEV_ADDR(0x1004),
                             .topology =
                                ROGUE_VDMCTRL_PRIMITIVE_TOPOLOGY_TRI_LIST,
                          });

   {
      const uint32_t *w = vdm.data;

      CHECK_EQ(vdm.size / sizeof(uint32_t), 4);
      CHECK_EQ(w[0], 0x7a020600);
      CHECK_EQ(w[1], 0x1004);
      CHECK_EQ(w[2], 3);
      CHECK_EQ(w[3], 0xffffffff);
   }

   util_dynarray_clear(&vdm);

   /* Indexed u32. */
   powervr_vdm_emit_index(&vdm,
                          &(struct powervr_vdm_index){
                             .indexed = true,
                             .index_u32 = true,
                             .index_count = 3,
                             .instance_count = 1,
                             .index_bias = -1,
                             .first_index = 2,
                             .index_addr = PVR_DEV_ADDR(0x1008),
                             .topology =
                                ROGUE_VDMCTRL_PRIMITIVE_TOPOLOGY_TRI_LIST,
                          });

   {
      const uint32_t *w = vdm.data;

      CHECK_EQ(vdm.size / sizeof(uint32_t), 4);
      CHECK_EQ(w[0], 0x7a040600);
      CHECK_EQ(w[1], 0x1008);
      CHECK_EQ(w[2], 3);
      CHECK_EQ(w[3], 0xffffffff);
   }

   util_dynarray_clear(&vdm);

   powervr_vdm_emit_terminate(&vdm);
   CHECK_EQ(*(uint32_t *)vdm.data, 0xc0000000);

   util_dynarray_fini(&vdm);
}

static void
test_scissor(void)
{
   uint32_t words[2];
   struct ROGUE_IPF_SCISSOR_WORD_0 word0;
   struct ROGUE_IPF_SCISSOR_WORD_1 word1;

   powervr_vdm_pack_scissor(words, 65, 49);

   ROGUE_IPF_SCISSOR_WORD_0_unpack(&words[0], &word0);
   CHECK_EQ(word0.scw0_xmin, 0);
   CHECK_EQ(word0.scw0_xmax, 65);

   ROGUE_IPF_SCISSOR_WORD_1_unpack(&words[1], &word1);
   CHECK_EQ(word1.scw1_ymin, 0);
   CHECK_EQ(word1.scw1_ymax, 49);
}

static void
test_frag_stream(const struct pvr_device_info *info)
{
   uint8_t stream[POWERVR_FRAG_STREAM_SIZE];
   struct pvr_device_runtime_info runtime = {
      .total_reserved_partition_size = 1024 * 1024,
      .num_phantoms = 1,
   };
   uint32_t isp_ctl, pixel_ctl;
   struct powervr_frag_params params;
   uint32_t len;

   pvr_rogue_calc_tiles_in_flight(info,
                                   &runtime,
                                   ROGUE_CR_ISP_AA_MODE_TYPE_AA_NONE,
                                   2,
                                   false,
                                   0,
                                   &isp_ctl,
                                   &pixel_ctl);

   const uint32_t event_dwords = pixel_event_data_dwords();
   params = (struct powervr_frag_params){
      .pixel_event_data_dwords = event_dwords,
      .scissor_addr = PVR_DEV_ADDR(0x3000),
      .depth_bias_addr = PVR_DEV_ADDR(0x5000),
      .depth_bias_is_int = true,
      .border_table_addr = PVR_DEV_ADDR(0x4000),
      .pixel_ctl = pixel_ctl,
      .isp_ctl_bits = isp_ctl,
      .eot_pds_data_offset = 0x80,
      .enable_bg_tag = true,
      .process_empty_tiles = true,
   };

   memset(stream, 0, sizeof(stream));
   len = powervr_vdm_pack_frag_stream(stream, &params, info);

   CHECK_EQ(len, 384);

   {
      struct ROGUE_KMD_STREAM_HDR hdr;

      ROGUE_KMD_STREAM_HDR_unpack((uint64_t *)&stream[0], &hdr);
      CHECK_EQ(hdr.length, 376);
   }

   {
      struct ROGUE_CR_ISP_SCISSOR_BASE base;

      ROGUE_CR_ISP_SCISSOR_BASE_unpack((uint64_t *)&stream[8], &base);
      CHECK_EQ(base.addr.addr, 0x3000);
   }

   {
      struct ROGUE_CR_ISP_DBIAS_BASE base;

      ROGUE_CR_ISP_DBIAS_BASE_unpack((uint64_t *)&stream[16], &base);
      CHECK_EQ(base.addr.addr, 0x5000);
   }

   {
      uint32_t word;

      memcpy(&word, &stream[344], sizeof(word));
      CHECK_EQ(word, 0x3ff);
   }

   {
      uint32_t word;
      struct ROGUE_CR_USC_PIXEL_OUTPUT_CTRL ctrl;

      memcpy(&word, &stream[336], sizeof(word));
      ROGUE_CR_USC_PIXEL_OUTPUT_CTRL_unpack(&word, &ctrl);
      CHECK_EQ(ctrl.width, ROGUE_CR_PIXEL_WIDTH_2REGISTERS);
      CHECK(ctrl.enable_4th_partition);
   }

   {
      uint32_t word;
      struct ROGUE_CR_ISP_CTL ctl;

      memcpy(&word, &stream[352], sizeof(word));
      ROGUE_CR_ISP_CTL_unpack(&word, &ctl);
      CHECK(ctl.sample_pos);
      CHECK(ctl.process_empty_tiles);
      CHECK(ctl.dbias_is_int);
      CHECK(ctl.pipe_enable != 0);
   }

   {
      struct ROGUE_CR_EVENT_PIXEL_PDS_INFO event_info;
      ROGUE_CR_EVENT_PIXEL_PDS_INFO_unpack(&stream[356], &event_info);
      CHECK_EQ(event_info.const_size, DIV_ROUND_UP(event_dwords,
               ROGUE_CR_EVENT_PIXEL_PDS_INFO_CONST_SIZE_UNIT_SIZE));
   }

   {
      uint32_t word;
      struct ROGUE_CR_EVENT_PIXEL_PDS_DATA data;

      memcpy(&word, &stream[364], sizeof(word));
      ROGUE_CR_EVENT_PIXEL_PDS_DATA_unpack(&word, &data);
      CHECK_EQ(data.addr.addr, 0x80);
   }

   {
      uint32_t word;
      struct ROGUE_KMD_STREAM_EXTHDR_FRAG0 ext;

      memcpy(&word, &stream[376], sizeof(word));
      ROGUE_KMD_STREAM_EXTHDR_FRAG0_unpack(&word, &ext);
      CHECK(ext.has_brn49927);
   }

   {
      uint32_t word;
      struct ROGUE_CR_TPU tpu;

      memcpy(&word, &stream[380], sizeof(word));
      ROGUE_CR_TPU_unpack(&word, &tpu);
      CHECK(tpu.tag_cem_4k_face_packing);
      CHECK_EQ(word, 0x20);
   }
}

static void
test_zls_plan(const struct pvr_device_info *info)
{
   const unsigned z = PIPE_CLEAR_DEPTH, s = PIPE_CLEAR_STENCIL;
   struct pipe_depth_stencil_alpha_state dsa = {
      .depth_writemask = true,
      .stencil[0] = { .enabled = true, .writemask = 0xff },
      .stencil[1] = { .enabled = true, .zfail_op = PIPE_STENCIL_OP_INCR },
   };
   struct powervr_zs_usage usage = powervr_zs_draw_usage(&dsa);
   CHECK_EQ(usage.read, s);
   CHECK_EQ(usage.write, 0);
   dsa.depth_enabled = true;
   dsa.stencil[1].writemask = 0x10;
   usage = powervr_zs_draw_usage(&dsa);
   CHECK_EQ(usage.read, z | s);
   CHECK_EQ(usage.write, z | s);

   const struct {
      unsigned present, load, store;
      bool drawn;
   } cases[] = {
      { 0,     0,     0,     true },
      { z,     z,     z,     true },
      { s,     s,     s,     true },
      { z | s, z | s, z | s, true },
      { z | s, 0,     0,     false },
   };

   const uint32_t event_dwords = pixel_event_data_dwords();
   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      struct powervr_frag_params params = {
         .pixel_event_data_dwords = event_dwords,
         .zls = {
            .present = true,
            .has_depth = cases[i].present & z,
            .has_stencil = cases[i].present & s,
            .x_extent = 3,
            .y_extent = 4,
            .zload_addr = PVR_DEV_ADDR(0x8000),
            .sload_addr = PVR_DEV_ADDR(0x8000),
         },
      };
      powervr_zls_plan(&params.zls, cases[i].drawn);
      alignas(8) uint8_t stream[POWERVR_FRAG_STREAM_SIZE];
      CHECK_EQ(powervr_vdm_pack_frag_stream(stream, &params, info), sizeof(stream));
      struct ROGUE_CR_ISP_ZLSCTL ctl;
      ROGUE_CR_ISP_ZLSCTL_unpack(stream + 32, &ctl);
      CHECK_EQ(ctl.zloaden, !!(cases[i].load & z));
      CHECK_EQ(ctl.sloaden, !!(cases[i].load & s));
      CHECK_EQ(ctl.zstoreen, !!(cases[i].store & z));
      CHECK_EQ(ctl.sstoreen, !!(cases[i].store & s));
      CHECK_EQ(ctl.forcezload, !!cases[i].load);
      CHECK_EQ(ctl.forcezstore, !!cases[i].store);
      CHECK_EQ(ctl.zlsextent_x_z, 3);
      CHECK_EQ(ctl.zlsextent_y_z, 4);
   }
}

static void
test_vs_limits(const struct pvr_device_info *info)
{
   uint32_t cam_size, max_instances;

   /* 9 outputs: 4 position + 4 color + default PSIZ. */
   pvr_rogue_calc_vertex_cam_size(info, 9, true, &cam_size,
                                       &max_instances);
   CHECK_EQ(cam_size, 15);
   CHECK_EQ(max_instances, 16);

   /* 8 outputs without PSIZ. */
   pvr_rogue_calc_vertex_cam_size(info, 8, true, &cam_size,
                                       &max_instances);
   CHECK_EQ(cam_size, 31);
   CHECK_EQ(max_instances, 16);
}

static void
test_tiles_in_flight(const struct pvr_device_info *info)
{
   struct pvr_device_runtime_info runtime = {
      .total_reserved_partition_size = 1024 * 1024,
      .num_phantoms = 1,
   };
   uint32_t isp_ctl, pixel_ctl;
   struct ROGUE_CR_USC_PIXEL_OUTPUT_CTRL pixel;
   struct ROGUE_CR_ISP_CTL isp;

   pvr_rogue_calc_tiles_in_flight(info,
                                   &runtime,
                                   ROGUE_CR_ISP_AA_MODE_TYPE_AA_NONE,
                                   2,
                                   false,
                                   0,
                                   &isp_ctl,
                                   &pixel_ctl);

   ROGUE_CR_USC_PIXEL_OUTPUT_CTRL_unpack(&pixel_ctl, &pixel);
   CHECK_EQ(pixel.width, ROGUE_CR_PIXEL_WIDTH_2REGISTERS);
   CHECK(pixel.enable_4th_partition);
   CHECK(pixel.partition_mask != 0);

   ROGUE_CR_ISP_CTL_unpack(&isp_ctl, &isp);
   CHECK(isp.pipe_enable != 0);
}

static void
test_large_array(const struct pvr_device_info *info)
{
   const unsigned layers[] = { 63, 64, 65, 127, 128, 255 };
   struct powervr_resource res = {
      .base = {
         .target = PIPE_TEXTURE_2D_ARRAY, .format = PIPE_FORMAT_R32_UINT,
         .width0 = 33, .height0 = 9, .depth0 = 1, .array_size = 256,
         .last_level = 1,
      },
      .dev_addr = PVR_DEV_ADDR(UINT64_C(0x1fffff000)),
   };
   struct pipe_sampler_view templ = {
      .target = PIPE_TEXTURE_2D_ARRAY, .format = PIPE_FORMAT_R32_UINT,
      .swizzle_r = PIPE_SWIZZLE_X, .swizzle_g = PIPE_SWIZZLE_Y,
      .swizzle_b = PIPE_SWIZZLE_Z, .swizzle_a = PIPE_SWIZZLE_W,
      .u.tex = { .first_level = 1, .last_level = 1, .last_layer = 255 },
   };
   struct powervr_sampler_view view = { 0 };
   struct ROGUE_TEXSTATE_IMAGE_WORD1 w;
   uint32_t words[2];
   if (!powervr_layout_init(&res.layout, res.base.format, 33, 9, 1, 256, 1,
                            true, 4096, 1) ||
       !powervr_pack_image_view(&view, &res.base, &templ, info)) {
      CHECK(false);
      return;
   }
   memcpy(words, &view.words[1], sizeof(words));
   ROGUE_TEXSTATE_IMAGE_WORD1_unpack(words, &w);
   CHECK_EQ(w.depth, 255);

   uint8_t *map = calloc(1, res.layout.total_size);
   uint32_t payload[256];
   CHECK(map);
   if (!map)
      return;
   for (unsigned i = 0; i < ARRAY_SIZE(payload); i++)
      payload[i] = 0xb000 + i;
   powervr_layout_copy_in(&res.layout, map, 1, 0, 3, 2, 0, 1, 1, 256,
                          payload, 4, 4);

   for (unsigned i = 0; i < ARRAY_SIZE(layers); i++) {
      const unsigned layer = layers[i];
      const uint64_t delta = (uint64_t)layer * res.layout.layer_stride;
      uint32_t actual = 0;
      powervr_layout_copy_out(&res.layout, map, 1, layer, 3, 2, 0, 1, 1, 1,
                               &actual, 4, 4);
      CHECK_EQ(actual, payload[layer]);
      memcpy(&actual, map + delta +
             powervr_layout_element_offset(&res.layout, 1, 0, 0, 3, 2), 4);
      CHECK_EQ(actual, payload[layer]);

      templ.u.tex.first_layer = layer;
      CHECK(powervr_pack_image_view(&view, &res.base, &templ, info));
      memcpy(words, &view.words[1], sizeof(words));
      ROGUE_TEXSTATE_IMAGE_WORD1_unpack(words, &w);
      CHECK_EQ(w.texaddr.addr, res.dev_addr.addr + delta);
      CHECK_EQ(w.depth, 255 - layer);
      CHECK_EQ(w.baselevel, 1);
      CHECK_EQ(view.meta[PCO_IMAGE_META_LAYER_SIZE], res.layout.layer_stride);

      struct pipe_image_view iv = {
         .resource = &res.base, .format = res.base.format,
         .u.tex = { .level = 1, .first_layer = layer, .last_layer = layer,
                    .single_layer_view = true },
      };
      uint32_t record[12];
      CHECK(powervr_pack_image_record(record, &iv, info));
      ROGUE_TEXSTATE_IMAGE_WORD1_unpack(record + 2, &w);
      CHECK_EQ(w.texaddr.addr, res.dev_addr.addr + delta);
      CHECK_EQ(w.depth, 0);
   }
   free(map);
   templ.u.tex.last_layer = 256;
   CHECK(!powervr_pack_image_view(&view, &res.base, &templ, info));

   /* The 4-GiB boundary is exclusive. No physical backing is needed. */
   res.base.width0 = res.base.height0 = 4096;
   res.base.array_size = 64;
   res.base.last_level = 0;
   templ.u.tex.first_level = templ.u.tex.last_level = 0;
   templ.u.tex.first_layer = templ.u.tex.last_layer = 63;
   CHECK(powervr_layout_init(&res.layout, res.base.format, 4096, 4096, 1, 64,
                             0, true, 4096, 1));
   CHECK_EQ(res.layout.total_size, UINT64_C(1) << 32);
   CHECK(powervr_pack_image_view(&view, &res.base, &templ, info));
   CHECK_EQ(powervr_layout_element_offset(&res.layout, 0, 63, 0, 4095, 4095),
            UINT64_C(0xfffffffc));
   res.layout.total_size++;
   CHECK(!powervr_pack_image_view(&view, &res.base, &templ, info));
}

static void
test_large_array_zls(const struct pvr_device_info *info)
{
   struct powervr_resource res = {
      .base = {
         .target = PIPE_TEXTURE_2D_ARRAY,
         .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
         .width0 = 64, .height0 = 64, .depth0 = 1,
         .array_size = 256, .last_level = 6,
      },
      .dev_addr = PVR_DEV_ADDR(UINT64_C(0x100000000)),
   };
   CHECK(powervr_layout_init(&res.layout, res.base.format, 64, 64, 1, 256, 6,
                             true, 4096, 1));
   CHECK(powervr_layout_array_offsets_fit(&res.layout));
   CHECK(res.layout.layer_stride <= UINT32_MAX);
   CHECK(res.layout.total_size - 1 <= UINT32_MAX);
   CHECK_EQ(res.layout.levels, 7);
   CHECK_EQ(res.layout.level[0].width, 64);
   CHECK_EQ(res.layout.level[2].width, 16);
   CHECK_EQ(res.layout.level[6].width, 1);
   CHECK_EQ(res.layout.level[6].offset,
            res.layout.level[5].offset + (uint64_t)2 * 2 * 4);
   CHECK_EQ(res.layout.layer_stride,
            align64(res.layout.level[6].offset + 4, 4096));

   /* Layer 255 at the smallest mip level. */
   struct pipe_sampler_view templ = {
      .target = PIPE_TEXTURE_2D_ARRAY, .format = res.base.format,
      .swizzle_r = PIPE_SWIZZLE_X, .swizzle_g = PIPE_SWIZZLE_Y,
      .swizzle_b = PIPE_SWIZZLE_Z, .swizzle_a = PIPE_SWIZZLE_W,
      .u.tex = { .first_level = 6, .last_level = 6,
                 .first_layer = 255, .last_layer = 255 },
   };
   struct powervr_sampler_view view = { 0 };
   CHECK(powervr_pack_image_view(&view, &res.base, &templ, info));
   struct ROGUE_TEXSTATE_IMAGE_WORD1 w;
   uint32_t words[2];
   memcpy(words, &view.words[1], sizeof(words));
   ROGUE_TEXSTATE_IMAGE_WORD1_unpack(words, &w);
   const uint64_t view_addr = res.dev_addr.addr +
      255 * res.layout.layer_stride;
   const uint64_t layer_addr = view_addr + res.layout.level[6].offset;
   CHECK_EQ(w.texaddr.addr, view_addr);
   CHECK_EQ(w.baselevel, 6);
   CHECK_EQ(w.depth, 0);
   CHECK_EQ(view.meta[PCO_IMAGE_META_LAYER_SIZE], res.layout.layer_stride);

   /* ZLS stride and extent for the 1x1 mip level. */
   uint32_t zls_tiles_x, zls_tiles_y;
   rogue_get_isp_num_tiles_xy(info, 1, align(1u, 32u), align(1u, 32u),
                              &zls_tiles_x, &zls_tiles_y);
   struct powervr_frag_params params = {
      .pixel_event_data_dwords = pixel_event_data_dwords(),
      .zls = {
         .present = true, .has_depth = true, .has_stencil = true,
         .x_extent = zls_tiles_x - 1, .y_extent = zls_tiles_y - 1,
         .zload_addr = PVR_DEV_ADDR(layer_addr),
         .sload_addr = PVR_DEV_ADDR(layer_addr),
         .zls_stride = (uint32_t)res.layout.layer_stride,
         .sls_stride = (uint32_t)res.layout.layer_stride,
      },
   };
   powervr_zls_plan(&params.zls, true);
   alignas(8) uint8_t stream[POWERVR_FRAG_STREAM_SIZE];
   CHECK_EQ(powervr_vdm_pack_frag_stream(stream, &params, info), sizeof(stream));
   struct ROGUE_CR_ISP_ZLSCTL ctl;
   ROGUE_CR_ISP_ZLSCTL_unpack(stream + 32, &ctl);
   CHECK_EQ(ctl.zlsextent_x_z, zls_tiles_x - 1);
   CHECK_EQ(ctl.zlsextent_y_z, zls_tiles_y - 1);
   uint32_t zls_stride, sls_stride;
   memcpy(&zls_stride, stream + 368, 4);
   memcpy(&sls_stride, stream + 372, 4);
   CHECK_EQ(zls_stride, (uint32_t)res.layout.layer_stride);
   CHECK_EQ(sls_stride, (uint32_t)res.layout.layer_stride);

   /* A 256-layer 4096x4096 depth array exceeds the 32-bit span. */
   CHECK(powervr_layout_init(&res.layout, res.base.format, 4096, 4096, 1,
                             256, 0, true, 4096, 1));
   CHECK(!powervr_layout_array_offsets_fit(&res.layout));
}

static void
test_image_records(const struct pvr_device_info *info)
{
   test_large_array(info);
   test_large_array_zls(info);
   struct powervr_resource res = {
      .base = {
         .target = PIPE_TEXTURE_2D_ARRAY, .format = PIPE_FORMAT_R32_UINT,
         .width0 = 33, .height0 = 9, .depth0 = 1, .array_size = 3, .last_level = 1,
      },
      .dev_addr = PVR_DEV_ADDR(0x100000),
   };
   struct pipe_image_view iv = {
      .resource = &res.base, .format = PIPE_FORMAT_R32_UINT,
      .u.tex = { .level = 1, .single_layer_view = true },
   };
   uint32_t record[13] = { [12] = 0xfeedface };
   bool ok = powervr_layout_init_target(&res.layout, res.base.format, 33, 9, 1,
                                         3, 1, true, 4096, 1, false);
   CHECK(ok);
   if (!ok)
      return;

   for (unsigned layer = 0; layer < 3; layer += 2) {
      iv.u.tex.first_layer = iv.u.tex.last_layer = layer;
      ok = powervr_pack_image_record(record, &iv, info);
      CHECK(ok);
      if (!ok)
         return;
      struct ROGUE_TEXSTATE_IMAGE_WORD1 w;
      ROGUE_TEXSTATE_IMAGE_WORD1_unpack(record + 2, &w);
      CHECK_EQ(w.texaddr.addr, 0x100000 + layer * 8192);
      CHECK_EQ(w.depth, 0);
      CHECK_EQ(w.baselevel, 1);
      CHECK_EQ(record[4 + PCO_IMAGE_META_LAYER_SIZE], 8192);
      CHECK_EQ(record[4 + PCO_IMAGE_META_BUFFER_ELEMS], 4096);
      CHECK_EQ(record[4 + PCO_IMAGE_META_Z_SLICE], (4u << 11) | (2u << 16));
      CHECK_EQ(record[12], 0xfeedface);
   }
   iv.u.tex.first_layer = iv.u.tex.last_layer = 3;
   CHECK(!powervr_pack_image_record(record, &iv, info));

   ok = powervr_layout_init_target(&res.layout, res.base.format, 8, 4, 1,
                                    1, 0, true, 4096, 1, true);
   CHECK(ok);
   if (!ok)
      return;
   CHECK_EQ(res.layout.total_size, 512);
   CHECK_EQ(powervr_layout_element_offset(&res.layout, 0, 0, 0, 4, 0), 256);

   res.base.target = PIPE_TEXTURE_3D;
   res.base.width0 = 8;
   res.base.height0 = 4;
   res.base.depth0 = 2;
   res.base.array_size = 1;
   res.base.last_level = 0;
   iv.u.tex.level = 0;
   iv.u.tex.first_layer = iv.u.tex.last_layer = 1;
   iv.u.tex.is_2d_view_of_3d = true;
   ok = powervr_layout_init_target(&res.layout, res.base.format, 8, 4, 2,
                                    1, 0, true, 4096, 1, true) &&
        powervr_pack_image_record(record, &iv, info);
   CHECK(ok);
   if (!ok)
      return;
   struct ROGUE_TEXSTATE_IMAGE_WORD0 word0;
   struct ROGUE_TEXSTATE_IMAGE_WORD1 word1;
   ROGUE_TEXSTATE_IMAGE_WORD0_unpack(record, &word0);
   ROGUE_TEXSTATE_IMAGE_WORD1_unpack(record + 2, &word1);
   CHECK_EQ(word0.textype, ROGUE_TEXSTATE_TEXTYPE_3D);
   CHECK_EQ(word1.texaddr.addr, 0x100000);
   CHECK_EQ(word1.depth, 1);
   CHECK_EQ(record[4 + PCO_IMAGE_META_Z_SLICE], 1 | (3u << 11) | (2u << 16) | (1u << 21));

   res.base.target = PIPE_TEXTURE_2D;
   res.base.width0 = 37;
   res.base.height0 = 19;
   res.base.depth0 = 1;
   iv.u.tex.first_layer = iv.u.tex.last_layer = 0;
   iv.u.tex.is_2d_view_of_3d = false;
   ok = powervr_layout_init(&res.layout, res.base.format, 37, 19, 1,
                             1, 0, false, 4096, 1) &&
        powervr_layout_set_linear_2d_pitch(&res.layout, 192, 19) &&
        powervr_pack_image_record(record, &iv, info);
   CHECK(ok);
   if (!ok)
      return;
   struct ROGUE_TEXSTATE_STRIDE_IMAGE_WORD1 stride;
   ROGUE_TEXSTATE_IMAGE_WORD0_unpack(record, &word0);
   ROGUE_TEXSTATE_STRIDE_IMAGE_WORD1_unpack(record + 2, &stride);
   CHECK_EQ(word0.textype, ROGUE_TEXSTATE_TEXTYPE_STRIDE);
   CHECK_EQ(word0.width, 36);
   CHECK_EQ(word0.height, 18);
   CHECK_EQ(stride.stride, 47);
   CHECK_EQ(stride.num_mip_levels, 1);
   CHECK_EQ(stride.texaddr.addr, 0x100000);
   CHECK_EQ(record[4 + PCO_IMAGE_META_BUFFER_ELEMS], 0);
   CHECK_EQ(record[12], 0xfeedface);
}

static void
test_linear_pitch_blocks(void)
{
   static const struct {
      enum pipe_format format;
      unsigned pitches[3];
   } cases[] = {
      { PIPE_FORMAT_R8G8B8_UNORM, { 192, 192, 384 } },
      { PIPE_FORMAT_R16G16B16_UNORM, { 384, 384, 576 } },
      { PIPE_FORMAT_R32G32B32_UNORM, { 768, 768, 960 } },
   };
   static const unsigned widths[] = { 54, 64, 65 };
   struct powervr_layout layout;

   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      for (unsigned j = 0; j < ARRAY_SIZE(widths); j++) {
         CHECK(powervr_layout_init(&layout, cases[i].format, widths[j], 3, 1,
                                   1, 0, false, 4096, 1));
         CHECK_EQ(layout.level[0].pitch, cases[i].pitches[j]);
      }
   }
}

static void
test_npot_mip_order(void)
{
   struct powervr_layout layout;

   if (!powervr_layout_init(&layout, PIPE_FORMAT_ETC2_RGB8, 1600, 1200, 1, 1,
                            10, true, 4096, 1)) {
      CHECK(false);
      return;
   }
   /* The 6x4 level occupies two live ETC blocks in a four-block footprint. */
   CHECK_EQ(layout.level[8].offset, 2796160);
   CHECK_EQ(layout.level[8].width, 2);
   CHECK_EQ(layout.level[8].height, 1);
   CHECK_EQ(powervr_layout_element_offset(&layout, 8, 0, 0, 1, 0), 2796168);
   CHECK_EQ(layout.level[9].offset, 2796192);
   CHECK_EQ(layout.total_size, 2796208);

   if (!powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 19, 9, 13, 1,
                            4, true, 4096, 1)) {
      CHECK(false);
      return;
   }
   /* 9x4x6: the Y tile axis is exhausted before the first Morton bit. */
   CHECK_EQ(layout.level[1].offset, 32768);
   CHECK_EQ(layout.level[1].width, 16);
   CHECK_EQ(layout.level[1].height, 4);
   CHECK_EQ(layout.level[1].depth, 8);
   CHECK_EQ(powervr_layout_element_offset(&layout, 1, 0, 0, 4, 0), 33024);
   CHECK_EQ(powervr_layout_element_offset(&layout, 1, 0, 4, 0, 0), 33280);
   CHECK_EQ(layout.level[2].offset, 36864);
   CHECK_EQ(layout.total_size, 37888);

   /* 28x22 2D array: levels 2 and 3 have their own padded extents, while the
    * chain footprint keeps halving the padded base.
    */
   if (!powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 28, 22, 1, 5,
                            4, true, 4096, 1)) {
      CHECK(false);
      return;
   }
   CHECK_EQ(layout.level[1].width, 16);
   CHECK_EQ(layout.level[1].height, 16);
   CHECK_EQ(layout.level[2].width, 8);
   CHECK_EQ(layout.level[2].height, 8);
   CHECK_EQ(layout.level[3].width, 4);
   CHECK_EQ(layout.level[3].height, 2);
   CHECK_EQ(layout.level[4].width, 1);
   CHECK_EQ(layout.level[4].height, 1);
   CHECK_EQ(layout.level[2].offset, 5120);
   CHECK_EQ(layout.layer_stride, 8192);
   CHECK_EQ(layout.total_size, 5 * 8192);
}

static void
test_layout(void)
{
   struct powervr_layout layout;

   /* RGBA8 7x5 with a full mip chain: the twiddled base is 8x8 and each level
    * follows the previous one: 256 + 64 + 16 + 4 = 340 bytes.
    */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 7, 5, 1, 1,
                             3, true, 4096, 1));
   CHECK_EQ(layout.levels, 4);
   CHECK_EQ(layout.level[0].offset, 0);
   CHECK_EQ(layout.level[1].offset, 256);
   CHECK_EQ(layout.level[2].offset, 320);
   CHECK_EQ(layout.level[3].offset, 336);
   CHECK_EQ(layout.total_size, 340);

   /* 2D Morton order, Y is the low bit of each pair. */
   CHECK_EQ(powervr_layout_element_offset(&layout, 0, 0, 0, 0, 0), 0);
   CHECK_EQ(powervr_layout_element_offset(&layout, 0, 0, 0, 0, 1), 4);
   CHECK_EQ(powervr_layout_element_offset(&layout, 0, 0, 0, 1, 0), 8);
   CHECK_EQ(powervr_layout_element_offset(&layout, 0, 0, 0, 1, 1), 12);
   CHECK_EQ(powervr_layout_element_offset(&layout, 0, 0, 0, 2, 0), 32);
   CHECK_EQ(powervr_layout_element_offset(&layout, 0, 0, 0, 0, 2), 16);

   /* 3x7 -> 1x3 -> 1x1: keep the original padded footprints but use
    * consecutive texels on the live axis. Verify both copy directions.
    */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 3, 7, 1, 1,
                             2, true, 4096, 1));
   CHECK_EQ(layout.level[1].offset, 128);
   CHECK_EQ(layout.level[2].offset, 160);
   CHECK_EQ(layout.total_size, 168);
   CHECK_EQ(powervr_layout_element_offset(&layout, 1, 0, 0, 0, 2), 136);
   const uint8_t rows[3][4] = { { 1, 2, 3, 4 }, { 5, 6, 7, 8 }, { 9, 10, 11, 12 } };
   uint8_t texels[168] = { 0 }, readback[3][4];
   powervr_layout_copy_in(&layout, texels, 1, 0, 0, 0, 0, 1, 3, 1,
                          rows, sizeof(rows[0]), sizeof(rows));
   CHECK(!memcmp(texels + 128, rows, sizeof(rows)));
   CHECK_EQ(texels[144], 0);
   powervr_layout_copy_out(&layout, texels, 1, 0, 0, 0, 0, 1, 3, 1,
                           readback, sizeof(readback[0]), sizeof(readback));
   CHECK(!memcmp(readback, rows, sizeof(rows)));
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 7, 3, 1, 1,
                             2, true, 4096, 1));
   CHECK_EQ(powervr_layout_element_offset(&layout, 1, 0, 0, 2, 0), 136);
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 3, 7, 1, 5,
                             2, true, 4096, 1));
   CHECK_EQ(layout.level[1].offset, 128);
   CHECK_EQ(layout.level[2].offset, 160);
   CHECK_EQ(layout.layer_stride, 4096);
   CHECK_EQ(layout.total_size, 5 * 4096);
   CHECK_EQ(powervr_layout_element_offset(&layout, 1, 4, 0, 0, 2),
            4 * 4096 + 136);
   uint8_t array_texels[5 * 4096] = { 0 };
   powervr_layout_copy_in(&layout, array_texels, 1, 4, 0, 0, 0, 1, 3, 1,
                          rows, sizeof(rows[0]), sizeof(rows));
   CHECK(!memcmp(array_texels + 4 * 4096 + 128, rows, sizeof(rows)));
   CHECK_EQ(array_texels[4 * 4096 + 144], 0);
   CHECK_EQ(array_texels[3 * 4096 + 136], 0);
   powervr_layout_copy_out(&layout, array_texels, 1, 4, 0, 0, 0, 1, 3, 1,
                           readback, sizeof(readback[0]), sizeof(readback));
   CHECK(!memcmp(readback, rows, sizeof(rows)));

   /* A cube face holds a full chain and faces are page aligned. */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 8, 8, 1, 6,
                             3, true, 4096, 1));
   CHECK_EQ(layout.total_size, 6 * 4096);
   CHECK_EQ(powervr_layout_element_offset(&layout, 0, 1, 0, 0, 0), 4096);

   /* Linear 2D keeps the logical extent with a 64-byte aligned pitch. */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 7, 5, 1, 1,
                             0, false, 4096, 1));
   CHECK_EQ(layout.levels, 1);
   CHECK_EQ(layout.level[0].pitch, 64);
   CHECK_EQ(layout.total_size, 64 * 5);
   CHECK_EQ(powervr_layout_element_offset(&layout, 0, 0, 0, 3, 2), 2 * 64 + 12);

   /* ETC2 RGB8 is 8 bytes per 4x4 block. */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_ETC2_RGB8, 16, 8, 1, 1, 0,
                             true, 4096, 1));
   CHECK_EQ(layout.block_w, 4);
   CHECK_EQ(layout.block_h, 4);
   CHECK_EQ(layout.block_bytes, 8);
   /* 4x2 blocks round up to 4x2 (POT) x 8 bytes. */
   CHECK_EQ(layout.total_size, 4 * 2 * 8);
}

/* The point sampler must be normalized clamp-to-border with a zero LOD bias
 * and point filtering; the previous literal set the non-normalized bit.
 */
static void
test_point_sampler(void)
{
   uint32_t words[4] = { 0 };

   powervr_pack_point_sampler(words);

   /* TEXSTATE_SAMPLER_WORD0 = 0x04004801df800fff, SAMPLER_WORD1 = 0. */
   CHECK_EQ(words[0], 0xdf800fff);
   CHECK_EQ(words[1], 0x04004801);
   CHECK_EQ(words[2], 0);
   CHECK_EQ(words[3], 0);
}

static void
test_sampler_lod(const struct pvr_device_info *info)
{
   struct powervr_sampler_state sampler = { 0 };
   struct ROGUE_TEXSTATE_SAMPLER_WORD0 word;
   struct pipe_sampler_state state = {
      .min_img_filter = PIPE_TEX_FILTER_LINEAR,
      .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
      .max_lod = 3.0f,
   };

   powervr_pack_sampler(&sampler, &state, info);
   ROGUE_TEXSTATE_SAMPLER_WORD0_unpack(sampler.words, &word);
   CHECK_EQ(word.minfilter, ROGUE_TEXSTATE_FILTER_LINEAR);
   CHECK_EQ(word.magfilter, ROGUE_TEXSTATE_FILTER_POINT);
   CHECK(!word.mipfilter);
   CHECK_EQ(word.minlod, 0);
   CHECK_EQ(word.maxlod, 16); /* 0.25 in 4.6 fixed point. */

   state.max_lod = 0.0f;
   powervr_pack_sampler(&sampler, &state, info);
   ROGUE_TEXSTATE_SAMPLER_WORD0_unpack(sampler.words, &word);
   CHECK_EQ(word.maxlod, 0);

   state.min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST;
   state.max_lod = 3.0f;
   powervr_pack_sampler(&sampler, &state, info);
   ROGUE_TEXSTATE_SAMPLER_WORD0_unpack(sampler.words, &word);
   CHECK_EQ(word.maxlod, 3 * 64);

   /* The advertised max_texture_lod_bias is the DADJUST range. */
   state.lod_bias = 16.0f;
   powervr_pack_sampler(&sampler, &state, info);
   ROGUE_TEXSTATE_SAMPLER_WORD0_unpack(sampler.words, &word);
   CHECK_EQ(word.dadjust, ROGUE_TEXSTATE_DADJUST_MAX_UINT);

   state.lod_bias = -16.0f;
   powervr_pack_sampler(&sampler, &state, info);
   ROGUE_TEXSTATE_SAMPLER_WORD0_unpack(sampler.words, &word);
   CHECK_EQ(word.dadjust, ROGUE_TEXSTATE_DADJUST_MIN_UINT);
}

static void
test_border_table(const struct pvr_device_info *info)
{
   struct powervr_job_ctx job = { 0 };
   uint8_t *map = calloc(1, POWERVR_BORDER_TABLE_SIZE);
   CHECK(map != NULL);
   if (!map)
      return;
   job.border.map = map;

   powervr_border_table_init(&job, info);

   union pipe_color_union builtin = { .f = { 0.0f, 0.0f, 0.0f, 0.0f } };
   CHECK_EQ(powervr_border_table_get(&job, &builtin, false,
                                     PIPE_FORMAT_R8G8B8A8_UNORM, info), 0);
   CHECK_EQ(job.border_used, 0);

   union pipe_color_union custom = { .f = { 0.3f, 0.7f, 0.2f, 0.5f } };
   uint32_t first = powervr_border_table_get(&job, &custom, false,
                                             PIPE_FORMAT_R8G8B8A8_UNORM, info);
   CHECK(first >= PVR_BORDER_COLOR_TABLE_NR_BUILTIN_ENTRIES);
   CHECK(job.border_used & (UINT64_C(1) << first));
   CHECK_EQ(job.border_entries[first].refcount, 1);

   uint32_t second = powervr_border_table_get(&job, &custom, false,
                                              PIPE_FORMAT_R8G8B8A8_UNORM, info);
   CHECK_EQ(second, first);
   CHECK_EQ(job.border_entries[first].refcount, 2);

   uint32_t other_format = powervr_border_table_get(&job, &custom, false,
                                                    PIPE_FORMAT_R8G8B8A8_SRGB, info);
   CHECK(other_format != first);
   CHECK(other_format >= PVR_BORDER_COLOR_TABLE_NR_BUILTIN_ENTRIES);

   powervr_border_table_release(&job, first);
   CHECK_EQ(job.border_entries[first].refcount, 1);
   powervr_border_table_release(&job, first);
   CHECK(!(job.border_used & (UINT64_C(1) << first)));
   powervr_border_table_release(&job, other_format);
   CHECK_EQ(job.border_used, 0);

   /* ETC2 gather with a custom border colour enables the shader fixup and
    * carries the quantized alpha in the sampler metadata.
    */
   struct powervr_sampler_state sampler = { 0 };
   struct pipe_sampler_state state = {
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
      .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
      .min_img_filter = PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
      .border_color = custom,
      .border_color_format = PIPE_FORMAT_ETC2_RGB8,
   };
   sampler.border_index = powervr_border_table_get(&job, &custom, false,
                                                   state.border_color_format,
                                                   info);
   powervr_pack_sampler(&sampler, &state, info);
   uint32_t meta = sampler.meta[PCO_SAMPLER_META_COMPARE_OP];
   CHECK(meta & PCO_SAMPLER_BORDER_GATHER);
   CHECK_EQ((meta >> PCO_SAMPLER_BORDER_ALPHA_SHIFT) & 0xff, 128);
   CHECK_EQ(sampler.meta[PCO_SAMPLER_META_BORDER_R], fui(0.3f));
   CHECK_EQ(sampler.meta[PCO_SAMPLER_META_BORDER_G], fui(0.7f));
   CHECK_EQ(sampler.meta[PCO_SAMPLER_META_BORDER_B], fui(0.2f));

   /* Non-ETC2 formats rely on the custom palette entry instead. */
   state.border_color_format = PIPE_FORMAT_R8G8B8A8_UNORM;
   sampler.border_index = powervr_border_table_get(&job, &custom, false,
                                                   state.border_color_format,
                                                   info);
   powervr_pack_sampler(&sampler, &state, info);
   CHECK(!(sampler.meta[PCO_SAMPLER_META_COMPARE_OP] &
           PCO_SAMPLER_BORDER_GATHER));

   powervr_border_table_release(&job, sampler.border_index);
   free(map);
}

/* The X8 RGBX/BGRX/XRGB/XBGR scanout formats have no shared-table entry, so
 * the Gallium lookup must alias the matching A8 format. wlroots picks
 * DRM_FORMAT_XRGB8888 for its primary output buffer.
 */
static void
test_x8_formats(void)
{
   static const enum pipe_format formats[] = {
      PIPE_FORMAT_B8G8R8X8_UNORM,
      PIPE_FORMAT_R8G8B8X8_UNORM,
      PIPE_FORMAT_X8R8G8B8_UNORM,
      PIPE_FORMAT_X8B8G8R8_UNORM,
   };

   for (unsigned i = 0; i < ARRAY_SIZE(formats); i++) {
      const enum pipe_format format = formats[i];
      const struct pvr_format *pvr_format = powervr_rogue_format(format);

      CHECK(pvr_format != NULL);
      if (!pvr_format)
         continue;

      CHECK(pvr_format->bind & PVR_BIND_RENDER_TARGET);
      CHECK(pvr_format->bind & PVR_BIND_SAMPLER_VIEW);
      CHECK(powervr_format_is_renderable(format));
      /* The unused X byte is not alpha: sampling returns ONE. */
      CHECK(util_format_description(format)->swizzle[3] == PIPE_SWIZZLE_1);
   }
}

/* PDS section sizes cross the API in bytes and reach the hardware in
 * dwords. The sentinel values differ by 4x when the units are mixed up.
 */
static void
test_pds_size_units(void)
{
   struct powervr_pds_layout layout;

   CHECK(powervr_pds_upload_layout(20, 12, 0, &layout));
   /* 20 bytes align to 32 bytes, 8 dwords; 20 dwords would be 80 bytes. */
   CHECK_EQ(layout.code_start, 32);
   CHECK_EQ(layout.data_dwords, 8);
   CHECK_EQ(layout.code_dwords, 3);
   CHECK_EQ(layout.total_bytes, 32 + 16);

   CHECK(powervr_pds_upload_layout(16, 8, 0, &layout));
   CHECK_EQ(layout.code_start, 16);
   CHECK_EQ(layout.data_dwords, 4);
   CHECK_EQ(layout.code_dwords, 2);
   CHECK_EQ(layout.total_bytes, 16 + 16);

   CHECK(!powervr_pds_upload_layout(0, 0, 0, &layout));
}

/* DRM_FORMAT_BGRA8888 maps to A8R8G8B8_UNORM. The shared Rogue table has no
 * entry for it, so the Gallium driver supplies one; the TPU and PBE only
 * encode component sizes and the channel order stays in the format swizzle.
 */
static void
test_a8r8g8b8_format(void)
{
   const enum pipe_format format = PIPE_FORMAT_A8R8G8B8_UNORM;
   const struct util_format_description *desc = util_format_description(format);
   const struct pvr_format *pvr_format = powervr_rogue_format(format);

   CHECK(pvr_format != NULL);
   if (!pvr_format)
      return;

   CHECK(pvr_format->bind & PVR_BIND_SAMPLER_VIEW);
   CHECK(pvr_format->bind & PVR_BIND_RENDER_TARGET);
   CHECK(powervr_format_is_renderable(format));

   /* U8U8U8U8 TPU. Memory order is [A,R,G,B], so the logical RGBA selectors
    * are [Y,Z,W,X]; the USC packing already handles that and must not be
    * rotated again.
    */
   CHECK_EQ(powervr_rogue_format_tex_format(format),
            ROGUE_TEXSTATE_FORMAT_U8U8U8U8);
   CHECK_EQ(desc->swizzle[0], PIPE_SWIZZLE_Y);
   CHECK_EQ(desc->swizzle[1], PIPE_SWIZZLE_Z);
   CHECK_EQ(desc->swizzle[2], PIPE_SWIZZLE_W);
   CHECK_EQ(desc->swizzle[3], PIPE_SWIZZLE_X);

   /* The PBE packing follows the uniform 8-bit channel layout. */
   CHECK_EQ(powervr_format_pbe_packmode(format),
            ROGUE_PBESTATE_PACKMODE_U8U8U8U8);
   CHECK_EQ(powervr_format_pbe_accum_format(format), PVR_PBE_ACCUM_FORMAT_U8);
   CHECK_EQ(powervr_pbe_accum_dwords(format), 1);
}

static void
test_native_rt_formats(void)
{
   const struct {
      enum pipe_format format;
      uint32_t packmode;
      enum pvr_pbe_accum_format accum;
      unsigned dwords;
   } cases[] = {
      { PIPE_FORMAT_B5G6R5_UNORM, ROGUE_PBESTATE_PACKMODE_R5G6B5, PVR_PBE_ACCUM_FORMAT_U8, 1 },
      { PIPE_FORMAT_B5G5R5A1_UNORM, ROGUE_PBESTATE_PACKMODE_A1R5G5B5, PVR_PBE_ACCUM_FORMAT_U8, 1 },
      { PIPE_FORMAT_R8_UINT, ROGUE_PBESTATE_PACKMODE_U8, PVR_PBE_ACCUM_FORMAT_UINT8, 1 },
      { PIPE_FORMAT_R8_SINT, ROGUE_PBESTATE_PACKMODE_S8, PVR_PBE_ACCUM_FORMAT_SINT8, 1 },
      { PIPE_FORMAT_R8G8_UINT, ROGUE_PBESTATE_PACKMODE_U8U8, PVR_PBE_ACCUM_FORMAT_UINT8, 1 },
      { PIPE_FORMAT_R8G8_SINT, ROGUE_PBESTATE_PACKMODE_S8S8, PVR_PBE_ACCUM_FORMAT_SINT8, 1 },
      { PIPE_FORMAT_R8G8B8A8_UINT, ROGUE_PBESTATE_PACKMODE_U8U8U8U8, PVR_PBE_ACCUM_FORMAT_UINT8, 1 },
      { PIPE_FORMAT_R8G8B8A8_SINT, ROGUE_PBESTATE_PACKMODE_S8S8S8S8, PVR_PBE_ACCUM_FORMAT_SINT8, 1 },
      { PIPE_FORMAT_R16_UINT, ROGUE_PBESTATE_PACKMODE_U16, PVR_PBE_ACCUM_FORMAT_UINT16, 1 },
      { PIPE_FORMAT_R16_SINT, ROGUE_PBESTATE_PACKMODE_S16, PVR_PBE_ACCUM_FORMAT_SINT16, 1 },
      { PIPE_FORMAT_R16G16_UINT, ROGUE_PBESTATE_PACKMODE_U16U16, PVR_PBE_ACCUM_FORMAT_UINT16, 1 },
      { PIPE_FORMAT_R16G16_SINT, ROGUE_PBESTATE_PACKMODE_S16S16, PVR_PBE_ACCUM_FORMAT_SINT16, 1 },
      { PIPE_FORMAT_R16G16B16A16_UINT, ROGUE_PBESTATE_PACKMODE_U16U16U16U16, PVR_PBE_ACCUM_FORMAT_UINT16, 2 },
      { PIPE_FORMAT_R16G16B16A16_SINT, ROGUE_PBESTATE_PACKMODE_S16S16S16S16, PVR_PBE_ACCUM_FORMAT_SINT16, 2 },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      const enum pipe_format format = cases[i].format;
      const struct pvr_format *hw = powervr_rogue_format(format);
      CHECK(hw && (hw->bind & PVR_BIND_RENDER_TARGET));
      CHECK(hw && (hw->bind & PVR_BIND_SAMPLER_VIEW));
      CHECK(powervr_rogue_format_tex_format(format) != ROGUE_TEXSTATE_FORMAT_INVALID);
      CHECK(powervr_format_is_renderable(format));
      CHECK_EQ(powervr_format_pbe_packmode(format), cases[i].packmode);
      CHECK_EQ(powervr_format_pbe_accum_format(format), cases[i].accum);
      CHECK_EQ(powervr_pbe_accum_dwords(format), cases[i].dwords);
   }
}

static void
test_cdm_end(void)
{
   const struct powervr_pds_upload fence = {
      .data_offset = 0x120, .code_offset = 0x140, .data_size = 4,
   };
   uint32_t words[16] = { 0 };
   struct powervr_packet_cursor dst = { words, words + 8 };
   words[8] = 0xfeedface;
   powervr_cdm_emit_end(&dst, &fence);
   CHECK_EQ(dst.next - words, 8);
   CHECK_EQ(words[0], 7); /* 1 data unit, ANY, fence */
   CHECK_EQ(words[1], 0x126); /* data, PDS dependency, shared */
   CHECK_EQ(words[2], 0x140);
   CHECK_EQ(words[3], 0);
   CHECK_EQ(words[4], 0);
   CHECK_EQ(words[5], 0);
   CHECK_EQ(words[6], 8u << 27);
   CHECK_EQ(words[7], 2u << 30);
   CHECK_EQ(words[8], 0xfeedface);
}

/* The CDM context store/terminate/resume fields take 16-byte units, while
 * the PDS data size is tracked in dwords. Dividing dwords by the byte unit
 * truncates 4 DW to zero; the conversion must go through bytes.
 */
static void
test_cdm_pds_data_units(void)
{
   CHECK_EQ(powervr_cdm_pds_data_units(0), 0);
   CHECK_EQ(powervr_cdm_pds_data_units(1), 1);
   CHECK_EQ(powervr_cdm_pds_data_units(4), 1);
   CHECK_EQ(powervr_cdm_pds_data_units(5), 2);
   CHECK_EQ(powervr_cdm_pds_data_units(8), 2);
   CHECK_EQ(powervr_cdm_pds_data_units(16), 4);
}

/* The KMD stream header carries the main stream length (where the extended
 * header starts), not the total submit size. On GE8320 with BRN49927 that is
 * 36 main / 44 total bytes.
 */
static void
test_cdm_fw_stream(const struct pvr_device_info *info)
{
   const struct powervr_compute_ctx compute = {
      .state.addr = PVR_DEV_ADDR(0x23456000),
      .usc_unified_size = 3,
      .sr[0].load_pds.data_size = 5,
   };
   const uint32_t expected[] = {
      36, 0, 0x1000, 0, 0x12345000, 0, 0x23456000, 0,
      3u << 21 | 1u << 20 | 2u << 11 | 2u << 1, 1, 0x20,
   };
   const struct pvr_device_info no_quirk = { 0 };
   for (unsigned quirk = 0; quirk < 2; quirk++) {
      uint32_t words[POWERVR_CDM_FW_WORDS];
      memset(words, 0xa5, sizeof(words));
      const uint32_t bytes = powervr_compute_pack_fw_stream(quirk ? info : &no_quirk,
         &compute, PVR_DEV_ADDR(0x4000), PVR_DEV_ADDR(0x12345000), 17, words);
      CHECK_EQ(bytes, quirk ? 44 : 36);
      CHECK(!memcmp(words, expected, bytes));
      CHECK_EQ(words[bytes / 4], 0xa5a5a5a5);
   }
}

/* Finite Gallium timeouts are durations; the syncobj wait takes an absolute
 * CLOCK_MONOTONIC deadline. Zero is a poll and infinite is the far future.
 */
static void
test_fence_deadline(void)
{
   CHECK_EQ(powervr_fence_deadline(1234, 0), 0);
   CHECK_EQ(powervr_fence_deadline(-5, 0), 0);

   CHECK_EQ(powervr_fence_deadline(1000, 500), 1500);
   CHECK_EQ(powervr_fence_deadline(0, 1), 1);

   /* Saturation, never a wrap into the past. */
   CHECK_EQ(powervr_fence_deadline(INT64_MAX - 10, 100), INT64_MAX);
   CHECK_EQ(powervr_fence_deadline(INT64_MAX, 1), INT64_MAX);

   CHECK_EQ(powervr_fence_deadline(42, OS_TIMEOUT_INFINITE), INT64_MAX);

   /* A negative "now" is not a monotonic timestamp; clamp before adding. */
   CHECK_EQ(powervr_fence_deadline(-100, 50), 50);
}

/* glDispatchComputeIndirect hands the CDM a device address of three dwords.
 * The record must be aligned and fully inside the buffer before its VA is
 * derived.
 */
static void
test_indirect_args(void)
{
   struct pipe_resource buf = {
      .target = PIPE_BUFFER,
      .width0 = 32,
   };
   struct pipe_resource tex = {
      .target = PIPE_TEXTURE_2D,
      .width0 = 32,
   };

   CHECK(!powervr_indirect_args_valid(NULL, 0));
   CHECK(!powervr_indirect_args_valid(&tex, 0));

   CHECK(powervr_indirect_args_valid(&buf, 0));
   CHECK(powervr_indirect_args_valid(&buf, 20));  /* 20 + 12 == 32 */
   CHECK(!powervr_indirect_args_valid(&buf, 24)); /* 24 + 12 > 32 */
   CHECK(!powervr_indirect_args_valid(&buf, 2));  /* unaligned */
   CHECK(!powervr_indirect_args_valid(&buf, UINT64_MAX));

   buf.width0 = 11;
   CHECK(!powervr_indirect_args_valid(&buf, 0));
}

/* Unified USC cache: two key spaces, one LRU, pins are never evicted. */
static void
test_usc_cache_policy(void)
{
   struct powervr_usc_cache c = { 0 };
   const enum powervr_usc_cache_space bg = POWERVR_USC_CACHE_BG;
   const enum powervr_usc_cache_space eot = POWERVR_USC_CACHE_EOT;
   const uint64_t clear = BITFIELD64_BIT(63) | 2;
   const uint64_t load = ((uint64_t)PIPE_FORMAT_R8G8B8A8_UNORM << 32) | 2;

   CHECK_EQ(sizeof(((struct powervr_batch *)0)->usc_cache_slots) * 8,
            POWERVR_USC_CACHE_SLOTS);
   CHECK_EQ(powervr_usc_cache_find(&c, bg, clear), POWERVR_USC_CACHE_SLOTS);
   c.entries[0] = (struct powervr_usc_cache_entry){
      .valid = true, .space = bg, .key = clear,
   };
   c.entries[1] = (struct powervr_usc_cache_entry){
      .valid = true, .space = eot, .key = clear,
   };
   CHECK_EQ(powervr_usc_cache_find(&c, bg, clear), 0);
   /* The same numeric key in the other space is a miss. */
   CHECK_EQ(powervr_usc_cache_find(&c, eot, clear), 1);
   /* Bit 63 separates clear from load. */
   CHECK(clear != load);
   CHECK_EQ(powervr_usc_cache_find(&c, bg, load), POWERVR_USC_CACHE_SLOTS);

   for (unsigned i = 0; i < POWERVR_USC_CACHE_SLOTS; i++) {
      c.entries[i] = (struct powervr_usc_cache_entry){
         .valid = true, .key = i, .pins = 1, .last_used = i + 1,
      };
   }
   /* Every slot is pinned: no victim, so the caller uses a private upload. */
   CHECK_EQ(powervr_usc_cache_victim(&c), POWERVR_USC_CACHE_SLOTS);
   CHECK_EQ(powervr_usc_cache_find(&c, bg, 63), 63);
   c.entries[63].pins = 0;
   CHECK_EQ(powervr_usc_cache_victim(&c), 63);
   c.entries[63].pins = 1;
   /* A pinned oldest entry is skipped, not evicted. */
   c.entries[0].pins = 0;
   CHECK_EQ(powervr_usc_cache_victim(&c), 0);
}

/* Patching a copy never mutates the shared template. */
static void
test_pds_template_patch_isolation(void)
{
   pdsc_program *t = pdsc_precomp_kick_usc_variant(NULL, 0);
   uint32_t a_map[16] = { 0 }, b_map[16] = { 0 }, again[16] = { 0 };
   struct pdsc_doutu_src0 a = { .exe_off = 0x1000, .temps = 3 };
   struct pdsc_doutu_src0 b = {
      .exe_off = 0x2000, .temps = 5,
      .sample_rate = PDSC_DOUTU_SAMPLE_RATE_FULL,
   };

   CHECK(t != NULL);
   pdsc_patch_kick_usc(t, &a, a_map);
   pdsc_patch_kick_usc(t, &b, b_map);
   CHECK(memcmp(a_map, b_map, sizeof(a_map)) != 0);
   pdsc_patch_kick_usc(t, &a, again);
   CHECK(memcmp(a_map, again, sizeof(a_map)) == 0);
   ralloc_free(t);
}

/* Consecutive identical scissor rows are reused; row 0 stays the default. */
static void
test_scissor_row_dedup(void)
{
   struct powervr_framebuffer_state fb = {
      .base = { .width = 800, .height = 600 },
   };
   struct powervr_batch batch = { .fb = &fb };
   const struct pipe_scissor_state full = { .maxx = 800, .maxy = 600 };
   const struct pipe_scissor_state a = {
      .minx = 10, .miny = 20, .maxx = 110, .maxy = 120,
   };
   const struct pipe_scissor_state b = { .maxx = 50, .maxy = 50 };
   const size_t row = 2 * sizeof(uint32_t);

   util_dynarray_init(&batch.scissor_rows, NULL);

   /* Row 0 is preserved even when the first box already equals it. */
   CHECK_EQ(powervr_batch_add_scissor(&batch, &full), 0);
   CHECK_EQ(batch.scissor_rows.size, row);

   CHECK_EQ(powervr_batch_add_scissor(&batch, &a), 1);
   CHECK_EQ(powervr_batch_add_scissor(&batch, &a), 1);
   CHECK_EQ(batch.scissor_rows.size, 2 * row);

   /* A changed row is emitted; going back is a new row. */
   CHECK_EQ(powervr_batch_add_scissor(&batch, &b), 2);
   CHECK_EQ(powervr_batch_add_scissor(&batch, &a), 3);
   CHECK_EQ(batch.scissor_rows.size, 4 * row);

   util_dynarray_fini(&batch.scissor_rows);
}

static void
test_depth_bias_row_dedup(void)
{
   struct powervr_batch batch = { 0 };
   const struct powervr_depth_bias a = { 0x1p-24f, -2.0f, -0.5f };
   const struct powervr_depth_bias b = { -0x1p-24f, 2.0f, 0.5f };

   util_dynarray_init(&batch.depth_bias_rows, NULL);
   CHECK_EQ(powervr_batch_add_depth_bias(&batch, &a), 0);
   CHECK_EQ(powervr_batch_add_depth_bias(&batch, &a), 0);
   CHECK_EQ(powervr_batch_add_depth_bias(&batch, &b), 1);
   CHECK_EQ(powervr_batch_add_depth_bias(&batch, &a), 2);
   CHECK_EQ(batch.depth_bias_rows.size, 9 * sizeof(uint32_t));
   util_dynarray_fini(&batch.depth_bias_rows);
}

static struct powervr_vs_pds_key
vs_pds_key(void)
{
   struct powervr_vs_pds_key key = { 0 };

   key.doutu_control = 0xabcd;
   key.flags = 3;
   key.dma_count = 2;
   key.vertex_id_register = 1;
   key.instance_id_register = 2;
   key.base_instance_register = 3;
   key.base_vertex_register = 4;
   key.dma[0] = (struct powervr_vs_pds_dma){
      .offset = 8,
      .stride = 16,
      .size_in_dwords = 1,
      .attrib_size_in_bytes = 4,
      .destination = 10,
      .binding_index = 0,
      .divisor = 1,
   };
   key.dma[1] = (struct powervr_vs_pds_dma){
      .offset = 12,
      .stride = 24,
      .flags = 1,
      .size_in_dwords = 2,
      .attrib_size_in_bytes = 8,
      .destination = 11,
      .binding_index = 1,
      .divisor = 3,
   };

   return key;
}

/* One changed generator input must change the key: a false hit would reuse
 * code built for another layout.
 */
static void
test_vs_pds_key(void)
{
   const struct powervr_vs_pds_key base = vs_pds_key();
   struct powervr_vs_pds_key a = base, b = base;

   CHECK(powervr_vs_pds_key_equal(&a, &b));

   b = base;
   b.dma[0].divisor = 2;
   CHECK(!powervr_vs_pds_key_equal(&a, &b));

   b = base;
   b.dma[1].offset = 13;
   CHECK(!powervr_vs_pds_key_equal(&a, &b));

   b = base;
   b.dma[1].stride = 32;
   CHECK(!powervr_vs_pds_key_equal(&a, &b));

   b = base;
   b.dma[1].binding_index = 0;
   CHECK(!powervr_vs_pds_key_equal(&a, &b));

   b = base;
   b.doutu_control++;
   CHECK(!powervr_vs_pds_key_equal(&a, &b));

   b = base;
   b.dma_count = 1;
   CHECK(!powervr_vs_pds_key_equal(&a, &b));

   b = base;
   b.view_index_register = 5;
   CHECK(!powervr_vs_pds_key_equal(&a, &b));
}

static struct pvr_vs_template *
vs_template(uint32_t data_dwords, uint32_t code_dwords, uint32_t reloc_count)
{
   const size_t bytes =
      pvr_vs_template_header_bytes(reloc_count) + data_dwords * 4;
   struct pvr_vs_template *t = MALLOC(bytes);

   CHECK(t != NULL);
   memset(t, 0, bytes);
   t->data_dwords = data_dwords;
   t->code_dwords = code_dwords;
   t->reloc_count = reloc_count;

   return t;
}

static void
test_vs_pds_cache(void)
{
   struct powervr_vs_pds_cache cache = { 0 };
   uint32_t *code = MALLOC(2 * sizeof(uint32_t));
   struct powervr_vs_pds_key key = vs_pds_key();

   code[0] = 0x11111111;
   code[1] = 0x22222222;

   CHECK(powervr_vs_pds_cache_find(&cache, &key) == NULL);

   CHECK(powervr_vs_pds_cache_insert(&cache, &key, vs_template(3, 2, 0),
                                      code) != NULL);
   CHECK(powervr_vs_pds_cache_find(&cache, &key) != NULL);

   /* Fill every slot, then one more: the least recently used key is evicted
    * and the rest still hit.
    */
   for (unsigned i = 0; i < POWERVR_VS_PDS_CACHE_ENTRIES; i++) {
      key.dma[0].divisor = 100 + i;
      CHECK(powervr_vs_pds_cache_insert(&cache, &key, vs_template(3, 2, 0),
                                         MALLOC(2 * sizeof(uint32_t))) != NULL);
   }

   /* The original entry was the least recently used one. */
   key.dma[0].divisor = 0;
   CHECK(powervr_vs_pds_cache_find(&cache, &key) == NULL);
   key.dma[0].divisor = 100;
   CHECK(powervr_vs_pds_cache_find(&cache, &key) != NULL);

   powervr_vs_pds_cache_fini(&cache);
}

/* Every offset is validated in release builds: a bad relocation must not
 * write past the uploaded data section.
 */
static void
test_vs_pds_patch(void)
{
   struct pvr_vs_template *t = vs_template(8, 1, 4);
   uint32_t *data = pvr_vs_template_data(t);
   struct pvr_vs_binding bindings[2] = {
      { .addr = PVR_DEV_ADDR(0x1000), .bound = true },
      { .addr = PVR_DEV_ADDR(0x2000), .bound = true, .stride = 32 },
   };
   struct pvr_vs_patch_args args = {
      .bindings = bindings,
      .binding_count = 2,
      .base_instance = 9,
      .base_vertex = 0,
      .usc_addr = 0x4000,
      .usc_heap_base = 0x1000,
      .usc_heap_size = 0x10000,
   };
   uint32_t out[8] = { 0 };

   t->doutu_control = 1;
   data[0] = 0xdeadbeef;
   t->relocs[0] = (struct pvr_vs_reloc){
      .dw = 1, .kind = PVR_VS_BASE_INSTANCE,
   };
   t->relocs[1] = (struct pvr_vs_reloc){
      .dw = 2, .kind = PVR_VS_VB_ADDR, .binding = 1, .addend = 4,
   };
   t->relocs[2] = (struct pvr_vs_reloc){
      .dw = 4, .kind = PVR_VS_VB_STRIDE, .binding = 1,
   };
   t->relocs[3] = (struct pvr_vs_reloc){
      .dw = 6, .kind = PVR_VS_DOUTU,
   };

   CHECK(pvr_vs_template_patch(t, &args, out, 8));
   CHECK_EQ(out[0], 0xdeadbeef);
   CHECK_EQ(out[1], 9);
   CHECK_EQ(out[2], 0x2004);
   CHECK_EQ(out[3], 0);
   CHECK_EQ(out[4], 32);
   CHECK_EQ(out[6], 0x4001);
   CHECK_EQ(out[7], 0);

   /* Upper-address bits above 4 GiB are preserved for both VAs. */
   bindings[1].addr = PVR_DEV_ADDR(0x123450000);
   args.usc_addr = 0x1000000400;
   args.usc_heap_base = 0x1000000000;
   CHECK(pvr_vs_template_patch(t, &args, out, 8));
   CHECK_EQ(out[2], 0x23450004);
   CHECK_EQ(out[3], 0x1);
   CHECK_EQ(out[6], 0x401);

   /* Same low bits in an unrelated 4 GiB window: rejected. */
   args.usc_addr = 0x2000000400;
   CHECK(!pvr_vs_template_patch(t, &args, out, 8));

   /* Unaligned USC entry: rejected. */
   args.usc_addr = 0x1000000402;
   CHECK(!pvr_vs_template_patch(t, &args, out, 8));

   /* 32-bit write past the end. */
   t->relocs[0] = (struct pvr_vs_reloc){ .dw = 8, .kind = PVR_VS_BASE_VERTEX };
   CHECK(!pvr_vs_template_patch(t, &args, out, 8));
   /* 64-bit write that would cross the end. */
   t->relocs[0] = (struct pvr_vs_reloc){ .dw = 7, .kind = PVR_VS_DOUTU };
   args.usc_addr = 0x4000;
   args.usc_heap_base = 0x1000;
   CHECK(!pvr_vs_template_patch(t, &args, out, 8));
   t->relocs[0] = (struct pvr_vs_reloc){ .dw = 6, .kind = PVR_VS_DOUTU };
   CHECK(pvr_vs_template_patch(t, &args, out, 8));
   /* 32-bit base vertex at the same offset only touches one dword. */
   t->reloc_count = 1;
   out[7] = 0x55;
   t->relocs[0] = (struct pvr_vs_reloc){ .dw = 7, .kind = PVR_VS_BASE_VERTEX };
   args.base_vertex = 1;
   CHECK(pvr_vs_template_patch(t, &args, out, 8));
   CHECK_EQ(out[7], 1);
   t->reloc_count = 4;

   /* Binding index outside the bound vertex buffer set. */
   t->relocs[0] = (struct pvr_vs_reloc){
      .dw = 0, .kind = PVR_VS_VB_ADDR, .binding = 2,
   };
   CHECK(!pvr_vs_template_patch(t, &args, out, 8));

   /* Unknown relocation kind. */
   t->relocs[0].kind = 0xff;
   CHECK(!pvr_vs_template_patch(t, &args, out, 8));

   /* Robust fetch falls back when the attribute does not fit, and the
    * DDMADT msize covers the last whole stride.
    */
   t->relocs[0] = (struct pvr_vs_reloc){
      .dw = 0, .kind = PVR_VS_ROBUST_ADDR, .binding = 1, .addend = 0,
      .attrib_bytes = 4, .dma_dwords = 1, .fallback_offset = 16,
   };
   t->relocs[1] = (struct pvr_vs_reloc){
      .dw = 2, .kind = PVR_VS_DDMADT_MSIZE, .binding = 1, .addend = 0,
      .attrib_bytes = 4, .dma_dwords = 1,
   };
   args.robust_addr = PVR_DEV_ADDR(0x8000);
   args.robust_size = 64;
   bindings[1].addr = PVR_DEV_ADDR(0x2000);
   bindings[1].size = 64;
   bindings[1].stride = 16;
   CHECK(pvr_vs_template_patch(t, &args, out, 8));
   CHECK_EQ(out[0], 0x2000);
   /* last = ((64 - 0 - 4) / 16) * 16 = 48; msize = 48 + 4 = 52. */
   CHECK_EQ(out[3], (1U | (52U << 1)));

   /* Attribute outside the effective bound: robust address is used. */
   bindings[1].size = 2;
   CHECK(pvr_vs_template_patch(t, &args, out, 8));
   CHECK_EQ(out[0], 0x8000 + 16);
   CHECK_EQ(out[3], (1U | (4U << 1)));

   /* Fallback outside the robustness buffer allocation: rejected. */
   args.robust_size = 8;
   CHECK(!pvr_vs_template_patch(t, &args, out, 8));

   FREE(t);
}


/* Dirty groups are a shadow for the fast draw path: a change invalidates the
 * pinned variant, a shader change fans out, and only a successful draw
 * commits the shadow.
 */
static void
test_dirty_groups(void)
{
   struct powervr_context ctx = { 0 };

   powervr_dirty_descriptor(&ctx, MESA_SHADER_COMPUTE);
   CHECK_EQ(ctx.draw_dirty, 0);
   powervr_dirty_mark(&ctx, POWERVR_DIRTY_VFETCH);
   CHECK_EQ(ctx.draw_dirty, POWERVR_DIRTY_VFETCH);
   powervr_dirty_descriptor(&ctx, MESA_SHADER_FRAGMENT);
   CHECK_EQ(ctx.draw_dirty, POWERVR_DIRTY_VFETCH | POWERVR_DIRTY_FS_DESC);
   powervr_dirty_mark(&ctx, POWERVR_DIRTY_ALL);
   CHECK_EQ(ctx.draw_dirty, BITFIELD_MASK(7));
}

/* External backing uses the real row pitch and storage rows; the layout is
 * the single source of mip/layer geometry.
 */
static void
test_layout_external_pitch(void)
{
   struct powervr_layout layout;

   /* RGBA8 7x5 with an externally supplied pitch of 128 bytes. */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 7, 5, 1, 1,
                             0, false, 4096, 1));
   CHECK_EQ(powervr_layout_pitch(&layout, 0), 64);
   CHECK(powervr_layout_set_linear_2d_pitch(&layout, 128, 5));
   CHECK_EQ(layout.total_size, 640);
   /* First row at offset 0x1180, pixel (3,2) at 0x128c: 0x1180 + 2*128 + 12. */
   CHECK_EQ(powervr_layout_element_offset(&layout, 0, 0, 0, 3, 2), 268);
   CHECK_EQ(0x1180 + powervr_layout_element_offset(&layout, 0, 0, 0, 3, 2),
            0x128c);

   /* Too small for the logical row, no storage rows, and a twiddled layout
    * cannot be externally strided.
    */
   CHECK(!powervr_layout_set_linear_2d_pitch(&layout, 24, 5));
   CHECK(!powervr_layout_set_linear_2d_pitch(&layout, 128, 0));
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 7, 5, 1, 1,
                             0, true, 4096, 1));
   CHECK(!powervr_layout_set_linear_2d_pitch(&layout, 128, 5));

   /* The twiddled reporting pitch is the packed row width, not a CPU stride. */
   CHECK_EQ(powervr_layout_pitch(&layout, 0), 8 * 4);

   /* ZLS padding: 32x32 tiles and the sample multiplier are part of the
    * storage span.
    */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_Z16_UNORM, 20, 5, 1, 1, 0,
                             false, 4096, 4));
   CHECK(powervr_layout_set_linear_2d_pitch(&layout, 64, 32));
   CHECK_EQ(layout.total_size, 64 * 32 * 4);

   /* Invalid mip count and unrepresentable extents are rejected, never
    * clamped to the last level.
    */
   CHECK(!powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 7, 5, 1, 1,
                              PIPE_MAX_TEXTURE_LEVELS, true, 4096, 1));
   CHECK(!powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, UINT32_MAX,
                              5, 1, 1, 0, true, 4096, 1));
   /* Arrays need a real layer alignment. */
   CHECK(!powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 7, 5, 1, 2,
                              0, true, 0, 1));
}

static void
test_blit_zs(void)
{
   const enum pipe_format formats[] = {
      PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_FORMAT_Z32_FLOAT_S8X24_UINT,
      PIPE_FORMAT_Z16_UNORM,
   };
   const unsigned masks[] = { PIPE_MASK_Z, PIPE_MASK_S, PIPE_MASK_ZS };
   static uint8_t src[96 * 64 * 8 * 4], dst[4096 * 16], expect[sizeof(dst)];

   for (unsigned f = 0; f < ARRAY_SIZE(formats); f++) {
      const unsigned bs = util_format_get_blocksize(formats[f]);
      const unsigned stencil = f ? 4 : 3;
      for (unsigned samples = 1; samples <= 4; samples *= 2) {
         const bool mip = samples == 1;
         const int width = mip ? 3 : 67, height = mip ? 3 : 35;
         struct powervr_resource s = { .base = {
            .target = mip ? PIPE_TEXTURE_2D_ARRAY : PIPE_TEXTURE_2D,
            .format = formats[f], .width0 = mip ? 6 : width,
            .height0 = mip ? 6 : height, .depth0 = 1, .array_size = mip ? 2 : 1,
            .last_level = mip,
         } };
         struct powervr_resource d = { .base = s.base };
         CHECK(powervr_layout_init(&s.layout, formats[f], s.base.width0,
                 s.base.height0, 1, s.base.array_size, mip, mip, 64, samples));
         CHECK(powervr_layout_init(&d.layout, formats[f], d.base.width0,
                 d.base.height0, 1, d.base.array_size, mip, mip, 64, 1));
         if (!mip) {
            CHECK(powervr_layout_set_linear_2d_pitch(&s.layout, 96 * bs, 64));
            CHECK(powervr_layout_set_linear_2d_pitch(&d.layout, 96 * bs, 64));
         }
         CHECK(s.layout.total_size <= sizeof(src) && d.layout.total_size <= sizeof(dst));
         const int dst_width = mip ? 2 : width;
         struct pipe_blit_info info = {
            .src = { &s.base, mip, { .x = width, .y = height, .z = mip,
                     .width = -width, .height = -height, .depth = 1 }, formats[f] },
            .dst = { &d.base, mip, { .z = mip, .width = dst_width,
                     .height = height, .depth = 1 }, formats[f] },
            .scissor_enable = true, .scissor = {1, 1, width + 1, height + 1},
         };
         /* Distinct bytes for sample zero and all other samples/padding.
          * Strided ZLS groups all samples of (x,y), even across padded
          * tile boundaries.
          */
         memset(src, 0xd7, sizeof(src));
         for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
               const uint64_t in = mip ? powervr_layout_element_offset(&s.layout,
                                           1, 1, 0, x, y)
                                       : (y * 96 + x) * samples * bs;
               memset(src + in, 1 + (x + width * y) % 191, bs);
            }
         }
         for (unsigned m = 0; m < ARRAY_SIZE(masks); m++) {
            memset(dst, 0xee, sizeof(dst));
            memset(expect, 0xee, sizeof(expect));
            info.mask = masks[m];
            if (f == 2 && m != 0) {
               CHECK(!powervr_blit_cpu_copy(&info, dst, src));
               continue;
            }
            for (int y = 1; y < height; y++) {
               for (int x = 1; x < dst_width; x++) {
                  const uint64_t out = powervr_layout_element_offset(&d.layout,
                                            mip, mip, 0, x, y);
                  const int sx = width - 1 - ((2 * x + 1) * width / (2 * dst_width));
                  const uint8_t value = 1 + (sx + width * (height - 1 - y)) % 191;
                  for (unsigned b = 0; b < bs; b++) {
                     if (m == 2 || (m == 0 && b < stencil) || (m == 1 && b == stencil))
                        expect[out + b] = value;
                  }
               }
            }
            CHECK(powervr_blit_cpu_copy(&info, dst, src));
            CHECK(!memcmp(dst, expect, sizeof(dst)));
         }
      }
   }
}

static void
test_blit_integer_color(void)
{
   const int16_t pixels[] = { -32768, -32494, 128, 32767 };
   const enum pipe_format dst_formats[] = {
      PIPE_FORMAT_R8_SINT, PIPE_FORMAT_R32_SINT, PIPE_FORMAT_R8G8B8A8_SINT,
      PIPE_FORMAT_R32_UINT,
   };
   struct powervr_resource s = { .base = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_R16_SINT,
      .width0 = 4, .height0 = 1, .depth0 = 1, .array_size = 1,
   } };
   CHECK(powervr_layout_init(&s.layout, s.base.format, 4, 1, 1, 1, 0,
                             false, 64, 1));
   uint8_t src[64] = { 0 };
   memcpy(src, pixels, sizeof(pixels));

   for (unsigned i = 0; i < ARRAY_SIZE(dst_formats); i++) {
      struct powervr_resource d = { .base = s.base };
      d.base.format = dst_formats[i];
      CHECK(powervr_layout_init(&d.layout, d.base.format, 4, 1, 1, 1, 0,
                                false, 64, 1));
      uint8_t dst[64];
      memset(dst, 0x5a, sizeof(dst));
      const struct pipe_blit_info info = {
         .src = { &s.base, 0, { .x = 4, .width = -4, .height = 1, .depth = 1 }, s.base.format },
         .dst = { &d.base, 0, { .width = 4, .height = 1, .depth = 1 }, d.base.format },
         .mask = PIPE_MASK_RGBA, .scissor_enable = true, .scissor = { 1, 0, 3, 1 },
         .swizzle_enable = i == 2,
         .swizzle = { PIPE_SWIZZLE_X, PIPE_SWIZZLE_0, PIPE_SWIZZLE_0, PIPE_SWIZZLE_1 },
      };
      if (i == 3) {
         CHECK(!powervr_blit_cpu_copy(&info, dst, src));
         continue;
      }
      CHECK(powervr_blit_cpu_copy(&info, dst, src));
      const unsigned bs = util_format_get_blocksize(d.base.format);
      CHECK_EQ(dst[0], 0x5a);
      CHECK_EQ(dst[3 * bs], 0x5a);
      for (unsigned x = 1; x <= 2; x++) {
         int32_t rgba[4];
         util_format_unpack_rgba(d.base.format, rgba, dst + x * bs, 1);
         CHECK_EQ(rgba[0], i == 1 ? pixels[3 - x] : (x == 1 ? 127 : -128));
         CHECK_EQ(rgba[1], 0);
         CHECK_EQ(rgba[2], 0);
         CHECK_EQ(rgba[3], 1);
      }
   }
}

/* READ and WRITE are independent DMA-BUF sync directions. */
static void
test_transfer_sync_flags(void)
{
   CHECK_EQ(powervr_transfer_sync_flags(0), 0);
   CHECK_EQ(powervr_transfer_sync_flags(PIPE_MAP_READ), DMA_BUF_SYNC_READ);
   CHECK_EQ(powervr_transfer_sync_flags(PIPE_MAP_WRITE), DMA_BUF_SYNC_WRITE);
   CHECK_EQ(powervr_transfer_sync_flags(PIPE_MAP_READ | PIPE_MAP_WRITE),
            DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE);
   /* UNSYNCHRONIZED changes ordering, not the requested cache directions. */
   CHECK_EQ(powervr_transfer_sync_flags(PIPE_MAP_READ |
                                       PIPE_MAP_UNSYNCHRONIZED),
            DMA_BUF_SYNC_READ);
}

/* Whole-primitive XFB accounting: each topology assembles a different
 * number of complete primitives, and restart splits index runs. */
static void
test_xfb_counts(void)
{
   uint64_t out = 0;

   CHECK(powervr_xfb_primitive_count(MESA_PRIM_POINTS, 5, &out));
   CHECK_EQ(out, 5);
   CHECK(powervr_xfb_primitive_count(MESA_PRIM_LINES, 5, &out));
   CHECK_EQ(out, 2);
   CHECK(powervr_xfb_primitive_count(MESA_PRIM_LINE_STRIP, 5, &out));
   CHECK_EQ(out, 4);
   CHECK(powervr_xfb_primitive_count(MESA_PRIM_LINE_STRIP, 0, &out));
   CHECK_EQ(out, 0);
   CHECK(powervr_xfb_primitive_count(MESA_PRIM_LINE_LOOP, 5, &out));
   CHECK_EQ(out, 5);
   CHECK(powervr_xfb_primitive_count(MESA_PRIM_LINE_LOOP, 1, &out));
   CHECK_EQ(out, 0);
   CHECK(powervr_xfb_primitive_count(MESA_PRIM_TRIANGLES, 8, &out));
   CHECK_EQ(out, 2);
   CHECK(powervr_xfb_primitive_count(MESA_PRIM_TRIANGLE_STRIP, 2, &out));
   CHECK_EQ(out, 0);
   CHECK(powervr_xfb_primitive_count(MESA_PRIM_TRIANGLE_STRIP, 5, &out));
   CHECK_EQ(out, 3);
   CHECK(powervr_xfb_primitive_count(MESA_PRIM_TRIANGLE_FAN, 5, &out));
   CHECK_EQ(out, 3);
   /* Unknown topologies are rejected, not treated as triangles. */
   CHECK(!powervr_xfb_primitive_count(MESA_PRIM_QUADS, 8, &out));

   /* Restart splits runs; consecutive and trailing cuts count empty runs. */
   {
      const uint16_t idx[] = { 1, 2, 0, 1, 2, 3, 0 };

      CHECK(powervr_xfb_count_restart(MESA_PRIM_TRIANGLE_STRIP, idx,
                                      ARRAY_SIZE(idx), 2, 0, &out));
      /* [1,2] = 0, [1,2,3] = 1, trailing empty run = 0. */
      CHECK_EQ(out, 1);
   }
   {
      /* A cut value that the u8 element width cannot represent never
       * matches.
       */
      const uint8_t idx[] = { 0xad, 0xde, 0xad, 0xde };

      CHECK(powervr_xfb_count_restart(MESA_PRIM_TRIANGLES, idx,
                                      ARRAY_SIZE(idx), 1, 0xdead, &out));
      CHECK_EQ(out, 1);
   }
   {
      const uint32_t idx[] = { 5, 6, 7, 0xffffffffu, 8, 9, 10 };

      CHECK(powervr_xfb_count_restart(MESA_PRIM_TRIANGLES, idx,
                                      ARRAY_SIZE(idx), 4, 0xffffffffu,
                                      &out));
      CHECK_EQ(out, 2);
   }
   /* Unaligned u16 loads and invalid element widths. */
   {
      const uint8_t raw[] = { 0xff, 1, 0, 2, 0, 3, 0, 0xff, 4, 0, 5, 0 };

      /* Elements: 0x01ff (cut), then five vertices -> one triangle. */
      CHECK(powervr_xfb_count_restart(MESA_PRIM_TRIANGLES, raw, 6, 2,
                                      0x01ff, &out));
      CHECK_EQ(out, 1);
      CHECK(!powervr_xfb_count_restart(MESA_PRIM_TRIANGLES, raw, 4, 3, 0,
                                       &out));
      CHECK(!powervr_xfb_count_restart(MESA_PRIM_TRIANGLES, NULL, 1, 2, 0,
                                       &out));
   }
}

/* Omitting slots from a load, store or clear cannot renumber the output
 * registers. Holes, on the other hand, consume no registers.
 */
static void
test_fb_color_plan(const struct pvr_device_info *info)
{
   struct powervr_framebuffer_state fb = { .nr_atts = 8 };
   const struct {
      unsigned slot;
      enum pipe_format format, output;
      unsigned reg, dwords;
   } cases[] = {
      { 1, PIPE_FORMAT_R8G8B8X8_UNORM, PIPE_FORMAT_R8G8B8A8_UNORM, 0, 1 },
      { 3, PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_FORMAT_R16G16B16A16_FLOAT, 2, 2 },
      { 4, PIPE_FORMAT_B5G5R5A1_UNORM, PIPE_FORMAT_B5G5R5A1_UNORM, 4, 1 },
      { 6, PIPE_FORMAT_R8_UNORM, PIPE_FORMAT_R8_UNORM, 5, 1 },
      { 7, PIPE_FORMAT_R32G32B32A32_UINT, PIPE_FORMAT_R32G32B32A32_UINT, 6, 4 },
   };
   for (unsigned j = 0; j < ARRAY_SIZE(cases); j++) {
      const unsigned i = cases[j].slot;
      fb.att[i].format = cases[j].format;
      powervr_fb_add_color_slot(&fb, i, info);
      CHECK_EQ(fb.color[i].format, cases[j].output);
      CHECK_EQ(fb.color[i].reg, cases[j].reg);
      CHECK_EQ(fb.color[i].clear_reg, cases[j].reg);
      CHECK_EQ(fb.color[i].dwords, cases[j].dwords);
   }
   CHECK_EQ(fb.color_mask, 0xda);
   CHECK_EQ(fb.nr_present, ARRAY_SIZE(cases));
   CHECK_EQ(fb.color_dwords, 10);

   /* An unsupported accumulator consumes no PBE registers, but explicit
    * clear still reserves its minimum one-dword slot.
    */
   struct powervr_framebuffer_state zero = { .nr_atts = 2 };
   zero.att[0].format = PIPE_FORMAT_NONE;
   zero.att[1].format = PIPE_FORMAT_R8G8B8A8_UNORM;
   powervr_fb_add_color_slot(&zero, 0, info);
   powervr_fb_add_color_slot(&zero, 1, info);
   CHECK_EQ(zero.color[0].dwords, 1);
   CHECK_EQ(zero.color[1].reg, 0);
   CHECK_EQ(zero.color[1].clear_reg, 1);
}

/* Bump arena reservation, chunk sizing and the shared PDS layout. */
static void
test_arena_bump(void)
{
   uint64_t offset = 0, next = 0;
   uint64_t size, va_alignment;
   bool oversize;

   /* First request starts at zero; the cursor then advances by the exact
    * payload, not by the alignment padding.
    */
   CHECK(powervr_arena_reserve(0, 65536, 16, 64, &offset, &next));
   CHECK_EQ(offset, 0);
   CHECK_EQ(next, 16);

   CHECK(powervr_arena_reserve(next, 65536, 1, 256, &offset, &next));
   CHECK_EQ(offset, 256);
   CHECK_EQ(next, 257);

   /* Exact fit and first spill. */
   CHECK(powervr_arena_reserve(65520, 65536, 16, 16, &offset, &next));
   CHECK_EQ(offset, 65520);
   CHECK_EQ(next, 65536);
   CHECK(!powervr_arena_reserve(65536, 65536, 1, 64, &offset, &next));

   /* A failed reserve changes nothing the caller can observe. */
   offset = 0xdead;
   next = 0xbeef;
   CHECK(!powervr_arena_reserve(0, 65536, 65537, 64, &offset, &next));
   CHECK_EQ(offset, 0xdead);
   CHECK_EQ(next, 0xbeef);

   /* Align wrap, zero size, non-power-of-two alignment. */
   CHECK(!powervr_arena_reserve(UINT64_MAX - 1, UINT64_MAX, 1, 64,
                                &offset, &next));
   CHECK(!powervr_arena_reserve(0, 65536, 0, 64, &offset, &next));
   CHECK(!powervr_arena_reserve(0, 65536, 16, 48, &offset, &next));
   CHECK(!powervr_arena_reserve(0, 65536, 16, 0, &offset, &next));

   /* Fixed chunk for a small request; oversize is exactly page rounded and
    * never rounded to the VA alignment.
    */
   CHECK(powervr_arena_chunk_size(POWERVR_ARENA_GENERAL, 16, 64, 4096,
                                  &size, &va_alignment, &oversize));
   CHECK_EQ(size, 65536);
   CHECK_EQ(va_alignment, 4096);
   CHECK(!oversize);

   CHECK(powervr_arena_chunk_size(POWERVR_ARENA_GENERAL, 65537, 64, 4096,
                                  &size, &va_alignment, &oversize));
   CHECK_EQ(size, 69632);
   CHECK(oversize);

   /* A VA alignment beyond the page is separate from the payload size. */
   CHECK(powervr_arena_chunk_size(POWERVR_ARENA_GENERAL, 16, 65536, 4096,
                                  &size, &va_alignment, &oversize));
   CHECK_EQ(size, 4096);
   CHECK_EQ(va_alignment, 65536);
   CHECK(oversize);

   CHECK(powervr_arena_chunk_size(POWERVR_ARENA_PDS, 80, 64, 4096,
                                  &size, &va_alignment, &oversize));
   CHECK_EQ(size, 16384);
   CHECK(!oversize);

   CHECK(!powervr_arena_chunk_size(POWERVR_ARENA_GENERAL, 0, 64, 4096,
                                   &size, &va_alignment, &oversize));
   CHECK(!powervr_arena_chunk_size(POWERVR_ARENA_GENERAL, 16, 0, 4096,
                                   &size, &va_alignment, &oversize));
   CHECK(!powervr_arena_chunk_size(POWERVR_ARENA_COUNT, 16, 64, 4096,
                                   &size, &va_alignment, &oversize));
   CHECK(!powervr_arena_chunk_size(POWERVR_ARENA_GENERAL,
                                   UINT64_MAX, 64, 4096,
                                   &size, &va_alignment, &oversize));

   /* Shared PDS section placement: 16-byte sections and an optional hint. */
   struct powervr_pds_layout layout;

   CHECK(powervr_pds_upload_layout(20, 12, 64, &layout));
   CHECK_EQ(layout.code_start, 64);
   CHECK_EQ(layout.total_bytes, 80);
   CHECK_EQ(layout.data_dwords, 8);
   CHECK_EQ(layout.code_dwords, 3);

   CHECK(powervr_pds_upload_layout(20, 12, 0, &layout));
   CHECK_EQ(layout.code_start, 32);
   CHECK_EQ(layout.total_bytes, 48);
   CHECK_EQ(layout.data_dwords, 8);

   /* No code section: the data rounding is the whole allocation. */
   CHECK(powervr_pds_upload_layout(20, 0, 0, &layout));
   CHECK_EQ(layout.code_start, 32);
   CHECK_EQ(layout.total_bytes, 32);
   CHECK_EQ(layout.code_dwords, 0);

   /* A hint below the data section is ignored, but must stay aligned. */
   CHECK(powervr_pds_upload_layout(40, 8, 16, &layout));
   CHECK_EQ(layout.code_start, 48);

   CHECK(!powervr_pds_upload_layout(20, 13, 0, &layout));
   CHECK(!powervr_pds_upload_layout(20, 12, 8, &layout));
   CHECK(!powervr_pds_upload_layout(0, 0, 0, &layout));
   CHECK(!powervr_pds_upload_layout(UINT32_MAX - 15, 16, 0, &layout));
}

/* 4-dword address-mode CB0 record: full 64-bit VA split into low/high words,
 * the range in DW2 (never the VA), and an explicit 32-bit bound. */
static void
test_cb0_address_record(void)
{
   uint32_t rec[4];

   memset(rec, 0xdead, sizeof(rec));
   CHECK(powervr_pack_cb_address_record(rec, PVR_DEV_ADDR(0x1fffffff0ULL),
                                        64, 32, 28));
   CHECK_EQ(rec[0], 0x10);
   CHECK_EQ(rec[1], 2);
   CHECK_EQ(rec[2], 28);
   CHECK_EQ(rec[3], 0);

   /* Range exactly to the end of the logical resource. */
   CHECK(powervr_pack_cb_address_record(rec, PVR_DEV_ADDR(0x1000), 64, 60, 4));
   CHECK_EQ(rec[0], 0x103c);
   CHECK_EQ(rec[1], 0);
   CHECK_EQ(rec[2], 4);

   /* Zero range is the unbound record, not an address. */
   CHECK(!powervr_pack_cb_address_record(rec, PVR_DEV_ADDR(0x1000), 64, 0, 0));
   /* Range past the logical size, offset past it, and offset+range wrap. */
   CHECK(!powervr_pack_cb_address_record(rec, PVR_DEV_ADDR(0x1000), 64, 0, 65));
   CHECK(!powervr_pack_cb_address_record(rec, PVR_DEV_ADDR(0x1000), 64, 68, 4));
   CHECK(!powervr_pack_cb_address_record(rec, PVR_DEV_ADDR(0x1000), 64, 32, 40));
   /* Offset addition must not carry out of 64 bits. */
   CHECK(!powervr_pack_cb_address_record(rec, PVR_DEV_ADDR(UINT64_MAX - 3),
                                        8, 4, 4));
   /* Dword alignment and the native 40-bit VA window. */
   CHECK(!powervr_pack_cb_address_record(rec, PVR_DEV_ADDR(0x1002), 64, 0, 4));
   CHECK(!powervr_pack_cb_address_record(rec, PVR_DEV_ADDR(1ULL << 40),
                                        64, 0, 4));
   /* Highest representable 40-bit address with a dword-aligned range. */
   CHECK(powervr_pack_cb_address_record(rec, PVR_DEV_ADDR((1ULL << 40) - 8),
                                        8, 0, 8));
   CHECK_EQ(rec[0], 0xfffffff8);
   CHECK_EQ(rec[1], 0xff);
}

struct cb0_stats {
   unsigned loads;
   unsigned max_components;
   unsigned multi_component;
   /* Constant offsets that would read past the declared range. */
   unsigned bad_offsets;
};

static void
cb0_scan(struct cb0_stats *st, nir_shader *nir, unsigned range)
{
   memset(st, 0, sizeof(*st));

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;

            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_ubo)
               continue;

            st->loads++;
            st->max_components = MAX2(st->max_components,
                                      intr->num_components);
            if (intr->num_components > 1)
               st->multi_component++;

            const unsigned lane_B = intr->def.bit_size / 8;
            if (nir_src_is_const(intr->src[1]) &&
                (range < lane_B ||
                 nir_src_as_uint(intr->src[1]) > range - lane_B))
               st->bad_offsets++;
         }
      }
   }
}

/* Run the real Gallium CB0 lowering on a hand-built shader and inspect the
 * result: no lane may be loaded without an in-range offset. */
static void
cb0_lower(nir_shader *nir, struct cb0_stats *st, unsigned range,
          bool inline_ubo)
{
   pco_data data = { 0 };
   struct powervr_lower_data lower = {
      .ubo_inline = inline_ubo,
      .ubo_size = range,
      .binding_count = POWERVR_UBO_BINDING_COUNT,
   };

   data.common.desc_sets[0].bindings =
      rzalloc_array(NULL, pco_binding_data, POWERVR_UBO_BINDING_COUNT);
   data.common.desc_sets[0].binding_count = POWERVR_UBO_BINDING_COUNT;

   CHECK(powervr_lower_nir_resources(nir, &data, &lower));
   nir_opt_constant_folding(nir);
   cb0_scan(st, nir, range);
   CHECK_EQ(st->bad_offsets, 0);

   ralloc_free(data.common.desc_sets[0].bindings);
}

static void
test_cb0_bound_nir(void)
{
   struct cb0_stats st;

   static const struct {
      const char *name;
      unsigned offset, range, lanes;
      bool inline_ubo;
   } cases[] = {
      { "cb0-full", 0, 16, 4, false },
      { "cb0-part", 12, 16, 1, false },
      { "cb0-out", 16, 16, 0, false },
      { "cb0-3B", 0, 3, 0, false },
      /* Inline reads shared registers, so the load stays wide. */
      { "cb0-inline", 12, 16, 4, true },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, NULL,
                                                     "%s", cases[i].name);
      nir_load_ubo(&b, 4, 32, nir_imm_int(&b, 0), nir_imm_int(&b, cases[i].offset),
                   .range = cases[i].range);

      cb0_lower(b.shader, &st, cases[i].range, cases[i].inline_ubo);
      CHECK_EQ(st.loads, cases[i].lanes != 0);
      CHECK_EQ(st.max_components, cases[i].lanes);
      CHECK_EQ(st.multi_component, cases[i].lanes > 1);
      ralloc_free(b.shader);
   }

   /* Dynamic offset: every surviving load is scalar and selected. */
   {
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, NULL,
                                                     "cb0-dyn");
      /* Not a constant instruction, so the pass takes the dynamic lane path
       * even though the value is 12.
       */
      nir_def *dyn = nir_iadd(&b, nir_imm_int(&b, 5), nir_imm_int(&b, 7));

      nir_load_ubo(&b, 4, 32, nir_imm_int(&b, 0), dyn, .range = 16);

      cb0_lower(b.shader, &st, 16, false);
      CHECK_EQ(st.loads, 4);
      CHECK_EQ(st.multi_component, 0);
      CHECK_EQ(st.max_components, 1);
      ralloc_free(b.shader);
   }

   /* load_ubo_vec4 element index overflow saturates instead of wrapping into
    * an in-range byte offset.
    */
   {
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, NULL,
                                                     "cb0-vec4-wrap");
      nir_load_ubo_vec4(&b, 4, 32, nir_imm_int(&b, 0),
                        nir_imm_int(&b, 0x0fffffff), .base = 16);

      cb0_lower(b.shader, &st, 16, false);
      CHECK(st.max_components <= 1);
      ralloc_free(b.shader);
   }
}

/* The fixed-function VS is internal but its legacy input semantics can be
 * sparse. Each input must follow its compact driver location, while an
 * explicit generic location on a hand-built shader stays untouched.
 */
static void
test_internal_vs_input_locations(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, NULL,
                                                  "ff-vs-inputs");
   nir_shader *vs = b.shader;

   CHECK(vs->info.internal);

   nir_variable *pos = nir_variable_create(vs, nir_var_shader_in,
                                           glsl_vec4_type(), "pos");
   pos->data.location = VERT_ATTRIB_POS;
   pos->data.driver_location = 0;
   nir_variable *tex = nir_variable_create(vs, nir_var_shader_in,
                                           glsl_vec4_type(), "tex0");
   tex->data.location = VERT_ATTRIB_TEX0;
   tex->data.driver_location = 1;
   nir_variable *gen = nir_variable_create(vs, nir_var_shader_in,
                                           glsl_vec4_type(), "generic5");
   gen->data.location = VERT_ATTRIB_GENERIC0 + 5;
   gen->data.driver_location = 5;

   powervr_nir_prepare(vs, NULL, true);

   CHECK_EQ(pos->data.location, VERT_ATTRIB_GENERIC0 + 0);
   CHECK_EQ(tex->data.location, VERT_ATTRIB_GENERIC0 + 1);
   CHECK_EQ(gen->data.location, VERT_ATTRIB_GENERIC0 + 5);

   /* Non-internal GLSL with sparse legacy semantics is compacted as well. */
   nir_builder c = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, NULL,
                                                  "gl-vs-inputs");
   nir_shader *gl_vs = c.shader;
   gl_vs->info.internal = false;
   nir_variable *color = nir_variable_create(gl_vs, nir_var_shader_in,
                                             glsl_vec4_type(), "color");
   color->data.location = VERT_ATTRIB_COLOR0;
   color->data.driver_location = 0;
   nir_variable *tex1 = nir_variable_create(gl_vs, nir_var_shader_in,
                                            glsl_vec4_type(), "tex0");
   tex1->data.location = VERT_ATTRIB_TEX0;
   tex1->data.driver_location = 1;

   powervr_nir_prepare(gl_vs, NULL, true);

   CHECK_EQ(color->data.location, VERT_ATTRIB_GENERIC0 + 0);
   CHECK_EQ(tex1->data.location, VERT_ATTRIB_GENERIC0 + 1);

   ralloc_free(vs);
   ralloc_free(gl_vs);
}

/* Scalar authority oracle for layout copies: one element at a time through
 * the exported Morton order.
 */
static void
twiddle_reference_copy_in(const struct powervr_layout *layout,
                          uint8_t *dst,
                          unsigned level,
                          unsigned layer,
                          unsigned x,
                          unsigned y,
                          unsigned z,
                          unsigned width,
                          unsigned height,
                          unsigned depth,
                          const uint8_t *src,
                          uint64_t src_stride,
                          uint64_t src_layer_stride)
{
   const unsigned bb = layout->block_bytes;

   for (unsigned dz = 0; dz < depth; dz++) {
      const unsigned elem_layer = layout->array_size > 1 ? layer + dz : layer;
      const unsigned elem_z = layout->array_size > 1 ? z : z + dz;

      for (unsigned dy = 0; dy < height; dy++) {
         for (unsigned dx = 0; dx < width; dx++) {
            const uint64_t offset =
               powervr_layout_element_offset(layout, level, elem_layer, elem_z,
                                             x + dx, y + dy);
            const uint8_t *s = src + dz * src_layer_stride + dy * src_stride +
                               (uint64_t)dx * bb;

            memcpy(dst + offset, s, bb);
         }
      }
   }
}

/* Compare upload and readback with the scalar oracle, checking canaries
 * in untouched texture storage and in the linear row/layer padding.
 */
static const char *twiddle_case;

static void
check_twiddle_upload(const struct powervr_layout *layout,
                     unsigned level,
                     unsigned layer,
                     unsigned x,
                     unsigned y,
                     unsigned z,
                     unsigned width,
                     unsigned height,
                     unsigned depth,
                     uint64_t src_stride,
                     uint64_t src_layer_stride)
{
   const unsigned bb = layout->block_bytes;
   const uint64_t src_size =
      (depth - 1) * src_layer_stride + (height - 1) * src_stride + width * bb;
   uint8_t *src = malloc(MAX2(src_size, 1));
   uint8_t *back = malloc(MAX2(src_size, 1));
   uint8_t *dst = malloc(MAX2(layout->total_size, 1));
   uint8_t *ref = malloc(MAX2(layout->total_size, 1));

   CHECK(src && back && dst && ref);
   if (!src || !back || !dst || !ref)
      goto out;

   for (uint64_t i = 0; i < src_size; i++)
      src[i] = (uint8_t)(i * 37 + 11);

   memcpy(back, src, src_size);
   for (unsigned dz = 0; dz < depth; dz++) {
      for (unsigned dy = 0; dy < height; dy++) {
         const uint64_t row = dz * src_layer_stride + dy * src_stride;
         memset(back + row, 0x3c, (uint64_t)width * bb);
      }
   }

   memset(dst, 0xa5, layout->total_size);
   memset(ref, 0xa5, layout->total_size);

   powervr_layout_copy_in(layout, dst, level, layer, x, y, z,
                          width, height, depth, src, src_stride,
                          src_layer_stride);
   twiddle_reference_copy_in(layout, ref, level, layer, x, y, z,
                             width, height, depth, src, src_stride,
                             src_layer_stride);

   if (memcmp(dst, ref, layout->total_size) != 0)
      fprintf(stderr, "FAIL twiddle case %s\n", twiddle_case ? twiddle_case : "?");

   CHECK(memcmp(dst, ref, layout->total_size) == 0);

   powervr_layout_copy_out(layout, ref, level, layer, x, y, z,
                           width, height, depth, back, src_stride,
                           src_layer_stride);
   CHECK(memcmp(back, src, src_size) == 0);

out:
   free(src);
   free(back);
   free(dst);
   free(ref);
}

static void
test_strided_twiddle_upload(void)
{
   struct powervr_layout layout;
   const uint64_t padded_stride = 40; /* 7 RGBA8 texels + 12 pad */

   /* 2D twiddled NPOT: full copy, an odd-origin crop with a padded source,
    * and the degenerate axes.
    */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 7, 5, 1, 1,
                             0, true, 4096, 1));
   twiddle_case = "2d-full";
   check_twiddle_upload(&layout, 0, 0, 0, 0, 0, 7, 5, 1, padded_stride,
                        padded_stride * 5);
   twiddle_case = "2d-crop";
   check_twiddle_upload(&layout, 0, 0, 1, 1, 0, 5, 3, 1, padded_stride,
                        padded_stride * 5);
   twiddle_case = "2d-1x1";
   check_twiddle_upload(&layout, 0, 0, 0, 0, 0, 1, 1, 1, padded_stride, 0);
   twiddle_case = "2d-corner";
   check_twiddle_upload(&layout, 0, 0, 6, 4, 0, 1, 1, 1, padded_stride, 0);

   /* Mip 1 of a mipmapped twiddled texture. */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 8, 8, 1, 1,
                             3, true, 4096, 1));
   twiddle_case = "mip1";
   check_twiddle_upload(&layout, 1, 0, 0, 0, 0, 3, 3, 1, 16, 64);

   /* Compressed ETC2: 4x4 texels per 8-byte block, odd block counts. */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_ETC2_RGB8, 16, 8, 1, 1, 0,
                             true, 4096, 1));
   twiddle_case = "etc2";
   check_twiddle_upload(&layout, 0, 0, 0, 0, 0, 4, 2, 1, 4 * 8, 2 * 4 * 8);

   /* Two array layers: depth walks layers, not volume slices. */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 8, 8, 1, 2,
                             0, true, 4096, 1));
   twiddle_case = "array2";
   check_twiddle_upload(&layout, 0, 0, 1, 2, 0, 4, 3, 2, padded_stride, 4096);

   /* 3D slices keep the scalar authority. */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 8, 8, 4, 1,
                             0, true, 4096, 1));
   twiddle_case = "3d";
   check_twiddle_upload(&layout, 0, 0, 1, 1, 1, 4, 4, 2, padded_stride,
                        padded_stride * 8);

   /* A logical source stride above 32 bits is carried whole: with one row it
    * is not dereferenced, and nothing is truncated into the copy.
    */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 7, 1, 1, 1,
                             0, true, 4096, 1));
   twiddle_case = "wide-stride";
   check_twiddle_upload(&layout, 0, 0, 0, 0, 0, 7, 1, 1,
                        0x100000004ULL, 0x200000008ULL);

   /* Linear upload/download roundtrip, padded pitch. */
   CHECK(powervr_layout_init(&layout, PIPE_FORMAT_R8G8B8A8_UNORM, 7, 5, 1, 1,
                             0, false, 4096, 1));
   {
      const uint64_t stride = 7 * 4;
      const uint64_t layer_stride = stride * 5;
      uint8_t *src = malloc(layer_stride);
      uint8_t *mapped = calloc(1, layout.total_size);
      uint8_t *back = malloc(layer_stride);

      CHECK(src && mapped && back);
      if (src && mapped && back) {
         for (uint64_t i = 0; i < layer_stride; i++)
            src[i] = (uint8_t)(i ^ (i >> 8));

         powervr_layout_copy_in(&layout, mapped, 0, 0, 0, 0, 0, 7, 5, 1, src,
                                stride, layer_stride);
         powervr_layout_copy_out(&layout, mapped, 0, 0, 0, 0, 0, 7, 5, 1, back,
                                 stride, layer_stride);
         CHECK(memcmp(src, back, layer_stride) == 0);
      }

      free(src);
      free(mapped);
      free(back);
   }
}

static int8_t
r8i_texel(unsigned level, unsigned x, unsigned y, unsigned z,
          unsigned w, unsigned h, unsigned d)
{
   if (x == 0 && y == 0 && z == 0)
      return INT8_MIN;
   if (x == w - 1 && y == h - 1 && z == d - 1)
      return INT8_MAX;
   if (y == 0 && z == 0 && (x == 1 || x == 2))
      return (int)x - 2;
   return (int8_t)(level * 37 + z * 19 + y * 7 + x * 3 - 128);
}

static int8_t
r8i_patch_texel(unsigned x, unsigned y, unsigned dz)
{
   return -((int)(dz * 53 + y * 5 + x) & 0x7f) - 1;
}

static void
test_r8i_volume_mips(void)
{
   static const struct {
      unsigned w, h, d;
   } dims[] = {
      { 59, 37, 11 },
      { 58, 36, 10 },
   };

   for (unsigned di = 0; di < ARRAY_SIZE(dims); di++) {
      struct powervr_layout layout;
      const unsigned bw = dims[di].w, bh = dims[di].h, bd = dims[di].d;
      CHECK(powervr_layout_init_target(&layout, PIPE_FORMAT_R8_SINT,
                                       bw, bh, bd, 1, 5, true, 4096, 1, true));
      CHECK_EQ(layout.levels, 6);
      /* Level 3 is 7x4x1: logical height 4 rounds to 4, not 64 >> 3 = 8,
       * so tile (1, 0, 0) at x=4 sits at tile 1 (+64), not tile 2 (+128).
       */
      CHECK_EQ(layout.level[3].width, 8);
      CHECK_EQ(layout.level[3].height, 4);
      CHECK_EQ(layout.level[3].depth, 1);
      CHECK_EQ(powervr_layout_element_offset(&layout, 3, 0, 0, 0, 0),
               layout.level[3].offset);
      CHECK_EQ(powervr_layout_element_offset(&layout, 3, 0, 0, 1, 0),
               layout.level[3].offset + 2);
      CHECK_EQ(powervr_layout_element_offset(&layout, 3, 0, 0, 0, 1),
               layout.level[3].offset + 1);
      CHECK_EQ(powervr_layout_element_offset(&layout, 3, 0, 0, 4, 0),
               layout.level[3].offset + 64);
      CHECK_EQ(powervr_layout_element_offset(&layout, 0, 0, 1, 0, 0),
               layout.level[0].offset + 16);
      CHECK_EQ(powervr_layout_element_offset(&layout, 0, 0, 4, 0, 0),
               layout.level[0].offset + 64 * 4);

      const uint64_t guard = 64;
      uint8_t *buf = malloc(layout.total_size + 2 * guard);
      uint8_t *seen = calloc(1, layout.total_size);
      CHECK(buf && seen);
      if (!buf || !seen) {
         free(buf);
         free(seen);
         return;
      }
      memset(buf, 0x5a, layout.total_size + 2 * guard);
      uint8_t *img = buf + guard;

      /* Upload all 6 levels (tight & 4-byte padded rows, padded slice stride). */
      for (unsigned lvl = 0; lvl <= 5; lvl++) {
         const unsigned lw = MAX2(bw >> lvl, 1);
         const unsigned lh = MAX2(bh >> lvl, 1);
         const unsigned ld = MAX2(bd >> lvl, 1);
         const uint64_t stride = (lvl & 1) ? align(lw, 4) : lw;
         const uint64_t slice_stride = stride * lh + ((lvl & 1) ? 13 : 0);
         const uint64_t src_sz = slice_stride * ld;
         int8_t *src = malloc(src_sz);
         CHECK(src != NULL);
         if (!src)
            break;
         memset(src, 0x77, src_sz);

         const uint64_t lvl_lo = layout.level[lvl].offset;
         const uint64_t lvl_hi =
            lvl + 1 < layout.levels ? layout.level[lvl + 1].offset : layout.total_size;
         for (unsigned z = 0; z < ld; z++) {
            for (unsigned y = 0; y < lh; y++) {
               for (unsigned x = 0; x < lw; x++) {
                  const uint64_t off =
                     powervr_layout_element_offset(&layout, lvl, 0, z, x, y);
                  CHECK(off >= lvl_lo && off < lvl_hi);
                  CHECK(!seen[off]);
                  seen[off] = 1;
                  src[z * slice_stride + y * stride + x] =
                     r8i_texel(lvl, x, y, z, lw, lh, ld);
               }
            }
         }
         powervr_layout_copy_in(&layout, img, lvl, 0, 0, 0, 0, lw, lh, ld,
                                src, stride, slice_stride);
         free(src);
      }

      /* Interior z sub-update on level 1 (z = 2..3). */
      {
         const unsigned lw = MAX2(bw >> 1, 1), lh = MAX2(bh >> 1, 1);
         const uint64_t stride = align(lw, 4);
         const uint64_t slice_stride = stride * lh + 7;
         int8_t *patch = malloc(slice_stride * 2);
         CHECK(patch != NULL);
         if (patch) {
            memset(patch, 0x33, slice_stride * 2);
            for (unsigned dz = 0; dz < 2; dz++)
               for (unsigned y = 0; y < lh; y++)
                  for (unsigned x = 0; x < lw; x++)
                     patch[dz * slice_stride + y * stride + x] =
                        r8i_patch_texel(x, y, dz);
            powervr_layout_copy_in(&layout, img, 1, 0, 0, 0, 2, lw, lh, 2,
                                   patch, stride, slice_stride);
            free(patch);
         }
      }

      /* Guard bytes and untouched padding inside the layout stay 0x5a. */
      for (uint64_t i = 0; i < guard; i++) {
         CHECK_EQ(buf[i], 0x5a);
         CHECK_EQ(buf[guard + layout.total_size + i], 0x5a);
      }
      for (uint64_t i = 0; i < layout.total_size; i++) {
         if (!seen[i])
            CHECK_EQ(img[i], 0x5a);
      }

      /* Read back every level and verify every texel. */
      for (unsigned lvl = 0; lvl <= 5; lvl++) {
         const unsigned lw = MAX2(bw >> lvl, 1);
         const unsigned lh = MAX2(bh >> lvl, 1);
         const unsigned ld = MAX2(bd >> lvl, 1);
         const uint64_t stride = align(lw, 4);
         const uint64_t slice_stride = stride * lh + 5;
         int8_t *back = malloc(slice_stride * ld);
         CHECK(back != NULL);
         if (!back)
            break;
         memset(back, 0x6b, slice_stride * ld);
         powervr_layout_copy_out(&layout, img, lvl, 0, 0, 0, 0, lw, lh, ld,
                                 back, stride, slice_stride);
         for (unsigned z = 0; z < ld; z++) {
            for (unsigned y = 0; y < lh; y++) {
               for (unsigned x = 0; x < lw; x++) {
                  const int8_t want = lvl == 1 && (z == 2 || z == 3)
                     ? r8i_patch_texel(x, y, z - 2)
                     : r8i_texel(lvl, x, y, z, lw, lh, ld);
                  CHECK_EQ(back[z * slice_stride + y * stride + x], want);
               }
            }
         }
         free(back);
      }

      free(seen);
      free(buf);
   }
}

static void
test_import_recovery(const struct pvr_device_info *info)
{
   struct pipe_screen screen = { .caps.max_texture_2d_size = 4096 };
   struct powervr_resource res = {
      .base = {
         .screen = &screen, .target = PIPE_TEXTURE_2D,
         .format = PIPE_FORMAT_R8G8B8A8_UNORM, .bind = PIPE_BIND_SAMPLER_VIEW,
         .width0 = 8, .height0 = 2, .depth0 = 1, .array_size = 1,
      },
      .dev_addr = PVR_DEV_ADDR(0x100000),
   };
   struct winsys_handle handle = {
      .type = WINSYS_HANDLE_TYPE_FD, .modifier = DRM_FORMAT_MOD_LINEAR,
      .stride = 256,
   };
   res.base.width0 = screen.caps.max_texture_2d_size + 1;
   CHECK(!powervr_resource_adopt_linear_handle(&res, &handle, 4096, 4096));
   res.base.width0 = 8;
   handle.stride = ((1u << 15) + 1) * 4;
   CHECK(!powervr_resource_adopt_linear_handle(&res, &handle, 4096, 1u << 20));
   handle.stride = 256;
   handle.offset = 2;
   CHECK(!powervr_resource_adopt_linear_handle(&res, &handle, 4096, 4096));
   handle.offset = 0;

   /* A good replacement buffer on the next frame reaches the TPU packer. */
   const struct pipe_sampler_view templ = {
      .format = PIPE_FORMAT_R8G8B8A8_UNORM, .target = PIPE_TEXTURE_2D,
      .swizzle_r = PIPE_SWIZZLE_X, .swizzle_g = PIPE_SWIZZLE_Y,
      .swizzle_b = PIPE_SWIZZLE_Z, .swizzle_a = PIPE_SWIZZLE_W,
   };
   struct powervr_sampler_view view = { 0 };
   const bool ok = powervr_resource_adopt_linear_handle(&res, &handle, 4096, 4096) &&
                   powervr_pack_image_view(&view, &res.base, &templ, info);
   CHECK(ok);
   if (ok)
      CHECK_EQ(powervr_layout_pitch(&res.layout, 0), 256);
}

static void
test_layered_attachment_formats(void)
{
   const enum pipe_texture_target targets[] = {
      PIPE_TEXTURE_2D, PIPE_TEXTURE_2D_ARRAY, PIPE_TEXTURE_CUBE,
      PIPE_TEXTURE_CUBE_ARRAY, PIPE_TEXTURE_3D,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(targets); i++) {
      CHECK(powervr_is_format_supported(NULL, PIPE_FORMAT_A8_UNORM, targets[i],
                                        0, 0, PIPE_BIND_SAMPLER_VIEW));
      CHECK(!powervr_is_format_supported(NULL, PIPE_FORMAT_A8_UNORM, targets[i],
                                         0, 0, PIPE_BIND_RENDER_TARGET));
      CHECK(powervr_is_format_supported(NULL, PIPE_FORMAT_R8G8B8A8_UNORM,
                                        targets[i], 0, 0, PIPE_BIND_RENDER_TARGET));
      CHECK(!powervr_is_format_supported(NULL, PIPE_FORMAT_R8G8B8A8_UNORM,
                                         targets[i], 0, 0, PIPE_BIND_DEPTH_STENCIL));
   }
}

static void
test_vertex_format_support(void)
{
   /* PVI passes 32-bit channels through raw, so u_vbuf must convert any
    * 32-bit format that is not float or pure integer.
    */
   const enum pipe_format converted[] = {
      PIPE_FORMAT_R32_SNORM,
      PIPE_FORMAT_R32G32B32A32_SNORM,
      PIPE_FORMAT_R32_UNORM,
      PIPE_FORMAT_R32G32B32A32_UNORM,
      PIPE_FORMAT_R32_SSCALED,
      PIPE_FORMAT_R32G32B32A32_SSCALED,
      PIPE_FORMAT_R32_FIXED,
      PIPE_FORMAT_R32G32B32A32_FIXED,
   };
   const enum pipe_format raw[] = {
      PIPE_FORMAT_R32_SINT,
      PIPE_FORMAT_R32G32B32A32_SINT,
      PIPE_FORMAT_R32_UINT,
      PIPE_FORMAT_R32G32B32A32_UINT,
      PIPE_FORMAT_R32_FLOAT,
      PIPE_FORMAT_R32G32B32A32_FLOAT,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(converted); i++)
      CHECK(!powervr_is_format_supported(NULL, converted[i], PIPE_BUFFER, 0, 0,
                                         PIPE_BIND_VERTEX_BUFFER));
   for (unsigned i = 0; i < ARRAY_SIZE(raw); i++)
      CHECK(powervr_is_format_supported(NULL, raw[i], PIPE_BUFFER, 0, 0,
                                        PIPE_BIND_VERTEX_BUFFER));
}

static void
test_blend_srgb_zero_zero(const struct pvr_device_info *info)
{
   const struct pvr_device_runtime_info runtime = { 0 };
   pco_ctx *pco = pco_ctx_create(info, &runtime, NULL);
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                   pco_nir_options(),
                                                   "blend srgb zero zero");
   b.shader->info.internal = false;
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in,
                                          glsl_vec4_type(), "v");
   in->data.location = VARYING_SLOT_VAR0;
   in->data.interpolation = INTERP_MODE_SMOOTH;
   nir_variable *color = nir_variable_create(b.shader, nir_var_shader_out,
                                             glsl_vec4_type(), "color");
   color->data.location = FRAG_RESULT_DATA0;
   nir_def *v = nir_load_var(&b, in);
   nir_store_var(&b, color, v, 0xf);

   pco_data data = { 0 };
   data.fs.z_replicate = ~0u;
   const struct powervr_variant_key key = {
      .fs_output_format = { PIPE_FORMAT_R8G8B8A8_SRGB },
      .blend_rt = {{
         .colormask = 0xf,
         .blend_enable = true,
         .rgb_func = PIPE_BLEND_ADD,
         .alpha_func = PIPE_BLEND_ADD,
         .rgb_src = PIPE_BLENDFACTOR_ZERO,
         .alpha_src = PIPE_BLENDFACTOR_ZERO,
         .rgb_dst = PIPE_BLENDFACTOR_ZERO,
         .alpha_dst = PIPE_BLENDFACTOR_ZERO,
      }},
   };
   data.fs.output_formats[FRAG_RESULT_DATA0] = key.fs_output_format[0];
   powervr_blend_options(&data.fs, &key);
   const struct pco_lower_nir_opts opts = {
      .is_vulkan = false,
      .fs_1x_no_a2c = true,
      .lower_resources = use_gallium_abi,
   };
   pco_preprocess_nir(pco, b.shader, &data);
   CHECK(pco_lower_nir_with_abi(pco, b.shader, &data, &opts));
   CHECK(pco_postprocess_nir(pco, b.shader, &data));

   /* ZERO/ZERO must produce zero, not poison the result with the unused
    * destination.  The first packed output dword holds R and G.
    */
   bool found_zero_rgb = false;
   nir_foreach_block(block, nir_shader_get_entrypoint(b.shader)) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_store_output ||
             nir_intrinsic_component(intr) != 0)
            continue;
         nir_def *src = intr->src[0].ssa;
         if (nir_def_is_intrinsic(src)) {
            nir_intrinsic_instr *pack = nir_def_as_intrinsic(src);
            if (pack->intrinsic == nir_intrinsic_pack_pco)
               src = pack->src[0].ssa;
         }
         if (!nir_def_is_const(src))
            continue;
         const nir_load_const_instr *c = nir_def_as_load_const(src);
         bool all_zero = true;
         for (unsigned i = 0; i < c->def.num_components; i++) {
            if (nir_const_value_as_float(c->value[i], c->def.bit_size) != 0.0f)
               all_zero = false;
         }
         found_zero_rgb = all_zero;
      }
   }
   CHECK(found_zero_rgb);
   ralloc_free(b.shader);
   ralloc_free(pco);
}

static void
test_cs_preamble_num_workgroups(void)
{
   const nir_shader_compiler_options *opts = pco_nir_options();

   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts,
                                                  "cs_preamble_ok");
   nir_def *pc = nir_load_push_constant(&b, 1, 32, nir_imm_int(&b, 0),
                                        .base = 0, .range = 4);
   nir_def *val = nir_iadd(&b, pc, nir_imm_int(&b, 7));
   nir_store_global(&b, val, nir_imm_int64(&b, 0x1000), .write_mask = 1);

   pco_data data = { 0 };
   CHECK(pco_nir_opt_preamble(b.shader, &data, PCO_PREAMBLE_VULKAN));
   CHECK(data.common.uses.preamble);
   CHECK(data.common.preamble.count > 0);
   ralloc_free(b.shader);

   nir_builder b_nw = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts,
                                                     "cs_preamble_num_wgs");
   nir_def *nw = nir_load_num_workgroups(&b_nw);
   nir_def *scaled = nir_imul_imm(&b_nw, nir_channel(&b_nw, nw, 0), 4);
   nir_store_global(&b_nw, scaled, nir_imm_int64(&b_nw, 0x1000),
                    .write_mask = 1);

   pco_data data_nw = { 0 };
   CHECK(!pco_nir_opt_preamble(b_nw.shader, &data_nw, PCO_PREAMBLE_VULKAN));
   CHECK(!data_nw.common.uses.preamble);
   ralloc_free(b_nw.shader);
}

int main(void)
{
   struct pvr_device_info info;

   CHECK_EQ(pvr_device_info_init(&info, PVR_BVNC_PACK(22, 87, 104, 18)), 0);

   test_rt_geometry(&info);
   test_pbe(&info);
   test_clear_color();
   test_integer_clear_shader(&info);
   test_fragment_feedback(&info);
   test_internal_discard_feedback(&info);
   test_pixel_merge();
   test_ppp_depth_feedback();
   test_ppp_depth_bias();
   test_ppp_terminate();
   test_ppp_terminate_edges();
   test_pr_background_words(&info);
   test_mrt_load_masks();
   test_scissor();
   test_geom_stream(&info);
   test_index_list();
   test_frag_stream(&info);
   test_zls_plan(&info);
   test_vs_limits(&info);
   test_tiles_in_flight(&info);
   test_layout();
   test_linear_pitch_blocks();
   test_npot_mip_order();
   test_image_records(&info);
   test_layout_external_pitch();
   test_import_recovery(&info);
   test_blit_zs();
   test_blit_integer_color();
   test_transfer_sync_flags();
   test_xfb_counts();
   test_fb_color_plan(&info);
   test_point_sampler();
   test_sampler_lod(&info);
   test_border_table(&info);
   test_x8_formats();
   test_pds_size_units();
   test_a8r8g8b8_format();
   test_native_rt_formats();
   test_layered_attachment_formats();
   test_vertex_format_support();
   test_blend_srgb_zero_zero(&info);
   test_cdm_end();
   test_cdm_pds_data_units();
   test_cdm_fw_stream(&info);
   test_fence_deadline();
   test_indirect_args();
   test_usc_cache_policy();
   test_pds_template_patch_isolation();
   test_scissor_row_dedup();
   test_depth_bias_row_dedup();
   test_vs_pds_key();
   test_vs_pds_cache();
   test_vs_pds_patch();
   test_dirty_groups();
   test_arena_bump();
   test_cb0_address_record();
   test_cb0_bound_nir();
   test_internal_vs_input_locations();
   test_strided_twiddle_upload();
   test_r8i_volume_mips();
   test_cs_preamble_num_workgroups();

   if (failures) {
      fprintf(stderr, "%u checks failed\n", failures);
      return 1;
   }

   return 0;
}
