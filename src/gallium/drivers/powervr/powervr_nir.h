/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_NIR_H
#define POWERVR_NIR_H

#include <stdbool.h>

struct nir_shader;
typedef struct _pco_data pco_data;

struct powervr_lower_data {
   bool ubo_inline;
   unsigned ubo_size;
   unsigned binding_count;
   unsigned used_mask;
};

/* GL-specific NIR preparation applied to cloned shaders before PCO. */
void powervr_nir_prepare(struct nir_shader *vs,
                         struct nir_shader *fs,
                         bool clip_halfz);

/* PCO resource ABI lowerer for GL: rewrites load_ubo to the PCO descriptor
 * form and records the used bindings. */
bool powervr_lower_nir_resources(struct nir_shader *nir,
                                 pco_data *data,
                                 void *cb_data);

#endif /* POWERVR_NIR_H */
