/* SPDX-License-Identifier: MIT */
#ifndef J715_MU_SMOKE_HOST_TEST
#include "hv_j715_mu_smoke.h"
#include "adt.h"
#include "fb.h"
#include "heapblock.h"
#include "hv.h"
#include "iodev.h"
#include "mcc.h"
#include "memory.h"
#include "soc.h"
#include "string.h"
#include "utils.h"
#include "wdt.h"
#include "xnuboot.h"

#include "tinf/tinf.h"

#include "../hv.h"

extern void aura_sha256(const void *data, size_t size, u8 digest[32]);
#define J715_MU_SMOKE_PHYS_PTR(pa) ((void *)(uintptr_t)(pa))
#define J715_MU_SMOKE_PAYLOAD_PA() ((u64)(uintptr_t)_payload_start)
#define J715_MU_SMOKE_BASE_PA()    ((u64)(uintptr_t)_base)
#endif

#define J715_MU_SMOKE_WATCHDOG_SECONDS  45
#define J715_MU_SMOKE_RESULT_MS         8000
#define J715_MU_SMOKE_DRAM_BASE         0x10000000000ULL
#define J715_MU_SMOKE_PAGE              0x4000ULL
#define J715_MU_SMOKE_ARENA_ALIGN       0x200000ULL
#define J715_MU_SMOKE_FD_RESERVATION    0x1e00000ULL
#define J715_MU_SMOKE_ADT_MAX           0x200000ULL
#define J715_MU_SMOKE_ARENA_BYTES       0x2200000ULL
#define J715_MU_SMOKE_PT_SLACK          0x1000000ULL
#define J715_MU_SMOKE_DEST_BASE         0x10220000000ULL
#define J715_MU_SMOKE_DEST_ADT          0x10220004000ULL
#define J715_MU_SMOKE_DEST_BYTES        (J715_MU_SMOKE_PAGE + J715_MU_SMOKE_ADT_MAX)
#define J715_MU_SMOKE_GUEST_TOP         0x10220400000ULL
#define J715_MU_SMOKE_PAYLOAD_MAGIC     0x3150554d3531374aULL /* "J715MUP1" */
#define J715_MU_SMOKE_CHECKPOINT_PASS   0x71ULL
#define J715_MU_SMOKE_CHECKPOINT_REJECT 0x7fULL

struct j715_mu_smoke_payload_hdr {
    u64 magic;
    u32 raw_size;
    u32 gz_size;
    u64 checkpoint_offset;
    u8 raw_sha256[32];
};

static volatile u64 j715_mu_checkpoint_pa;

static bool ranges_overlap(u64 a_base, u64 a_size, u64 b_base, u64 b_size)
{
    if (!a_size || !b_size)
        return false;
    if (a_base > UINT64_MAX - a_size || b_base > UINT64_MAX - b_size)
        return true;
    return a_base < b_base + b_size && b_base < a_base + a_size;
}

static bool window_overlaps_reserved(u64 base, u64 size, u64 fb_base, u64 fb_size)
{
    u64 aura_base = J715_MU_SMOKE_BASE_PA();
    u64 kdata_top = cur_boot_args.top_of_kernel_data;
    if (kdata_top > aura_base && ranges_overlap(base, size, aura_base, kdata_top - aura_base))
        return true;
    if (fb_size && ranges_overlap(base, size, fb_base, fb_size))
        return true;
    for (size_t i = 0; i < mcc_carveout_count; i++) {
        u64 cb = mcc_carveouts[i].base;
        u64 cs = mcc_carveouts[i].size;
        if (cs && ranges_overlap(base, size, cb, cs))
            return true;
    }
    return false;
}

