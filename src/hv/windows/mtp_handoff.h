/* SPDX-License-Identifier: MIT */
#ifndef HV_WINDOWS_MTP_HANDOFF_H
#define HV_WINDOWS_MTP_HANDOFF_H

#include "types.h"

#define HV_MTP_J715_STAGE_PA 0x10120000000ULL
#define HV_MTP_RESERVE_SIZE  0x200000ULL

bool hv_windows_mtp_prepare(void);
bool hv_windows_mtp_map_guest(void);
bool hv_windows_mtp_stop(void);
void hv_windows_mtp_poll(void);
void hv_windows_mtp_report(void);

struct hv_windows_mtp_diag_info {
    bool ready;
    bool failed;
    u32 rx_count;
    u32 irq_mask;
    u32 irq_flag;
    u64 polls;
};

void hv_windows_mtp_diag(struct hv_windows_mtp_diag_info *out);

#endif
