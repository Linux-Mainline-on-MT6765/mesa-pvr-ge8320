/* SPDX-License-Identifier: MIT */
/* Tests fragment pass_type classification (including M10d colorWriteMask == 0)
 * without a Vulkan or DRM device.
 */
#include "../pvr_arch_pipeline.c"
#include "pvr_mock_helpers.h"

static enum ROGUE_TA_PASSTYPE
classify(const pco_data *data)
{
   struct pvr_fragment_shader_state state = { 0 };
   pvr_fragment_state_metadata_init(&state, data);
   CHECK(state.stage_state.pds_temps_count == ~0u);
   return state.pass_type;
}

int main(void)
{
   CASE("normal opaque draw");
   {
      pco_data d = { .fs.z_replicate = ~0u };
      d.fs.output_formats[FRAG_RESULT_DATA0] = PIPE_FORMAT_R8G8B8A8_UNORM;
      d.fs.outputs[FRAG_RESULT_DATA0].count = 1;
      d.fs.blend_opts.rt[0].colormask = 0xf;
      CHECK(classify(&d) == ROGUE_TA_PASSTYPE_OPAQUE);
   }

   CASE("M10d: colorWriteMask == 0 preserves underlying color");
   {
      pco_data d = { .fs.z_replicate = ~0u };
      d.fs.output_formats[FRAG_RESULT_DATA0] = PIPE_FORMAT_R8G8B8A8_UNORM;
      d.fs.outputs[FRAG_RESULT_DATA0].count = 1;
      d.fs.blend_opts.rt[0].colormask = 0;
      CHECK(classify(&d) == ROGUE_TA_PASSTYPE_TRANSLUCENT);

      d.fs.outputs[FRAG_RESULT_DATA0].count = 0;
      CHECK(classify(&d) == ROGUE_TA_PASSTYPE_TRANSLUCENT);
   }

   CASE("unwritten active color attachment");
   {
      pco_data d = { .fs.z_replicate = ~0u };
      d.fs.output_formats[FRAG_RESULT_DATA0] = PIPE_FORMAT_R8G8B8A8_UNORM;
      d.fs.outputs[FRAG_RESULT_DATA0].count = 0;
      d.fs.blend_opts.rt[0].colormask = 0xf;
      CHECK(classify(&d) == ROGUE_TA_PASSTYPE_TRANSLUCENT);
   }

   CASE("MRT with RT0 opaque and RT1 colorWriteMask == 0");
   {
      pco_data d = { .fs.z_replicate = ~0u };
      d.fs.output_formats[FRAG_RESULT_DATA0] = PIPE_FORMAT_R8G8B8A8_UNORM;
      d.fs.outputs[FRAG_RESULT_DATA0].count = 1;
      d.fs.blend_opts.rt[0].colormask = 0xf;
      d.fs.output_formats[FRAG_RESULT_DATA1] = PIPE_FORMAT_R8G8B8A8_UNORM;
      d.fs.outputs[FRAG_RESULT_DATA1].count = 1;
      d.fs.blend_opts.rt[1].colormask = 0;
      CHECK(classify(&d) == ROGUE_TA_PASSTYPE_TRANSLUCENT);
   }

   CASE("depth-only render pass stays opaque");
   {
      pco_data d = { .fs.z_replicate = ~0u };
      CHECK(classify(&d) == ROGUE_TA_PASSTYPE_OPAQUE);
   }

   CASE("depth-only with z_replicate stays opaque");
   {
      pco_data d = { .fs.z_replicate = FRAG_RESULT_DATA0 };
      d.fs.output_formats[FRAG_RESULT_DATA0] = PIPE_FORMAT_R32_FLOAT;
      d.fs.outputs[FRAG_RESULT_DATA0].count = 1;
      d.fs.blend_opts.rt[0].colormask = 0;
      CHECK(classify(&d) == ROGUE_TA_PASSTYPE_OPAQUE);
   }

   CASE("depth_feedback and discard precedence with colorWriteMask == 0");
   {
      pco_data d = { .fs.z_replicate = ~0u };
      d.fs.output_formats[FRAG_RESULT_DATA0] = PIPE_FORMAT_R8G8B8A8_UNORM;
      d.fs.blend_opts.rt[0].colormask = 0;

      d.fs.uses.discard = true;
      CHECK(classify(&d) == ROGUE_TA_PASSTYPE_PUNCH_THROUGH);

      d.fs.uses.depth_feedback = true;
      CHECK(classify(&d) == ROGUE_TA_PASSTYPE_DEPTH_FEEDBACK);
   }

   CASE("fbfetch remains translucent");
   {
      pco_data d = { .fs.z_replicate = ~0u };
      d.fs.output_formats[FRAG_RESULT_DATA0] = PIPE_FORMAT_R8G8B8A8_UNORM;
      d.fs.outputs[FRAG_RESULT_DATA0].count = 1;
      d.fs.blend_opts.rt[0].colormask = 0xf;
      d.fs.uses.fbfetch = true;
      CHECK(classify(&d) == ROGUE_TA_PASSTYPE_TRANSLUCENT);
   }

   puts("PVR fragment state metadata mock (M10d colorWriteMask == 0): PASS");
   return 0;
}