bool hv_j715_mu_smoke_checkpoint_done(void)
{
    u64 pa = j715_mu_checkpoint_pa;
    if (!pa)
        return false;
    void *ptr = J715_MU_SMOKE_PHYS_PTR(pa);
    dc_ivac_range((void *)ALIGN_DOWN((uintptr_t)ptr, 64), 64);
    sysop("dsb sy");
    u64 stage = 0;
    memcpy(&stage, ptr, sizeof(stage));
    return stage == J715_MU_SMOKE_CHECKPOINT_PASS || stage == J715_MU_SMOKE_CHECKPOINT_REJECT;
}

static void mu_smoke_finish(const char *result) __attribute__((noreturn));
static void mu_smoke_finish(const char *result)
{
    fb_set_active(true);
    printf("\nJ715 MU PREPI SMOKE: %s\nRebooting in 8 seconds.\n", result);
    iodev_console_flush();
    mdelay(J715_MU_SMOKE_RESULT_MS);
    flush_and_reboot();
}

void hv_j715_mu_smoke_run(void)
{
    if (chip_id != T8132 || board_id != 0x2e || !adt_is_compatible(adt, 0, "J715AP"))
        mu_smoke_finish("REFUSED (wrong board)");
    if (!fb.hwptr || !fb.width || !fb.height)
        mu_smoke_finish("REFUSED (panel unavailable)");
    if (wdt_arm_seconds(J715_MU_SMOKE_WATCHDOG_SECONDS))
        mu_smoke_finish("REFUSED (watchdog unavailable)");

    fb_set_active(true);
    printf("\nJ715 MU PREPI SMOKE: RUNNING (45-second reset deadline)\n");

    u64 ram_start = cur_boot_args.phys_base;
    u64 ram_size = cur_boot_args.mem_size;
    u32 adt_size = cur_boot_args.devtree_size;
    if (ram_start < J715_MU_SMOKE_DRAM_BASE || !ram_size || ram_start > UINT64_MAX - ram_size ||
        cur_boot_args.revision < 1 || cur_boot_args.revision > 3 || cur_boot_args.version < 1 ||
        cur_boot_args.version > 3 || !adt || !adt_size || adt_size > J715_MU_SMOKE_ADT_MAX)
        mu_smoke_finish("FAIL (invalid host handoff)");

    u64 payload_pa = J715_MU_SMOKE_PAYLOAD_PA();
    u64 kdata_top = cur_boot_args.top_of_kernel_data;
    struct j715_mu_smoke_payload_hdr hdr;
    if (payload_pa > UINT64_MAX - sizeof(hdr) || payload_pa + sizeof(hdr) > kdata_top)
        mu_smoke_finish("FAIL (invalid embedded firmware)");

    const u8 *payload_ptr = J715_MU_SMOKE_PHYS_PTR(payload_pa);
    memcpy(&hdr, payload_ptr, sizeof(hdr));
    if (hdr.magic != J715_MU_SMOKE_PAYLOAD_MAGIC || hdr.raw_size < 0x8000 ||
        hdr.raw_size > J715_MU_SMOKE_FD_RESERVATION || !hdr.gz_size ||
        hdr.gz_size > kdata_top - (payload_pa + sizeof(hdr)) || hdr.checkpoint_offset < 8 ||
        hdr.checkpoint_offset > hdr.raw_size - sizeof(u64) || (hdr.checkpoint_offset & 7))
        mu_smoke_finish("FAIL (invalid embedded firmware)");

    if (hv_windows_configure(0) < 0 || hv_init() < 0)
        mu_smoke_finish("FAIL (hypervisor initialization)");

    u64 high = heapblock_high_water();
    u64 limit = heapblock_limit();
    u64 ram_end = ram_start + ram_size;
    if (high > UINT64_MAX - J715_MU_SMOKE_ARENA_ALIGN)
        mu_smoke_finish("FAIL (no room for guest)");

    u64 arena_base = ALIGN_UP(high, J715_MU_SMOKE_ARENA_ALIGN);
    if (arena_base < ram_start ||
        arena_base >
            J715_MU_SMOKE_DEST_BASE - (J715_MU_SMOKE_ARENA_BYTES + J715_MU_SMOKE_PT_SLACK) ||
        J715_MU_SMOKE_GUEST_TOP > ram_end ||
        (limit && limit < arena_base + J715_MU_SMOKE_ARENA_BYTES + J715_MU_SMOKE_PT_SLACK))
        mu_smoke_finish("FAIL (no room for guest)");

    u64 fb_base = 0, fb_size = 0;
    if (cur_boot_args.video.base && cur_boot_args.video.stride && cur_boot_args.video.height &&
        cur_boot_args.video.stride <= (1ULL << 20) && cur_boot_args.video.height <= (1ULL << 20)) {
        u64 raw_fb = cur_boot_args.video.base;
        u64 raw_bytes = cur_boot_args.video.stride * cur_boot_args.video.height;
        fb_base = ALIGN_DOWN(raw_fb, J715_MU_SMOKE_PAGE);
        fb_size = ALIGN_UP((raw_fb - fb_base) + raw_bytes, J715_MU_SMOKE_PAGE);
    }

    if (window_overlaps_reserved(arena_base, J715_MU_SMOKE_ARENA_BYTES, fb_base, fb_size) ||
        window_overlaps_reserved(J715_MU_SMOKE_DEST_BASE, J715_MU_SMOKE_DEST_BYTES, fb_base,
                                 fb_size))
        mu_smoke_finish("FAIL (guest overlaps reserved RAM)");

    void *alloc_ret = heapblock_alloc_aligned(J715_MU_SMOKE_ARENA_BYTES, J715_MU_SMOKE_ARENA_ALIGN);
    if ((u64)(uintptr_t)alloc_ret != arena_base)
        mu_smoke_finish("FAIL (no room for guest)");

    if (!limit || limit > J715_MU_SMOKE_DEST_BASE)
        heapblock_set_limit((void *)(uintptr_t)J715_MU_SMOKE_DEST_BASE);

    u8 *arena_ptr = J715_MU_SMOKE_PHYS_PTR(arena_base);
    u8 *dest_ptr = J715_MU_SMOKE_PHYS_PTR(J715_MU_SMOKE_DEST_BASE);
    memset(arena_ptr, 0, J715_MU_SMOKE_ARENA_BYTES);
    memset(dest_ptr, 0, J715_MU_SMOKE_DEST_BYTES);

    unsigned int dest_len = (unsigned int)J715_MU_SMOKE_FD_RESERVATION;
    unsigned int src_len = hdr.gz_size;
    int uz = tinf_gzip_uncompress(arena_ptr, &dest_len, payload_ptr + sizeof(hdr), &src_len);
    if (uz != TINF_OK || dest_len != hdr.raw_size)
        mu_smoke_finish("FAIL (firmware decompression)");

    u8 digest[32];
    aura_sha256(arena_ptr, hdr.raw_size, digest);
    if (memcmp(digest, hdr.raw_sha256, sizeof(digest)) != 0)
        mu_smoke_finish("FAIL (firmware checksum)");

    u64 fd_hdr_size = 0;
    u64 initial_ckpt = 0;
    memcpy(&fd_hdr_size, arena_ptr + 0x10, sizeof(fd_hdr_size));
    memcpy(&initial_ckpt, arena_ptr + hdr.checkpoint_offset, sizeof(initial_ckpt));
    if (memcmp(arena_ptr + 0x38, "ARM\x64", 4) != 0 ||
        fd_hdr_size != J715_MU_SMOKE_FD_RESERVATION ||
        memcmp(arena_ptr + hdr.checkpoint_offset - 8, "AURORAMU", 8) != 0 || initial_ckpt != 0)
        mu_smoke_finish("FAIL (invalid firmware header)");

    u64 guest_ba_pa = arena_base + J715_MU_SMOKE_FD_RESERVATION;
    u64 guest_adt_pa = guest_ba_pa + J715_MU_SMOKE_PAGE;
    struct boot_args *guest_ba = (struct boot_args *)(arena_ptr + J715_MU_SMOKE_FD_RESERVATION);
    u8 *guest_adt = arena_ptr + J715_MU_SMOKE_FD_RESERVATION + J715_MU_SMOKE_PAGE;

    memcpy(guest_adt, adt, adt_size);
    *guest_ba = cur_boot_args;
    guest_ba->phys_base = arena_base;
    guest_ba->mem_size = J715_MU_SMOKE_GUEST_TOP - arena_base;
    if (cur_boot_args.virt_base > UINT64_MAX - (arena_base - ram_start))
        mu_smoke_finish("FAIL (invalid host handoff)");
    guest_ba->virt_base = cur_boot_args.virt_base + (arena_base - ram_start);
    u64 adt_off = guest_adt_pa - arena_base;
    if (guest_ba->virt_base > UINT64_MAX - adt_off)
        mu_smoke_finish("FAIL (invalid host handoff)");
    guest_ba->devtree = (void *)(uintptr_t)(guest_ba->virt_base + adt_off);
    guest_ba->devtree_size = adt_size;
    guest_ba->top_of_kernel_data = arena_base + J715_MU_SMOKE_ARENA_BYTES;

    struct boot_args expected_ba = *guest_ba;

    dc_civac_range(arena_ptr, J715_MU_SMOKE_ARENA_BYTES);
    dc_civac_range(dest_ptr, J715_MU_SMOKE_DEST_BYTES);
    sysop("dsb sy");
    ic_ialluis();
    sysop("dsb ish");
    sysop("isb");

    /* Map only the isolated firmware/source arena and the Mu handoff target pages. */
    if (hv_map_hw(arena_base, arena_base, J715_MU_SMOKE_ARENA_BYTES) < 0 ||
        hv_map_hw(J715_MU_SMOKE_DEST_BASE, J715_MU_SMOKE_DEST_BASE, J715_MU_SMOKE_DEST_BYTES) < 0)
        mu_smoke_finish("FAIL (guest mapping)");

    j715_mu_checkpoint_pa = arena_base + hdr.checkpoint_offset;
    u64 regs[4] = {guest_ba_pa, 0, 0, 0};
    int status = hv_start((void *)(uintptr_t)arena_base, regs);
    j715_mu_checkpoint_pa = 0;

    /* Guest PrePi ran with EL1 MMU/D-cache off; invalidate any prefetched EL2 cache lines. */
    dc_ivac_range(arena_ptr + ALIGN_DOWN(hdr.checkpoint_offset, 64), 128);
    dc_ivac_range(dest_ptr, J715_MU_SMOKE_DEST_BYTES);
    sysop("dsb sy");
    sysop("isb");

    u64 ckpt = 0;
    memcpy(&ckpt, arena_ptr + hdr.checkpoint_offset, sizeof(ckpt));
    printf("J715 MU PREPI TELEMETRY: status=%d ckpt=0x%lx mu_base=0x%lx adt_size=0x%x\n", status,
           ckpt, arena_base, adt_size);

    if (status != 1)
        mu_smoke_finish("FAIL (guest exit)");
    if (ckpt == J715_MU_SMOKE_CHECKPOINT_REJECT)
        mu_smoke_finish("FAIL (Mu rejected handoff 0x7f)");
    if (ckpt != J715_MU_SMOKE_CHECKPOINT_PASS)
        mu_smoke_finish("FAIL (Mu checkpoint)");
    if (memcmp(dest_ptr, &expected_ba, sizeof(expected_ba)) != 0 ||
        memcmp(dest_ptr + J715_MU_SMOKE_PAGE, adt, adt_size) != 0)
        mu_smoke_finish("FAIL (handoff copy mismatch)");

    mu_smoke_finish("PASS (checkpoint 0x71, boot_args+ADT verified)");
}
