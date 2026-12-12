/* SPDX-License-Identifier: MIT */
#ifndef HV_J715_MU_SMOKE_H
#define HV_J715_MU_SMOKE_H

#include "types.h"

void hv_j715_mu_smoke_run(void) __attribute__((noreturn));
bool hv_j715_mu_smoke_checkpoint_done(void);

#endif
