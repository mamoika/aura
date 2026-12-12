/* SPDX-License-Identifier: MIT */
/* Use the same position-independent guest as tools/windows_hv_smoke.py. */
#define _start j715_smoke_image_start
#define smoke_results j715_smoke_image_results
#include "../../../tests/e2e/windows_hv_smoke.S"

.global j715_smoke_image_end
j715_smoke_image_end:
