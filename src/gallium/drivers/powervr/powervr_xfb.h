/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_XFB_H
#define POWERVR_XFB_H

#include <stdbool.h>
#include <stdint.h>

#include "pipe/p_defines.h"
#include "pipe/p_state.h"

struct pipe_context;
struct powervr_batch;
struct powervr_context;
struct powervr_ppp_params;
struct powervr_variant;

/* Driver-private transform feedback state (targets, counter buffer and the
 * per-draw stream-out bookkeeping). The definition lives in powervr_xfb.c.
 */
struct powervr_xfb_state;

void powervr_xfb_init(struct pipe_context *pctx);
void powervr_xfb_fini(struct pipe_context *pctx);

/* Whether the current draw has transform feedback targets and a stream-out
 * program to run.
 */
bool powervr_xfb_active(struct powervr_context *ctx);

/* Record the one-shot stream-out init record and fill the stream-out fields
 * of the following main PPP record for this draw.
 */
bool powervr_xfb_prepare_draw(struct powervr_batch *batch,
                             struct powervr_variant *variant,
                             struct powervr_ppp_params *ppp);

/* Record the one-shot stream-out end record after the geometry.
 */
bool powervr_xfb_finish_draw(struct powervr_batch *batch);

/* Count one draw for the active transform feedback queries. */
void powervr_xfb_account_draw(struct powervr_context *ctx,
                             enum mesa_prim mode,
                             unsigned count,
                             unsigned instance_count);

/* Transform feedback query delegation. */
bool powervr_xfb_query_begin(struct powervr_context *ctx,
                            unsigned type,
                            unsigned index);
void powervr_xfb_query_end(struct powervr_context *ctx);
bool powervr_xfb_query_result(struct powervr_context *ctx,
                             unsigned type,
                             union pipe_query_result *result);

#endif /* POWERVR_XFB_H */
