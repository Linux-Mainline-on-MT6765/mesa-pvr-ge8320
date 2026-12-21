/* SPDX-License-Identifier: MIT */

#ifndef ZINK_COPY_BOX_H
#define ZINK_COPY_BOX_H

#include "pipe/p_defines.h"
#include "util/box.h"
#include "util/u_dynarray.h"

static inline unsigned
zink_copy_box_dimensions(enum pipe_texture_target target)
{
   switch (target) {
   case PIPE_BUFFER:
   case PIPE_TEXTURE_1D:
      return 1;
   case PIPE_TEXTURE_1D_ARRAY:
   case PIPE_TEXTURE_2D:
      return 2;
   default:
      return 3;
   }
}

struct zink_copy_box_union {
   bool a_contains_b, b_contains_a;
   unsigned different_axes;
};

static inline bool
axis_span(int32_t a, int32_t aw, int32_t b, int32_t bw,
          int32_t max_width, int32_t *start, int32_t *width,
          struct zink_copy_box_union *u)
{
   const int64_t ae = (int64_t)a + aw, be = (int64_t)b + bw;
   const int32_t lo = MIN2(a, b);
   const int64_t span = MAX2(ae, be) - lo;
   /* Keep non-positive or unrepresentable ranges as separate records.
    * The intersection and valid-buffer-range code use signed box ends. */
   if (a < 0 || b < 0 || aw <= 0 || bw <= 0 ||
       ae > INT32_MAX || be > INT32_MAX || ae < b || be < a || span > max_width)
      return false;

   u->a_contains_b &= a <= b && ae >= be;
   u->b_contains_a &= b <= a && be >= ae;
   u->different_axes += a != b || aw != bw;
   *start = lo;
   *width = span;
   return true;
}

enum zink_copy_box_merge {
   ZINK_COPY_BOX_SEPARATE,
   ZINK_COPY_BOX_CONTAINED,
   ZINK_COPY_BOX_MERGED,
};

static inline enum zink_copy_box_merge
zink_copy_box_try_merge(const struct pipe_box *a, const struct pipe_box *b,
                        unsigned dims, struct pipe_box *merged)
{
   struct zink_copy_box_union u = { true, true, 0 };
   *merged = *a;
   if (!axis_span(a->x, a->width, b->x, b->width, INT32_MAX,
                  &merged->x, &merged->width, &u) ||
       (dims > 1 && !axis_span(a->y, a->height, b->y, b->height, INT32_MAX,
                                &merged->y, &merged->height, &u)))
      return ZINK_COPY_BOX_SEPARATE;
   if (dims > 2) {
      int32_t z, depth;
      if (!axis_span(a->z, a->depth, b->z, b->depth, INT16_MAX, &z, &depth, &u))
         return ZINK_COPY_BOX_SEPARATE;
      merged->z = z;
      merged->depth = depth;
   }

   if (u.a_contains_b)
      return ZINK_COPY_BOX_CONTAINED;
   /* Only containment or contiguous ranges on a single axis have a
    * rectangular union. Do not cover gaps, diagonals or L-shaped overlaps. */
   if (u.b_contains_a || u.different_axes == 1)
      return ZINK_COPY_BOX_MERGED;
   return ZINK_COPY_BOX_SEPARATE;
}

/* Caller holds the copy lock. Keep one slot for the merged box and try any
 * remaining boxes in one pass, so a bridging copy can absorb multiple boxes
 * without a potentially quadratic rescan under the lock. Return true when
 * appending a new record rather than reducing or updating existing ones. */
static inline bool
zink_copy_box_insert(struct util_dynarray *copies, unsigned dims,
                     const struct pipe_box *box)
{
   unsigned count = util_dynarray_num_elements(copies, struct pipe_box);
   struct pipe_box *boxes = copies->data;
   struct pipe_box *accum = NULL;
   for (unsigned i = 0; i < count;) {
      struct pipe_box merged;
      enum zink_copy_box_merge result =
         zink_copy_box_try_merge(&boxes[i], accum ? accum : box, dims, &merged);
      if (result == ZINK_COPY_BOX_SEPARATE) {
         i++;
      } else if (accum) {
         *accum = merged;
         util_dynarray_delete_unordered_element(copies, struct pipe_box, i);
         count--;
      } else if (result == ZINK_COPY_BOX_CONTAINED) {
         return false;
      } else {
         boxes[i] = merged;
         accum = &boxes[i++];
      }
   }
   if (accum)
      return false;

   util_dynarray_append(copies, *box);
   return true;
}

#endif
