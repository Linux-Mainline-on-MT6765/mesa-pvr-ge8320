/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include "zink_copy_box.h"

static unsigned check_dims, check_step;

#define CHECK(expr)                                                         \
   do {                                                                     \
      if (!(expr)) {                                                        \
         fprintf(stderr, "%s:%d: %uD step %u: %s\n",                         \
                 __FILE__, __LINE__, check_dims, check_step, #expr);         \
         exit(EXIT_FAILURE);                                                \
      }                                                                     \
   } while (0)

static void
check_sequences(void)
{
   struct util_dynarray copies = UTIL_DYNARRAY_INIT;
   check_dims = 1;
   for (unsigned i = 0; i < 128; i++) {
      struct pipe_box box = { .x = 2 * i, .width = 3 };
      zink_copy_box_insert(&copies, 1, &box);
   }
   CHECK(util_dynarray_num_elements(&copies, struct pipe_box) == 1);
   const struct pipe_box *box = copies.data;
   CHECK(box->x == 0 && box->width == 257);
   util_dynarray_clear(&copies);

   static const struct {
      unsigned dims, count, expected;
      struct pipe_box boxes[4];
   } cases[] = {
      /* Bridge two ranges but keep the distant unordered record. */
      { 1, 4, 2, { { .x = 20, .width = 10 }, { .width = 10 },
                   { .x = 40, .width = 10 }, { .x = 9, .width = 11 } } },
      /* Keep the hole in the L shape. */
      { 2, 2, 2, { { .width = 4, .height = 2, .depth = 1 },
                   { .width = 2, .y = 1, .height = 3, .depth = 1 } } },
      /* Overlapping layers with identical XY can merge. */
      { 3, 2, 1, { { .width = 4, .height = 4, .depth = 2 },
                   { .width = 4, .height = 4, .z = 1, .depth = 2 } } },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      check_dims = cases[i].dims;
      check_step = i;
      for (unsigned j = 0; j < cases[i].count; ++j)
         zink_copy_box_insert(&copies, cases[i].dims, &cases[i].boxes[j]);
      CHECK(util_dynarray_num_elements(&copies, struct pipe_box) == cases[i].expected);
      box = copies.data;
      if (cases[i].dims == 1) {
         CHECK(box[0].x == 0 && box[0].width == 30);
         CHECK(box[1].x == 40 && box[1].width == 10);
      } else if (cases[i].dims == 2) {
         const struct pipe_box hole = { .x = 2, .width = 2, .y = 2, .height = 2 };
         util_dynarray_foreach (&copies, struct pipe_box, piece)
            CHECK(!u_box_test_intersection_2d(piece, &hole));
      } else {
         CHECK(box->z == 0 && box->depth == 3);
      }
      util_dynarray_clear(&copies);
   }

   /* Both unions exceed the corresponding signed pipe_box field. */
   struct pipe_box front = { .width = 4, .height = 4, .depth = INT16_MAX };
   struct pipe_box back = { .width = 4, .height = 4, .z = INT16_MAX, .depth = 2 };
   struct pipe_box merged;
   CHECK(zink_copy_box_try_merge(&front, &back, 3, &merged) == ZINK_COPY_BOX_SEPARATE);
   front.x = INT32_MAX - 4;
   back.x = INT32_MAX - 2;
   CHECK(zink_copy_box_try_merge(&front, &back, 1, &merged) == ZINK_COPY_BOX_SEPARATE);
   util_dynarray_fini(&copies);
}

static void
check_intersections(unsigned dims)
{
   struct util_dynarray copies = UTIL_DYNARRAY_INIT;
   uint64_t covered[8] = { 0 };
   const unsigned layers = dims > 2 ? 8 : 1, rows = dims > 1 ? 8 : 1;
   check_dims = dims;
   bool (*intersects)(const struct pipe_box *, const struct pipe_box *) =
      dims == 1 ? u_box_test_intersection_1d :
      dims == 2 ? u_box_test_intersection_2d : u_box_test_intersection_3d;
   uint32_t rng = 0;
   for (unsigned i = 0; i < 64; i++) {
      check_step = i;
      rng = rng * 1664525u + 1013904223u;
      struct pipe_box input = {
         .x = (rng >> 29) & 3, .width = 1 + ((rng >> 27) & 3),
         .y = (rng >> 25) & 3, .height = 1 + ((rng >> 23) & 3),
         .z = (rng >> 21) & 3, .depth = 1 + ((rng >> 19) & 3),
      };
      zink_copy_box_insert(&copies, dims, &input);

      /* Independent reference union, checked at every cell and insertion. */
      const unsigned z0 = dims > 2 ? input.z : 0, z1 = dims > 2 ? input.z + input.depth : 1;
      const unsigned y0 = dims > 1 ? input.y : 0, y1 = dims > 1 ? input.y + input.height : 1;
      for (unsigned z = z0; z < z1; z++) {
         for (unsigned y = y0; y < y1; y++)
            covered[z] |= BITFIELD64_RANGE(8 * y + input.x, input.width);
      }
      for (unsigned p = 0; p < layers * rows * 8; p++) {
         const struct pipe_box point = { .x = p % 8, .y = (p / 8) % rows,
            .z = p / (8 * rows), .width = 1, .height = 1, .depth = 1 };
         bool after = false;
         util_dynarray_foreach (&copies, struct pipe_box, box)
            after |= intersects(box, &point);
         CHECK(after == !!(covered[point.z] & BITFIELD64_BIT(p % 64)));
      }
   }
   util_dynarray_fini(&copies);
}

int
main(void)
{
   check_sequences();
   for (unsigned dims = 1; dims <= 3; dims++)
      check_intersections(dims);
   return EXIT_SUCCESS;
}
