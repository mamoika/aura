/* SPDX-License-Identifier: MIT */
#ifndef HV_J715_MU_DXE_SMOKE_H
#define HV_J715_MU_DXE_SMOKE_H

#include "types.h"

struct exc_info;

void hv_j715_mu_dxe_smoke_run(void) __attribute__((noreturn));
bool hv_j715_try_chainload_stage2(void);
bool hv_j715_mu_dxe_smoke_active(void);
bool hv_j715_mu_dxe_smoke_winpe_active(void);
bool hv_j715_mu_dxe_smoke_in_ram(u64 base, u64 size);
bool hv_j715_mu_dxe_smoke_should_exit(void);
void hv_j715_mu_dxe_smoke_sample(u64 pc, u64 lr);
bool hv_j715_wbm_install_pmu_vector(u64 base, u64 size);
bool hv_j715_winload_vbar_write(u64 value);
void hv_j715_winload_restore_vbar_trap(void);
bool hv_j715_kernel_fault_captured(void);
void hv_j715_stop_after_kernel_fault(void);
void hv_j715_wbm_print_pmu(void);
void hv_j715_kernel_pmu_counts(u64 *emulated, u64 *forwarded);
void hv_j715_mu_dxe_smoke_overlay(u64 cpu_mask, int exit_reason);
void hv_j715_mu_dxe_smoke_overlay_step(const char *step, int cpu);
void hv_j715_mu_dxe_smoke_record_proxy_trap(const struct exc_info *ctx, u32 reason, u32 type);
void hv_j715_mu_dxe_smoke_capture_bugcheck(void);
void hv_j715_mu_dxe_smoke_capture_reset_stack(u64 fp, u64 lr);
void hv_j715_print_percpu_telemetry(void);

#endif
