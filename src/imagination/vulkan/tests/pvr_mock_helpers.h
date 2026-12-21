/* SPDX-License-Identifier: MIT */
#ifndef PVR_MOCK_HELPERS_H
#define PVR_MOCK_HELPERS_H

#include <stdio.h>
#include <stdlib.h>

static const char *mock_case = "fixture setup";
static unsigned mock_step;

#define CASE(label) do { mock_case = (label); mock_step = 0; } while (0)
#define STEP(index) (mock_step = (index))
#define CHECK(expr)                                                         \
   do {                                                                     \
      if (!(expr)) {                                                        \
         fprintf(stderr, "%s:%d: %s step %u: %s\n",                         \
                 __FILE__, __LINE__, mock_case, mock_step, #expr);           \
         abort();                                                           \
      }                                                                     \
   } while (0)

#endif
