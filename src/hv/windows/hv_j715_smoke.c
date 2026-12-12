/* SPDX-License-Identifier: MIT */
#include "hv_j715_smoke.h"
#include "hv.h"
#include "../hv.h"
#include "adt.h"
#include "fb.h"
#include "heapblock.h"
#include "iodev.h"
#include "mcc.h"
#include "memory.h"
#include "soc.h"
#include "string.h"
#include "utils.h"
#include "wdt.h"
#include "xnuboot.h"

#define J715_SMOKE_WATCHDOG_SECONDS 45
#define J715_SMOKE_RESULT_MS        8000
#define J715_SMOKE_PAGE_BYTES       0x4000
#define J715_SMOKE_ALIGN            0x10000
#define J715_SMOKE_GUEST_BYTES      (2 * J715_SMOKE_PAGE_BYTES)

extern const u8 j715_smoke_image_start[], j715_smoke_image_results[], j715_smoke_image_end[];

/* Result ABI shared with tests/e2e/windows_hv_smoke.S. */
static bool smoke_passed(int status, const volatile u64 *out, u64 nonce, u64 bootargs)
{
    return status == 1 && out[0] == 0x314b4d534e495741ULL && out[1] == 1 && out[2] == 4 &&
           out[3] == 0x10001 && out[4] == 0xffffffff && out[5] == 0x10001 &&
           out[6] == 0xffffffff && !out[7] && out[8] == nonce && out[9] == nonce &&
           out[10] == 4 && out[11] == bootargs && out[12] == 0x49435350454e4f44ULL &&
           !out[13] && !out[14] && !out[15];
}

static void smoke_finish(const char *result) __attribute__((noreturn));
static void smoke_finish(const char *result)
{
    fb_set_active(true);
    printf("\nJ715 PSCI SMOKE: %s\nRebooting in 8 seconds.\n", result);
    iodev_console_flush();
    mdelay(J715_SMOKE_RESULT_MS);
    flush_and_reboot();
}

void hv_j715_smoke_run(void)
{
    if (chip_id != T8132 || board_id != 0x2e || !adt_is_compatible(adt, 0, "J715AP"))
        smoke_finish("REFUSED (wrong board)");
    if (!fb.hwptr || !fb.width || !fb.height)
        smoke_finish("REFUSED (panel unavailable)");
    if (wdt_arm_seconds(J715_SMOKE_WATCHDOG_SECONDS))
        smoke_finish("REFUSED (watchdog unavailable)");

    fb_set_active(true);
    printf("\nJ715 PSCI SMOKE: RUNNING (45-second reset deadline)\n");
    if (hv_windows_configure(0) < 0 || hv_init() < 0)
        smoke_finish("FAIL (hypervisor initialization)");

    size_t image_size = (uintptr_t)j715_smoke_image_end - (uintptr_t)j715_smoke_image_start;
    size_t result_offset = (uintptr_t)j715_smoke_image_results - (uintptr_t)j715_smoke_image_start;
    if (image_size != 0x2000 || result_offset != 0x1000)
        smoke_finish("FAIL (invalid embedded guest)");

    u64 high = heapblock_high_water();
    u64 limit = heapblock_limit();
    u64 ram_start = cur_boot_args.phys_base;
    u64 ram_size = cur_boot_args.mem_size;
    if (high > UINT64_MAX - J715_SMOKE_ALIGN || ram_start > UINT64_MAX - ram_size)
        smoke_finish("FAIL (invalid RAM bounds)");
    u64 base = ALIGN_UP(high, J715_SMOKE_ALIGN);
    u64 ram_end = ram_start + ram_size;
    if (base < ram_start || base > ram_end || J715_SMOKE_GUEST_BYTES > ram_end - base ||
        (limit && (base > limit || J715_SMOKE_GUEST_BYTES > limit - base)))
        smoke_finish("FAIL (no room for guest)");
    for (size_t i = 0; i < mcc_carveout_count; i++) {
        u64 start = mcc_carveouts[i].base;
        u64 size = mcc_carveouts[i].size;
        if (size && (start > UINT64_MAX - size ||
                     (base < start + size && start < base + J715_SMOKE_GUEST_BYTES)))
            smoke_finish("FAIL (guest overlaps reserved RAM)");
    }

    void *guest = heapblock_alloc_aligned(J715_SMOKE_GUEST_BYTES, J715_SMOKE_ALIGN);
    struct boot_args *args = (void *)(base + J715_SMOKE_PAGE_BYTES);
    u64 *out = (void *)(base + result_offset);
    const u64 nonce = get_ticks() | 1;
    memset(guest, 0, J715_SMOKE_GUEST_BYTES);
    memcpy(guest, j715_smoke_image_start, image_size);
    out[8] = nonce;
    args->phys_base = base;
    args->mem_size = J715_SMOKE_GUEST_BYTES;
    args->top_of_kernel_data = base + J715_SMOKE_GUEST_BYTES;
    dc_civac_range(guest, J715_SMOKE_GUEST_BYTES);
    sysop("dsb sy");
    ic_ialluis();
    sysop("dsb ish");
    sysop("isb");

    /* No general device or RAM passthrough. Leave the physical watchdog armed. */
    if (hv_map_hw(base, base, J715_SMOKE_GUEST_BYTES) < 0)
        smoke_finish("FAIL (guest mapping)");
    u64 regs[4] = {(u64)args, 0, 0, 0};
    int status = hv_start(guest, regs);
    smoke_finish(smoke_passed(status, out, nonce, (u64)args) ? "PASS" : "FAIL (guest result)");
}
