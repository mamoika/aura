/* SPDX-License-Identifier: MIT */
/*
 * J715 (MacBook Air 15" M4, T8132) Mu DXE + UEFI console smoke.
 *
 * Successor of the hardware-tested PrePi smoke (hv_j715_mu_smoke.c). The
 * embedded firmware is the J715_DXE_SMOKE Mu profile: PrePi validates the same
 * Aura handoff, then continues through HOBs, MMU and the DXE core into a
 * reduced driver set (native AIC, timer, SimpleFb, console stack, BDS). Its
 * J715DxeSmokeDxe driver prints on the panel through GraphicsConsole, measures
 * timer interrupts, writes a record and powers the guest off through PSCI.
 *
 * Legacy guest layout (one 1 GiB RAM window):
 *   0x10140000000  Mu FD (30 MiB reservation), PrePi runs in place
 *   +0x1e00000     source boot_args (x0), then the source ADT copy
 *   0x10144000000  Mu's boot_args copy, 0x10144004000 Mu's ADT copy
 *   0x10144002000  J715DxeSmokeDxe record (inside the reserved boot_args page)
 * The WinPE payload uses a 3 GiB window at the same base. It places the FD at
 * +128 MiB, with NTASIRDK at the end of the FD reservation and boot_args/ADT at +112 MiB.
 * MMIO below DRAM is mapped through as for every standalone Mu boot; UART0 is
 * hooked so Mu's serial log is captured and shown if the smoke fails.
 *
 * Recovery: a 90 s hardware watchdog stays armed for the whole run, the EL2
 * tick ends the guest after 60 s, and every outcome reboots to macOS.
 */
#ifndef J715_MU_DXE_SMOKE_HOST_TEST
#include "hv_j715_mu_dxe_smoke.h"
#include "adt.h"
#include "chainload.h"
#include "fb.h"
#include "heapblock.h"
#include "hv.h"
#include "hv_ahci.h"
#include "hv_ahci_nvme.h"
#include "iodev.h"
#include "malloc.h"
#include "mcc.h"
#include "memory.h"
#include "mtp_handoff.h"
#include "nvme.h"
#include "pmgr.h"
#include "smp.h"
#include "soc.h"
#include "spmi.h"
#include "string.h"
#include "tps6598x.h"
#include "utils.h"
#include "wdt.h"
#include "windows_gpu_fw.h"
#include "xnuboot.h"

#include "tinf/tinf.h"

#include "../hv.h"

extern void aura_sha256(const void *data, size_t size, u8 digest[32]);
#define DXE_PHYS_PTR(pa) ((void *)(uintptr_t)(pa))
#define DXE_PAYLOAD_PA() ((u64)(uintptr_t)_payload_start)
#define DXE_BASE_PA()    ((u64)(uintptr_t)_base)
#define DXE_NOW()        mrs(CNTPCT_EL0)
#define DXE_FREQ()       mrs(CNTFRQ_EL0)
#endif

#define DXE_WATCHDOG_SECONDS 90
#define DXE_DEADLINE_SECONDS 60
/*
 * WinPE runs end at 40 s so that the worst case still shows its report before the
 * 90 s hardware reset: 40 s guest + up to 8 s draining CPUs (hv_join_cpus()) + a few
 * seconds of staging.  The report itself re-arms the watchdog for its display time.
 */
#ifdef J715_MU_DXE_SMOKE_HOST_TEST
#define DXE_WINPE_DEADLINE_SECONDS 55
#else
#define DXE_WINPE_DEADLINE_SECONDS 120
#endif
#define DXE_RESULT_MS        10000
#define WINPE_RESULT_MS      20000
#define DXE_DRAM_BASE        0x10000000000ULL
#define DXE_PAGE             0x4000ULL
#define DXE_FD_RESERVATION   0x1e00000ULL
#define DXE_ADT_MAX          0x200000ULL
#define DXE_GUEST_BASE       0x10140000000ULL
#define DXE_GUEST_SIZE       0x40000000ULL
#define DXE_SRC_BA           (DXE_GUEST_BASE + DXE_FD_RESERVATION)
#define DXE_WINPE_GUEST_SIZE  0x280000000ULL
#define DXE_WINPE_GUEST_FALLBACK 0xc0000000ULL
#define DXE_WINPE_FD_PA       (DXE_GUEST_BASE + 0x08000000)
#define DXE_WINPE_SRC_BA      (DXE_GUEST_BASE + 0x07000000)
#define DXE_DEST_BA          0x10144000000ULL
#define DXE_DEST_BYTES       (DXE_PAGE + DXE_ADT_MAX)
#define DXE_RECORD_PA        (DXE_DEST_BA + 0x2000)
#define DXE_ALLOC_TRACE_PA   (DXE_DEST_BA + 0x2400)
#define DXE_ALLOC_TRACE_MAGIC 0x31434c413531374aULL /* "J715ALC1" */
#define DXE_ALLOC_TRACE_COUNT 8
#define DXE_PT_SLACK         0x1000000ULL
#define DXE_MMIO_BASE        0x4000ULL
#define DXE_GENERIC_DRAM_MIN 0x100000000ULL /* a carveout this large is the DRAM region itself */
#define DXE_PAYLOAD_MAGIC    0x3144554d3531374aULL /* "J715MUD1" */
#define DXE_WINPE_MAGIC      0x3244554d3531374aULL /* "J715MUD2" */
#define DXE_RDK_HEADER_SIZE  4096
#define DXE_RDK_MAX_IMAGE    0x40000000ULL
#define DXE_RECORD_MAGIC     0x314558443531374aULL /* "J715DXE1", J715DxeSmokeDxe.c */
#define DXE_PREPI_REJECT     0x7fULL
#define DXE_STAGE_PASS       0x5aULL
#define DXE_STAGE_TIMER      0x40ULL
#define DXE_STAGE_APP_ENTRY  0x50ULL
#define DXE_BDS_MAGIC        0x315344423531374aULL /* "J715BDS1", J715BdsSmokeApp.c */
#define DXE_RDK_MAGIC        0x314b44523531374aULL /* "J715RDK1", J715RamDiskBootApp */
#define DXE_PROFILE_RAMDISK  (1u << 1)             /* J715SmokeRecord.h J715_PROFILE_RAMDISK */
#define DXE_PROFILE_EBS      (1u << 2)             /* J715_PROFILE_EBS */
#define DXE_EBS_MAGIC        0x315342453531374aULL /* "J715EBS1", J715EbsSmokeApp */
#define DXE_PROFILE_WBM      (1u << 3)             /* J715_PROFILE_WBM */
#define DXE_WBM_MAGIC        0x314d42573531374aULL /* "J715WBM1", J715DxeSmokeDxe observer */
#define DXE_WBM_TEXT         64
#define DXE_UART_RING        16384
#define DXE_UART_TAIL        1500
#define WINLOAD_IMAGE_SIZE   0x34d000ULL
#define WINLOAD_ENTRY_RVA    0x5fc0ULL
#define WINLOAD_PE_TIMESTAMP 0x6bf1fa02U
#define WINLOAD_CODE_END     0x2a8000ULL
#define WINLOAD_VECTOR_BASE  0x1800ULL
#define WINLOAD_SYNC_LOOP    0x1a0cULL
#define NT_KERNEL_ALIGNMENT  0x200000ULL
#define NT_KERNEL_SIZE       0x124a000ULL
#define NT_KERNEL_STAMP      0x409ce488U
#define NT_KERNEL_ENTRY      0xaa2b90U
#define NT_KERNEL_CODE_RVA   0x2013c0ULL
#define NT_KERNEL_BUGCHECK_RVA     0xdbbf40ULL
#define NT_EPROCESS_PID_OFF        0x1c0ULL
#define NT_EPROCESS_IMAGE_NAME_OFF 0x328ULL
#define NT_EPROCESS_EXIT_STAT_OFF  0x614ULL

struct j715_dxe_payload_hdr {
    u64 magic;
    u32 raw_size;
    u32 gz_size;
    u64 checkpoint_offset;
    u8 raw_sha256[32];
};

/* Written by J715DxeSmokeDxe; layout shared with that driver. */
struct j715_dxe_record {
    u64 magic;
    u64 stage;
    u64 timer_ticks;
    u64 gop_base;
    u32 width;
    u32 height;
    u32 columns;
    u32 rows;
    /* BDS smoke extension (Mu Include/J715SmokeRecord.h), written by J715BdsSmokeApp. */
    u64 bds_magic;
    u64 bds_failures;
    u64 image_base;
    u64 conventional_pages;
    u32 memmap_entries;
    u32 block_io_handles;
    u32 fs_handles;
    u32 acpi_tables;
    u32 wait_event_ms;
    u32 profile; /* J715_PROFILE_*, set by the DXE smoke driver; 0 on older images */
    /* RAM disk smoke extension, written by \EFI\BOOT\BOOTAA64.EFI (J715RamDiskBootApp). */
    u64 rdk_magic;
    u64 rdk_failures;
    u64 rdk_base;
    u64 rdk_size;
    u32 boot_file_size;
    u32 marker_bytes;
    /* ExitBootServices + runtime extension, written by J715EbsSmokeApp. */
    u64 ebs_magic;
    u64 ebs_failures;
    u64 runtime_pages;
    u64 st_gettime_boot;
    u64 st_exit;
    u64 st_gettime_rt;
    u64 st_getvar_rt;
    u64 st_svam;
    u64 st_gettime_virt;
    u64 rtc_stamp;
    u32 ebs_attempts;
    u32 runtime_descriptors;
    u32 post_ebs_ms;
    u32 reset_via;
    /* Windows Boot Manager observer, written by J715DxeSmokeDxe (offset 240). */
    u64 wbm_magic;
    u32 heartbeat;
    u32 loaded_images;
    u64 boot_image_base;
    u64 boot_image_size;
    u32 boot_image_stamp;
    u32 boot_image_machine;
    u32 boot_image_loads;
    u32 images_after_boot;
    u32 text_writes;
    u32 ebs_signaled;
    u32 gop_set_modes;
    u32 heartbeat_at_boot;
    char last_text[DXE_WBM_TEXT];
} PACKED;

struct j715_allocate_pages_call {
    u64 caller, requested, allocated, pages, status;
    u32 type, memory_type;
};

struct j715_allocate_pages_trace {
    u64 magic, dxe_base, dxe_size;
    u32 calls, exact_failures;
    struct j715_allocate_pages_call recent[DXE_ALLOC_TRACE_COUNT];
    struct j715_allocate_pages_call failed_exact[DXE_ALLOC_TRACE_COUNT];
};

_Static_assert(sizeof(struct j715_allocate_pages_call) == 48, "J715 AllocatePages call layout");
_Static_assert(sizeof(struct j715_allocate_pages_trace) == 800, "J715 AllocatePages trace layout");

static volatile bool dxe_active;
static volatile bool dxe_deadline_hit;
static volatile u64 dxe_start;
static volatile u64 dxe_checkpoint_pa;
static u64 dxe_guest_size = DXE_GUEST_SIZE;
static bool dxe_probe_winload;
static u64 dxe_last_guest_pc;
static u64 dxe_last_probe_page;
static u64 dxe_winload_pc;
static u64 dxe_winload_base;
static struct {
    bool seen, opcode_valid;
    u64 elr, esr, far, spsr;
    u32 opcode;
} dxe_winload_fault;
static struct {
    u64 base, first_pc, pc, lr, vbar, elr, esr, far, spsr;
    u32 instruction, fault_instruction;
    bool fault_instruction_valid;
} dxe_kernel_sample;
static struct {
    bool seen, insn_valid, l2c_valid;
    u32 reason, type, insn;
    int cpu;
    u64 elr, elr_phys, esr, far, far_phys, ipa, afsr1, spsr, x[4];
    u64 el1_vbar, el1_esr, el1_elr, el1_far;
    u64 l2c_sts, l2c_adr, l2c_inf;
} dxe_proxy_trap;
static struct {
    bool valid, has_eproc;
    u64 data[5];
    u64 pid;
    u32 exit_status;
    char proc[32];
    u64 stack[8];
    u32 stack_len;
} dxe_bugcheck;
static u64 dxe_uart_base;
static char dxe_uart_ring[DXE_UART_RING];
static u32 dxe_uart_total;
static const char dxe_sync_exception[] = "Synchronous Exception at ";
static size_t dxe_exception_match;
static bool dxe_sync_exception_seen;

bool hv_j715_mu_dxe_smoke_active(void)
{
    return dxe_active;
}

bool hv_j715_mu_dxe_smoke_winpe_active(void)
{
    return dxe_active && dxe_probe_winload;
}

bool hv_j715_mu_dxe_smoke_in_ram(u64 base, u64 size)
{
    return base >= DXE_GUEST_BASE && size <= dxe_guest_size &&
           base - DXE_GUEST_BASE <= dxe_guest_size - size;
}

static bool dxe_win11_nvme_attached;
static const char *dxe_win11_diag = "init";

static unsigned dxe_deadline_seconds(void)
{
    if (dxe_win11_nvme_attached)
        return 86400;
    return dxe_probe_winload ? DXE_WINPE_DEADLINE_SECONDS : DXE_DEADLINE_SECONDS;
}

static u64 appended_disk_size(const u8 *disk, u64 available)
{
    u32 version, header_size;
    u64 image_size;

    if (available < DXE_RDK_HEADER_SIZE || memcmp(disk, "NTASIRDK", 8) != 0)
        return 0;
    memcpy(&version, disk + 8, sizeof(version));
    memcpy(&header_size, disk + 12, sizeof(header_size));
    memcpy(&image_size, disk + 16, sizeof(image_size));
    if (version != 2 || header_size != DXE_RDK_HEADER_SIZE || !image_size ||
        (image_size & 511) || image_size > DXE_RDK_MAX_IMAGE ||
        image_size > available - header_size)
        return 0;
    return header_size + image_size;
}

#ifndef J715_MU_DXE_SMOKE_HOST_TEST
static bool gpt_name_is_j715winpe(const u8 *utf16)
{
    static const char want[] = "J715WINPE";
    for (size_t i = 0; i < sizeof(want) - 1; i++) {
        if (utf16[i * 2] != (u8)want[i] || utf16[i * 2 + 1] != 0)
            return false;
    }
    return utf16[(sizeof(want) - 1) * 2] == 0 && utf16[(sizeof(want) - 1) * 2 + 1] == 0;
}

static bool gpt_name_is_j715win11(const u8 *utf16)
{
    static const char want[] = "J715WIN11";
    for (size_t i = 0; i < sizeof(want) - 1; i++) {
        if (utf16[i * 2] != (u8)want[i] || utf16[i * 2 + 1] != 0)
            return false;
    }
    return utf16[(sizeof(want) - 1) * 2] == 0 && utf16[(sizeof(want) - 1) * 2 + 1] == 0;
}

/* Parse any nvme.sart= variable appended by Stage-1 chainload_image(). */
static void j715_adopt_chained_sart(const u8 *start, const u8 *end)
{
    static const char prefix[] = "nvme.sart=";
    const size_t plen = sizeof(prefix) - 1;
    if (!start || end <= start || (size_t)(end - start) < plen + 2)
        return;
    for (const u8 *p = start; p + plen < end; p++) {
        if (memcmp(p, prefix, plen) == 0) {
            const u8 *q = p + plen;
            while (q < end && *q && *q != '\n' && *q != '\r')
                q++;
            size_t vlen = (size_t)(q - (p + plen));
            if (vlen > 0 && vlen < 512) {
                char buf[512];
                memcpy(buf, p + plen, vlen);
                buf[vlen] = 0;
                if (nvme_set_sart_var(buf))
                    printf("J715 NVMe: adopted Stage-1 nvme.sart handoff\n");
                return;
            }
        }
    }
}

#define J715_STG2_OFFSET_BLKS 524288ULL /* +2.0 GiB inside the 2.38 GiB J715WINPE partition */
#define J715_STG2_MAX_BYTES   (32ULL << 20)

static void dxe_finish(const char *result, bool show_log) __attribute__((noreturn));

bool hv_j715_try_chainload_stage2(void)
{
    u64 payload_pa = DXE_PAYLOAD_PA();
    u64 kdata_top = cur_boot_args.top_of_kernel_data;
    if (kdata_top >= payload_pa + sizeof(struct j715_dxe_payload_hdr)) {
        struct j715_dxe_payload_hdr hdr;
        memcpy(&hdr, DXE_PHYS_PTR(payload_pa), sizeof(hdr));
        if (hdr.magic == DXE_PAYLOAD_MAGIC || hdr.magic == DXE_WINPE_MAGIC)
            return false; /* Already Stage-2 or embedded image. */
    }

    fb_set_active(true);
    printf("\nJ715 STAGE-1 CHAINLOADER: loading Stage-2 from NVMe...\n");
    wdt_arm_seconds(45);

    const u32 nsid = 1;
    const u32 blk = 4096;
    u8 *sec = memalign(blk, blk);
    u8 *hdr = memalign(blk, blk);
    u8 *bounce = memalign(blk, (size_t)NVME_MAX_READ_BLOCKS * blk);
    if (!sec || !hdr || !bounce) {
        free(sec);
        free(hdr);
        free(bounce);
        dxe_finish("FAIL (Stage-1 DMA alloc)", false);
    }

    if (!nvme_init()) {
        free(sec);
        free(hdr);
        free(bounce);
        dxe_finish("FAIL (Stage-1 nvme_init)", false);
    }
    char *sart_var = nvme_sart_var();

    u64 found_first = 0, found_last = 0;
    if (nvme_read(nsid, 1, sec) && memcmp(sec, "EFI PART", 8) == 0) {
        u64 part_lba = 0;
        u32 num_parts = 0, ent_size = 0;
        memcpy(&part_lba, sec + 72, sizeof(part_lba));
        memcpy(&num_parts, sec + 80, sizeof(num_parts));
        memcpy(&ent_size, sec + 84, sizeof(ent_size));
        if (ent_size >= 128 && ent_size <= blk && (blk % ent_size) == 0 && num_parts &&
            num_parts <= 256) {
            u32 per_blk = blk / ent_size;
            u32 ent_blks = (num_parts + per_blk - 1) / per_blk;
            for (u32 b = 0; b < ent_blks && !found_first; b++) {
                if (!nvme_read(nsid, part_lba + b, sec))
                    break;
                for (u32 i = 0; i < per_blk && b * per_blk + i < num_parts; i++) {
                    const u8 *e = sec + i * ent_size;
                    u64 tlo = 0, thi = 0, first = 0, last = 0;
                    memcpy(&tlo, e, 8);
                    memcpy(&thi, e + 8, 8);
                    memcpy(&first, e + 32, 8);
                    memcpy(&last, e + 40, 8);
                    if ((!tlo && !thi) || !first || last < first)
                        continue;
                    if (last - first + 1 <= J715_STG2_OFFSET_BLKS + 2)
                        continue;
                    if (nvme_read(nsid, first + J715_STG2_OFFSET_BLKS, hdr) &&
                        memcmp(hdr, "J715STG2", 8) == 0) {
                        found_first = first;
                        found_last = last;
                        break;
                    }
                }
            }
        }
    }

    if (!found_first) {
        nvme_shutdown();
        free(sec);
        free(hdr);
        free(bounce);
        dxe_finish("FAIL (Stage-1: J715STG2 not found on NVMe)", false);
    }

    u32 stg2_size = 0;
    memcpy(&stg2_size, hdr + 8, sizeof(stg2_size));
    u64 max_avail = (found_last - (found_first + J715_STG2_OFFSET_BLKS)) * (u64)blk;
    if (!stg2_size || stg2_size > J715_STG2_MAX_BYTES || stg2_size > max_avail) {
        nvme_shutdown();
        free(sec);
        free(hdr);
        free(bounce);
        dxe_finish("FAIL (Stage-1: invalid J715STG2 size)", false);
    }

    u8 *stg2_buf = memalign(SZ_16K, ALIGN_UP(stg2_size, SZ_16K));
    if (!stg2_buf) {
        nvme_shutdown();
        free(sec);
        free(hdr);
        free(bounce);
        dxe_finish("FAIL (Stage-1: Stage-2 alloc)", false);
    }

    u64 data_lba = found_first + J715_STG2_OFFSET_BLKS + 1;
    u64 total_blks = (stg2_size + blk - 1) / blk;
    printf("J715 STAGE-1: reading %u KiB Stage-2 at LBA %lu...\n", stg2_size >> 10, data_lba);
    u64 done = 0;
    while (done < total_blks) {
        u32 chunk = (u32)((total_blks - done > NVME_MAX_READ_BLOCKS) ? NVME_MAX_READ_BLOCKS
                                                                     : (total_blks - done));
        if (!nvme_read_blocks(nsid, data_lba + done, bounce, chunk)) {
            nvme_shutdown();
            free(stg2_buf);
            free(sec);
            free(hdr);
            free(bounce);
            dxe_finish("FAIL (Stage-1: NVMe read error)", false);
        }
        u64 copy_bytes = (u64)chunk * blk;
        u64 off = done * blk;
        if (off + copy_bytes > stg2_size)
            copy_bytes = stg2_size - off;
        memcpy(stg2_buf + off, bounce, copy_bytes);
        done += chunk;
    }

    nvme_shutdown();
    free(sec);
    free(hdr);
    free(bounce);

    printf("J715 STAGE-1: chainloading Stage-2 (%u bytes)...\n", stg2_size);
    char *vars[1] = {sart_var};
    if (chainload_image(stg2_buf, stg2_size, sart_var ? vars : NULL, sart_var ? 1 : 0) < 0)
        dxe_finish("FAIL (Stage-1: chainload_image refused)", false);
    return true;
}

static bool load_winpe_from_nvme(u8 *dst, u64 max_bytes, u64 *out_size,
                                 struct hv_ahci_nvme_req *win11_req, bool *win11_found)
{
    const u32 nsid = 1;
    const u32 blk = 4096;
    if (win11_found)
        *win11_found = false;
    u8 *sec = memalign(blk, blk);
    u8 *bounce = memalign(blk, (size_t)NVME_MAX_READ_BLOCKS * blk);
    if (!sec || !bounce) {
        free(sec);
        free(bounce);
        printf("J715 NVMe: failed to allocate DMA buffers\n");
        return false;
    }

    bool ok = false;
    bool keep_nvme_open = false;
    u64 t0 = DXE_NOW();
    if (!nvme_init()) {
        printf("J715 NVMe: nvme_init() failed\n");
        goto out_free;
    }

    if (!nvme_read(nsid, 1, sec) || memcmp(sec, "EFI PART", 8) != 0) {
        printf("J715 NVMe: GPT header missing at LBA 1\n");
        goto out_shutdown;
    }
    u8 disk_guid[16];
    memcpy(disk_guid, sec + 56, 16);
    u64 part_lba = 0;
    u32 num_parts = 0, ent_size = 0;
    memcpy(&part_lba, sec + 72, sizeof(part_lba));
    memcpy(&num_parts, sec + 80, sizeof(num_parts));
    memcpy(&ent_size, sec + 84, sizeof(ent_size));
    if (ent_size < 128 || ent_size > blk || (blk % ent_size) != 0 || !num_parts || num_parts > 256) {
        printf("J715 NVMe: unsupported GPT geometry (lba=%lu n=%u esz=%u)\n", part_lba, num_parts,
               ent_size);
        goto out_shutdown;
    }

    u64 found_first = 0, found_last = 0;
    u8 *hdr = memalign(blk, blk);
    if (!hdr)
        goto out_shutdown;
    u32 per_blk = blk / ent_size;
    u32 ent_blks = (num_parts + per_blk - 1) / per_blk;
    for (u32 b = 0; b < ent_blks; b++) {
        if (!nvme_read(nsid, part_lba + b, sec))
            break;
        for (u32 i = 0; i < per_blk && b * per_blk + i < num_parts; i++) {
            const u8 *e = sec + i * ent_size;
            u64 type_lo = 0, type_hi = 0, first = 0, last = 0;
            memcpy(&type_lo, e, 8);
            memcpy(&type_hi, e + 8, 8);
            memcpy(&first, e + 32, 8);
            memcpy(&last, e + 40, 8);
            if ((!type_lo && !type_hi) || !first || last < first)
                continue;
            u64 pbytes = (last - first + 1) * (u64)blk;
            static const u8 ms_basic_data[16] = {
                0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
                0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7,
            };
            if (win11_req && win11_found && !*win11_found && pbytes >= (16ULL << 30) &&
                memcmp(e, ms_basic_data, 16) == 0 &&
                (gpt_name_is_j715win11(e + 56) ||
                 (nvme_read(nsid, first, hdr) && memcmp(hdr + 512, "EFI PART", 8) == 0))) {
                memset(win11_req, 0, sizeof(*win11_req));
                memcpy(win11_req->magic, HV_AHCI_NVME_REQ_MAGIC, 8);
                win11_req->version = HV_AHCI_NVME_REQ_VERSION;
                win11_req->flags = HV_AHCI_NVME_RW;
                memcpy(win11_req->disk_guid, disk_guid, 16);
                memcpy(win11_req->part_guid, e + 16, 16);
                memcpy(win11_req->type_guid, e + 0, 16);
                win11_req->first_lba = first;
                win11_req->last_lba = last;
                win11_req->min_bytes = 1ULL << 30;
                memcpy(win11_req->name, e + 56, sizeof(win11_req->name));
                *win11_found = true;
                printf("J715 NVMe: found J715WIN11 partition LBA [%lu, %lu] (%lu GiB)\n", first,
                       last, pbytes >> 30);
                continue;
            }
            if (!found_first) {
                if (gpt_name_is_j715winpe(e + 56)) {
                    found_first = first;
                    found_last = last;
                } else if (pbytes >= DXE_RDK_HEADER_SIZE && nvme_read(nsid, first, hdr) &&
                           appended_disk_size(hdr, pbytes < max_bytes ? pbytes : max_bytes)) {
                    found_first = first;
                    found_last = last;
                }
            }
        }
    }
    free(hdr);

    if (!found_first) {
        printf("J715 NVMe: no GPT partition with NTASIRDK v2 header found on disk0\n");
        goto out_shutdown;
    }

    u64 part_bytes = (found_last - found_first + 1) * (u64)blk;
    if (!nvme_read(nsid, found_first, sec)) {
        printf("J715 NVMe: failed to read NTASIRDK header at LBA %lu\n", found_first);
        goto out_shutdown;
    }
    u64 total_size = appended_disk_size(sec, part_bytes < max_bytes ? part_bytes : max_bytes);
    if (!total_size) {
        printf("J715 NVMe: J715WINPE at LBA %lu..%lu lacks valid NTASIRDK v2 header\n", found_first,
               found_last);
        goto out_shutdown;
    }

    u64 total_blks = (total_size + blk - 1) / blk;
    printf("J715 NVMe: loading J715WINPE (%lu MiB, %lu blocks at LBA %lu)...\n", total_size >> 20,
           total_blks, found_first);
    u64 done = 0;
    while (done < total_blks) {
        u32 chunk = (u32)((total_blks - done > NVME_MAX_READ_BLOCKS) ? NVME_MAX_READ_BLOCKS
                                                                     : (total_blks - done));
        if (!nvme_read_blocks(nsid, found_first + done, bounce, chunk)) {
            printf("J715 NVMe: read failed at LBA %lu (chunk=%u)\n", found_first + done, chunk);
            goto out_shutdown;
        }
        u64 copy_bytes = (u64)chunk * blk;
        u64 offset = done * blk;
        if (offset + copy_bytes > total_size)
            copy_bytes = total_size - offset;
        memcpy(dst + offset, bounce, copy_bytes);
        done += chunk;
    }

    dc_civac_range(dst, total_size);
    u64 ms = (DXE_NOW() - t0) * 1000 / DXE_FREQ();
    printf("J715 NVMe: loaded %lu MiB in %lu ms\n", total_size >> 20, ms);
    *out_size = total_size;
    ok = true;
    keep_nvme_open = win11_found && *win11_found;

out_shutdown:
    if (!keep_nvme_open)
        nvme_shutdown();
out_free:
    free(bounce);
    free(sec);
    return ok;
}
#endif

static bool ranges_overlap(u64 a_base, u64 a_size, u64 b_base, u64 b_size)
{
    if (!a_size || !b_size)
        return false;
    if (a_base > UINT64_MAX - a_size || b_base > UINT64_MAX - b_size)
        return true;
    return a_base < b_base + b_size && b_base < a_base + a_size;
}

/*
 * The guest window must not touch Aura, the panel, the MCC TZ carveouts, or any
 * iBoot carveout in /chosen/carveout-memory-map. The one carveout allowed to
 * overlap is the generic DRAM region that fully contains the window.
 */
static bool window_is_reserved(u64 base, u64 size, u64 fb_base, u64 fb_size, u64 *hit_base,
                               u64 *hit_size)
{
    u64 aura_base = DXE_BASE_PA();
    u64 kdata_top = cur_boot_args.top_of_kernel_data;

    *hit_base = 0;
    *hit_size = 0;
    if (kdata_top > aura_base && ranges_overlap(base, size, aura_base, kdata_top - aura_base)) {
        *hit_base = aura_base;
        *hit_size = kdata_top - aura_base;
        return true;
    }
    if (fb_size && ranges_overlap(base, size, fb_base, fb_size)) {
        *hit_base = fb_base;
        *hit_size = fb_size;
        return true;
    }
    for (size_t i = 0; i < mcc_carveout_count; i++) {
        if (ranges_overlap(base, size, mcc_carveouts[i].base, mcc_carveouts[i].size)) {
            *hit_base = mcc_carveouts[i].base;
            *hit_size = mcc_carveouts[i].size;
            return true;
        }
    }

    int node = adt_path_offset(adt, "/chosen/carveout-memory-map");
    if (node < 0)
        return false;
    for (int poff = adt_first_property_offset(adt, node); poff >= 0;
         poff = adt_next_property_offset(adt, poff)) {
        const struct adt_property *prop = adt_get_property_by_offset(adt, poff);
        if (!prop || prop->size != 16)
            continue;
        u64 cb, cs;
        memcpy(&cb, prop->value, 8);
        memcpy(&cs, prop->value + 8, 8);
        if (!ranges_overlap(base, size, cb, cs))
            continue;
        if (cs >= DXE_GENERIC_DRAM_MIN && cb <= base && base + size <= cb + cs)
            continue;
        *hit_base = cb;
        *hit_size = cs;
        return true;
    }
    return false;
}

static bool handle_dxe_uart(struct exc_info *ctx, u64 addr, u64 *val, bool write, int width)
{
    UNUSED(ctx);
    UNUSED(width);
    u64 off = addr - dxe_uart_base;
    if (!write) {
        *val = (off == 0x10) ? 0x6 : 0; /* UTRSTAT: TXBE | TXE */
        return true;
    }
    if (off == 0x20) { /* UTXH */
        char ch = (char)(*val & 0xff);
        dxe_uart_ring[dxe_uart_total % DXE_UART_RING] = ch;
        dxe_uart_total++;
        /* Mu emits this before dumping registers or writing to ConOut. */
        if (!dxe_sync_exception_seen) {
            if (ch == dxe_sync_exception[dxe_exception_match])
                dxe_exception_match++;
            else
                dxe_exception_match = ch == dxe_sync_exception[0] ? 1 : 0;
            dxe_sync_exception_seen = dxe_exception_match == sizeof(dxe_sync_exception) - 1;
        }
    }
    return true;
}

static u64 read_guest_u64(u64 pa)
{
    void *ptr = DXE_PHYS_PTR(pa);
    dc_ivac_range((void *)ALIGN_DOWN((uintptr_t)ptr, 64), 64);
    sysop("dsb sy");
    u64 v = 0;
    memcpy(&v, ptr, sizeof(v));
    return v;
}

static const u8 *dxe_code_ptr(u64 va, size_t size)
{
    /* Each probe stays in one guest page even when Windows is using 4 KiB pages. */
    if (size > 0x1000 - (va & 0xfff))
        return NULL;
    u64 pa = (va >> 48) == 0xffff ? hv_translate_el(va, false, false, 1, NULL) :
                                  hv_translate(va, false, false, NULL);
    if (!hv_j715_mu_dxe_smoke_in_ram(pa, size))
        return NULL;
    return DXE_PHYS_PTR(pa);
}

static bool dxe_pe_matches(u64 base, u32 expected_size, u32 expected_stamp, u32 expected_entry)
{
    const u8 *dos = dxe_code_ptr(base, 0x1000);
    if (!dos || memcmp(dos, "MZ", 2) != 0)
        return false;
    u32 pe_offset, stamp, entry, image_size;
    memcpy(&pe_offset, dos + 0x3c, sizeof(pe_offset));
    if (pe_offset < 0x40 || pe_offset > 0x1000 - 84)
        return false;
    const u8 *pe = dos + pe_offset;
    if (memcmp(pe, "PE\0\0\x64\xaa", 6) != 0)
        return false;
    memcpy(&stamp, pe + 8, sizeof(stamp));
    memcpy(&entry, pe + 40, sizeof(entry));
    memcpy(&image_size, pe + 80, sizeof(image_size));
    return stamp == expected_stamp && entry == expected_entry && image_size == expected_size;
}

void hv_j715_mu_dxe_smoke_capture_bugcheck(void);

static void sample_kernel(u64 pc, u64 lr)
{
    static const u8 fingerprint[] = {
        0xe3, 0x03, 0x02, 0xaa, 0xe2, 0x03, 0x01, 0xaa,
        0x01, 0x00, 0x40, 0x79, 0x00, 0x04, 0x40, 0xf9,
        0x30, 0x00, 0x80, 0xd2, 0x40, 0x00, 0x3e, 0xd4,
    };
    const u8 *instruction = dxe_code_ptr(pc, sizeof(u32));
    if (!instruction)
        return;
    if (!dxe_kernel_sample.base) {
        u64 base = ALIGN_DOWN(pc, NT_KERNEL_ALIGNMENT);
        for (; pc - base < NT_KERNEL_SIZE; base -= NT_KERNEL_ALIGNMENT) {
            if (base > UINT64_MAX - NT_KERNEL_SIZE ||
                !dxe_pe_matches(base, NT_KERNEL_SIZE, NT_KERNEL_STAMP, NT_KERNEL_ENTRY))
                continue;
            const u8 *code = dxe_code_ptr(base + NT_KERNEL_CODE_RVA, sizeof(fingerprint));
            if (!code || memcmp(code, fingerprint, sizeof(fingerprint)) != 0)
                continue;
            dxe_kernel_sample.base = base;
            dxe_kernel_sample.first_pc = pc;
            break;
        }
    }
    if (!dxe_kernel_sample.base || pc - dxe_kernel_sample.base >= NT_KERNEL_SIZE)
        return;
    dxe_kernel_sample.pc = pc;
    dxe_kernel_sample.lr = lr;
    dxe_kernel_sample.vbar = mrs(VBAR_EL12);
    dxe_kernel_sample.elr = mrs(ELR_EL12);
    dxe_kernel_sample.esr = mrs(ESR_EL12);
    dxe_kernel_sample.far = mrs(FAR_EL12);
    dxe_kernel_sample.spsr = mrs(SPSR_EL12);
    memcpy(&dxe_kernel_sample.instruction, instruction, sizeof(u32));
    const u8 *fault = dxe_code_ptr(dxe_kernel_sample.elr, sizeof(u32));
    dxe_kernel_sample.fault_instruction_valid = fault && !(dxe_kernel_sample.elr & 3);
    if (dxe_kernel_sample.fault_instruction_valid)
        memcpy(&dxe_kernel_sample.fault_instruction, fault, sizeof(u32));
    hv_j715_mu_dxe_smoke_capture_bugcheck();
}

static void sample_winload_fault(u64 pc)
{
    if (dxe_winload_fault.seen || pc - dxe_winload_base != WINLOAD_SYNC_LOOP ||
        mrs(VBAR_EL12) != dxe_winload_base + WINLOAD_VECTOR_BASE)
        return;

    dxe_winload_fault.elr = mrs(ELR_EL12);
    dxe_winload_fault.esr = mrs(ESR_EL12);
    dxe_winload_fault.far = mrs(FAR_EL12);
    dxe_winload_fault.spsr = mrs(SPSR_EL12);
    const u8 *insn = dxe_code_ptr(dxe_winload_fault.elr, sizeof(u32));
    if (insn && !(dxe_winload_fault.elr & 3)) {
        memcpy(&dxe_winload_fault.opcode, insn, sizeof(u32));
        dxe_winload_fault.opcode_valid = true;
    }
    dxe_winload_fault.seen = true;
}

void hv_j715_mu_dxe_smoke_sample(u64 pc, u64 lr)
{
    static const u8 entry_code[] = {
        0xf3, 0x53, 0xbb, 0xa9, 0xf5, 0x5b, 0x01, 0xa9,
        0xf7, 0x63, 0x02, 0xa9, 0xf9, 0x6b, 0x03, 0xa9,
    };

    if (!dxe_active || !dxe_probe_winload || (pc & 3))
        return;
    dxe_last_guest_pc = pc;
    const volatile struct j715_dxe_record *record = DXE_PHYS_PTR(DXE_RECORD_PA);
    if ((pc >> 48) == 0xffff && record->ebs_signaled) {
        sample_kernel(pc, lr);
        return;
    }
    if (dxe_winload_pc) {
        sample_winload_fault(pc);
        return;
    }
    if (!record->boot_image_loads)
        return;
    u64 base = ALIGN_DOWN(pc, 0x1000);
    if (base == dxe_last_probe_page)
        return;
    if (!dxe_code_ptr(pc, sizeof(u32)))
        return;
    dxe_last_probe_page = base;
    /* Winload is a Windows boot application, so DxeCore never reports its entry. */
    for (u64 distance = pc - base; distance < WINLOAD_IMAGE_SIZE && distance <= pc;
         distance += 0x1000, base -= 0x1000) {
        if (distance < 0x1000 || distance >= WINLOAD_CODE_END ||
            base > UINT64_MAX - WINLOAD_ENTRY_RVA ||
            !dxe_pe_matches(base, WINLOAD_IMAGE_SIZE, WINLOAD_PE_TIMESTAMP, WINLOAD_ENTRY_RVA))
            continue;
        const u8 *code = dxe_code_ptr(base + WINLOAD_ENTRY_RVA, sizeof(entry_code));
        if (code && memcmp(code, entry_code, sizeof(entry_code)) == 0) {
            dxe_winload_base = base;
            dxe_winload_pc = pc;
            sample_winload_fault(pc);
            return;
        }
    }
}

bool hv_j715_mu_dxe_smoke_should_exit(void)
{
    if (!dxe_active)
        return false;
    if (dxe_winload_fault.seen)
        return true;
    /* PrePi powers itself off after 0x7f; stop anyway if that exit was lost. */
    if (dxe_checkpoint_pa && read_guest_u64(dxe_checkpoint_pa) == DXE_PREPI_REJECT)
        return true;
    if (DXE_NOW() - dxe_start > dxe_deadline_seconds() * DXE_FREQ()) {
        dxe_deadline_hit = true;
        return true;
    }
    return false;
}

#ifndef J715_MU_DXE_SMOKE_HOST_TEST
/*
 * Live status on the bottom of the panel, refreshed once a second from the EL2 host
 * tick while the guest runs.  Once Windows takes over the screen stays black and the
 * end-of-run report only appears if the guest can still be stopped; when it cannot,
 * the hardware watchdog resets the Mac and nothing is left.  These lines survive on
 * the panel until that reset, so a photo shows how far the boot got, whether the tick
 * was still alive (the seconds counter stops moving when it is not), and the last
 * EL2 breadcrumbs of every CPU.
 */
static u64 dxe_overlay_last_s = ~0ULL;

static const char *dxe_phase(void)
{
    const volatile struct j715_dxe_record *record = DXE_PHYS_PTR(DXE_RECORD_PA);
    if (dxe_kernel_sample.base)
        return "kernel";
    if (record->ebs_signaled)
        return "post-EBS";
    if (dxe_winload_pc)
        return "winload";
    if (record->boot_image_loads)
        return "bootmgr";
    return "mu";
}

static __attribute__((unused)) void dxe_overlay_breadcrumbs(void)
{
    char line[200];
    size_t n = snprintf(line, sizeof(line), "EL2 crumbs");
    for (int cpu = 0; cpu < 10 && n < sizeof(line) - 12; cpu++) {
        u64 crumbs = hv_wdt_breadcrumbs_read(cpu);
        n += snprintf(line + n, sizeof(line) - n, " %d:", cpu);
        for (int i = 7; i >= 0; i--) {
            char c = (char)(crumbs >> (i * 8));
            line[n++] = (c >= 0x21 && c <= 0x7e) ? c : '.';
        }
        line[n] = 0;
    }
    fb_overlay_text(0, line);
}

static bool find_pe_module(u64 pc, u64 *out_base, char *mod, size_t mod_sz)
{
    if (pc < DXE_GUEST_BASE || pc >= DXE_GUEST_BASE + dxe_guest_size)
        return false;
    u64 page = pc & ~0xfffULL;
    u64 limit = (page > DXE_GUEST_BASE + (16ULL << 20)) ? (page - (16ULL << 20)) : DXE_GUEST_BASE;
    for (u64 p = page; p >= limit; p -= 0x1000) {
        const u8 *b = DXE_PHYS_PTR(p);
        if (b[0] != 'M' || b[1] != 'Z')
            continue;
        u32 lfanew = 0;
        memcpy(&lfanew, b + 0x3c, 4);
        if (lfanew < 0x40 || lfanew > 0x400)
            continue;
        if (memcmp(b + lfanew, "PE\0\0", 4) != 0)
            continue;
        u32 img_size = 0;
        memcpy(&img_size, b + lfanew + 0x50, 4);
        if (img_size < 0x1000 || pc - p >= img_size)
            continue;
        *out_base = p;
        snprintf(mod, mod_sz, "PE@0x%lx", p);
        /* Try CodeView RSDS PDB filename from Debug Directory (dir 6). */
        u16 opt_magic = 0;
        memcpy(&opt_magic, b + lfanew + 24, 2);
        if (opt_magic == 0x20b) {
            u32 dbg_rva = 0, dbg_sz = 0;
            memcpy(&dbg_rva, b + lfanew + 24 + 112 + 6 * 8, 4);
            memcpy(&dbg_sz, b + lfanew + 24 + 112 + 6 * 8 + 4, 4);
            if (dbg_rva && dbg_sz >= 28 && dbg_rva + 28 <= img_size &&
                p + dbg_rva + 28 <= DXE_GUEST_BASE + dxe_guest_size) {
                u32 cv_rva = 0;
                memcpy(&cv_rva, b + dbg_rva + 20, 4);
                if (cv_rva && cv_rva + 32 < img_size &&
                    p + cv_rva + 32 < DXE_GUEST_BASE + dxe_guest_size &&
                    memcmp(b + cv_rva, "RSDS", 4) == 0) {
                    const char *pdb = (const char *)(b + cv_rva + 24);
                    const char *base_name = pdb;
                    for (size_t i = 0; i < 128 && pdb[i]; i++) {
                        if (pdb[i] == '\\' || pdb[i] == '/')
                            base_name = pdb + i + 1;
                    }
                    snprintf(mod, mod_sz, "%.24s", base_name);
                }
            }
        }
        return true;
    }
    return false;
}

void hv_j715_mu_dxe_smoke_overlay(u64 cpu_mask, int exit_reason)
{
    if (!dxe_active)
        return;
    u64 s = (DXE_NOW() - dxe_start) / DXE_FREQ();
    if (s == dxe_overlay_last_s)
        return;
    dxe_overlay_last_s = s;

    u64 emulated = 0, forwarded = 0;
    hv_j715_kernel_pmu_counts(&emulated, &forwarded);
    u64 pc = dxe_last_guest_pc, base = dxe_kernel_sample.base;
    char where[64];
    u64 pe_base = 0;
    char pe_mod[32];
    if (base && pc - base < NT_KERNEL_SIZE)
        snprintf(where, sizeof(where), "nt+0x%lx", pc - base);
    else if (find_pe_module(pc, &pe_base, pe_mod, sizeof(pe_mod)))
        snprintf(where, sizeof(where), "%s+0x%lx", pe_mod, pc - pe_base);
    else
        snprintf(where, sizeof(where), "pc=0x%lx", pc);

    struct hv_ahci_diag_info ahci;
    hv_ahci_diag(&ahci);
    const volatile struct j715_dxe_record *rec = DXE_PHYS_PTR(DXE_RECORD_PA);
#ifndef J715_MU_DXE_SMOKE_HOST_TEST
    if (dxe_win11_nvme_attached && rec->magic == DXE_RECORD_MAGIC && rec->ebs_signaled && s > 25) {
        extern bool hv_fb_reserve_overlay;
        __atomic_store_n(&hv_fb_reserve_overlay, false, __ATOMIC_RELAXED);
        return;
    }
#endif
    u32 insn = 0;
    const u8 *ip = dxe_code_ptr(pc, sizeof(u32));
    if (ip && !(pc & 3))
        memcpy(&insn, ip, sizeof(u32));

    char line3[200];
    snprintf(line3, sizeof(line3),
             "AURA LIVE t=%lus/%us %s %s kpmu=%lu kexc=%lu cpus=0x%lx exit=%d", s,
             dxe_deadline_seconds(), dxe_phase(), where, emulated, forwarded, cpu_mask,
             exit_reason);
    fb_overlay_text(3, line3);

    char line2[200];
    snprintf(line2, sizeof(line2),
             "AHCI n=%lu ata=0x%02x lba=0x%lx cnt=%u ci=0x%x tfd=0x%x pxis=0x%x err=%lu/%lu bad=%d halt=%d",
             (unsigned long)ahci.commands, (unsigned)ahci.last_ata, (unsigned long)ahci.last_lba,
             (unsigned)ahci.last_count, ahci.ci, ahci.tfd, ahci.pxis, (unsigned long)ahci.errors,
             (unsigned long)ahci.fatal, (int)ahci.last_span_bad, (int)ahci.halted);
    fb_overlay_text(2, line2);

    char line1[200];
    snprintf(line1, sizeof(line1),
             "CPU6 ebs=%u insn=0x%08x vbar=0x%lx elr1=0x%lx esr1=0x%lx far1=0x%lx",
             rec->magic == DXE_RECORD_MAGIC ? rec->ebs_signaled : 0, insn,
             (unsigned long)mrs(VBAR_EL12), (unsigned long)mrs(ELR_EL12),
             (unsigned long)mrs(ESR_EL12), (unsigned long)mrs(FAR_EL12));
    fb_overlay_text(1, line1);

    {
        extern u64 hv_j715_mtp_irq_count;
        extern bool hv_vgic3_spi_enabled(u32 intid);
        struct hv_windows_mtp_diag_info mtp_info;
        hv_windows_mtp_diag(&mtp_info);
        char mline[200];
        snprintf(mline, sizeof(mline),
                 "MTP rdy=%d rx=%u mask=0x%x s991=%d i1093=%lu | W11: %s",
                 (int)mtp_info.ready, mtp_info.rx_count, mtp_info.irq_mask,
                 (int)hv_vgic3_spi_enabled(991),
                 (unsigned long)__atomic_load_n(&hv_j715_mtp_irq_count, __ATOMIC_RELAXED),
                 dxe_win11_diag);
        fb_overlay_text(0, mline);
    }
}

void hv_j715_mu_dxe_smoke_overlay_step(const char *step, int cpu)
{
    if (!dxe_active)
        return;
    char line[120];
    u64 s = (DXE_NOW() - dxe_start) / DXE_FREQ();
    if (cpu >= 0)
        snprintf(line, sizeof(line), "AURA STOP t=%lus: %s %d", s, step, cpu);
    else
        snprintf(line, sizeof(line), "AURA STOP t=%lus: %s", s, step);
    fb_overlay_text(2, line);
    dxe_overlay_breadcrumbs();
}

void hv_j715_mu_dxe_smoke_record_proxy_trap(const struct exc_info *ctx, u32 reason, u32 type)
{
    if (!dxe_active || dxe_proxy_trap.seen)
        return;
    dxe_proxy_trap.reason = reason;
    dxe_proxy_trap.type = type;
    dxe_proxy_trap.cpu = smp_id();
    dxe_proxy_trap.elr = ctx->elr;
    dxe_proxy_trap.elr_phys = ctx->elr_phys;
    dxe_proxy_trap.esr = ctx->esr;
    dxe_proxy_trap.far = ctx->far;
    dxe_proxy_trap.far_phys = ctx->far_phys;
    u64 hpfar = mrs(HPFAR_EL2);
    dxe_proxy_trap.ipa = (((hpfar >> 4) & GENMASK(43, 0)) << 12) | (ctx->far & 0xfff);
    dxe_proxy_trap.afsr1 = ctx->afsr1;
    dxe_proxy_trap.spsr = ctx->spsr;
    for (int i = 0; i < 4; i++)
        dxe_proxy_trap.x[i] = ctx->regs[i];
    dxe_proxy_trap.el1_vbar = mrs(VBAR_EL12);
    dxe_proxy_trap.el1_esr = mrs(ESR_EL12);
    dxe_proxy_trap.el1_elr = mrs(ELR_EL12);
    dxe_proxy_trap.el1_far = mrs(FAR_EL12);
    const u8 *code = !(ctx->elr & 3) ? dxe_code_ptr(ctx->elr, sizeof(u32)) : NULL;
    dxe_proxy_trap.insn_valid = code != NULL;
    if (code)
        memcpy(&dxe_proxy_trap.insn, code, sizeof(u32));
    dxe_proxy_trap.l2c_valid = cpu_features->apple_sysregs_unlocked;
    if (dxe_proxy_trap.l2c_valid) {
        dxe_proxy_trap.l2c_sts = mrs(SYS_IMP_APL_L2C_ERR_STS);
        dxe_proxy_trap.l2c_adr = mrs(SYS_IMP_APL_L2C_ERR_ADR);
        dxe_proxy_trap.l2c_inf = mrs(SYS_IMP_APL_L2C_ERR_INF);
    }
    dxe_proxy_trap.seen = true;
    hv_j715_mu_dxe_smoke_overlay_step("unhandled EL2 proxy trap on CPU", dxe_proxy_trap.cpu);
}
#endif

void hv_j715_mu_dxe_smoke_capture_bugcheck(void)
{
    if (!dxe_active || !dxe_kernel_sample.base)
        return;
    const u8 *p = dxe_code_ptr(dxe_kernel_sample.base + NT_KERNEL_BUGCHECK_RVA, sizeof(dxe_bugcheck.data));
    if (!p)
        return;
    u64 data[5];
    memcpy(data, p, sizeof(data));
    if (!data[0])
        return;
    memcpy(dxe_bugcheck.data, data, sizeof(data));
    dxe_bugcheck.proc[0] = 0;
    dxe_bugcheck.has_eproc = false;
    dxe_bugcheck.pid = 0;
    dxe_bugcheck.exit_status = 0;
    if ((data[0] == 0xef || data[0] == 0xc000021a) && (data[1] >> 48) == 0xffff) {
        u64 va = data[0] == 0xef ? data[1] + NT_EPROCESS_IMAGE_NAME_OFF : data[1];
        const u8 *s = dxe_code_ptr(va, 16);
        if (s) {
            size_t n = 0;
            for (; n < 15 && s[n] >= 0x20 && s[n] <= 0x7e; n++)
                dxe_bugcheck.proc[n] = (char)s[n];
            dxe_bugcheck.proc[n] = 0;
        }
        if (data[0] == 0xef) {
            const u8 *pidp = dxe_code_ptr(data[1] + NT_EPROCESS_PID_OFF, 8);
            const u8 *extp = dxe_code_ptr(data[1] + NT_EPROCESS_EXIT_STAT_OFF, 4);
            if (pidp)
                memcpy(&dxe_bugcheck.pid, pidp, 8);
            if (extp)
                memcpy(&dxe_bugcheck.exit_status, extp, 4);
            dxe_bugcheck.has_eproc = pidp != NULL || extp != NULL;
        }
    }
    dxe_bugcheck.valid = true;
}

void hv_j715_mu_dxe_smoke_capture_reset_stack(u64 fp, u64 lr)
{
    if (!dxe_active || dxe_bugcheck.stack_len)
        return;
    hv_j715_mu_dxe_smoke_capture_bugcheck();
    if (lr)
        dxe_bugcheck.stack[dxe_bugcheck.stack_len++] = lr;
    for (u32 i = 0; i < 7 && dxe_bugcheck.stack_len < 8 && (fp >> 48) == 0xffff && !(fp & 7); i++) {
        const u8 *frame = dxe_code_ptr(fp, 16);
        if (!frame)
            break;
        u64 next_fp = 0, next_lr = 0;
        memcpy(&next_fp, frame, 8);
        memcpy(&next_lr, frame + 8, 8);
        if (next_lr)
            dxe_bugcheck.stack[dxe_bugcheck.stack_len++] = next_lr;
        if (next_fp <= fp)
            break;
        fp = next_fp;
    }
}

static void print_uart_tail(void)
{
    u32 len = dxe_uart_total < DXE_UART_TAIL ? dxe_uart_total : DXE_UART_TAIL;
    u32 start = dxe_uart_total - len;
    printf("--- MU SERIAL TAIL (%u of %u bytes) ---\n", len, dxe_uart_total);
    for (u32 i = 0; i < len; i++) {
        char c = dxe_uart_ring[(start + i) % DXE_UART_RING];
        if (c == '\n' || (c >= 0x20 && c <= 0x7e))
            printf("%c", c);
    }
    printf("\n--- END OF MU SERIAL TAIL ---\n");
}

static void print_alloc_call(const struct j715_allocate_pages_call *call,
                             const struct j715_allocate_pages_trace *trace,
                             const struct j715_dxe_record *wbm)
{
    const char *image = "pc=";
    u64 pc = call->caller;
    if (pc >= wbm->boot_image_base && pc - wbm->boot_image_base < wbm->boot_image_size) {
        image = "WBM+";
        pc -= wbm->boot_image_base;
    } else if (pc >= trace->dxe_base && pc - trace->dxe_base < trace->dxe_size) {
        image = "DxeCore+";
        pc -= trace->dxe_base;
    }

    printf("  %s0x%lx type=%u mem=%u pages=%lu\n", image, pc, call->type, call->memory_type,
           call->pages);
    printf("    in=0x%lx out=0x%lx status=0x%lx\n", call->requested, call->allocated,
           call->status);
}

static void print_alloc_trace(const struct j715_dxe_record *wbm)
{
    const struct j715_allocate_pages_trace *trace = DXE_PHYS_PTR(DXE_ALLOC_TRACE_PA);
    dc_ivac_range((void *)trace, ALIGN_UP(sizeof(*trace), 64));
    sysop("dsb sy");
    if (trace->magic != DXE_ALLOC_TRACE_MAGIC)
        return;

    printf("\nJ715 ALLOCATE PAGES: calls=%u exact-failures=%u\n", trace->calls,
           trace->exact_failures);
    u32 recent = trace->calls < DXE_ALLOC_TRACE_COUNT ? trace->calls : DXE_ALLOC_TRACE_COUNT;
    if (recent)
        printf("Recent completions:\n");
    for (u32 i = trace->calls - recent; i < trace->calls; i++)
        print_alloc_call(&trace->recent[i % DXE_ALLOC_TRACE_COUNT], trace, wbm);
    u32 failures = trace->exact_failures < DXE_ALLOC_TRACE_COUNT ?
                       trace->exact_failures : DXE_ALLOC_TRACE_COUNT;
    if (failures)
        printf("First AllocateAddress failures:\n");
    for (u32 i = 0; i < failures; i++)
        print_alloc_call(&trace->failed_exact[i], trace, wbm);
}

static void dxe_finish_wbm(const char *result, bool show_log, const struct j715_dxe_record *wbm)
    __attribute__((noreturn));
static void dxe_finish_wbm(const char *result, bool show_log, const struct j715_dxe_record *wbm)
{
    unsigned result_ms = dxe_probe_winload ? WINPE_RESULT_MS : DXE_RESULT_MS;
    /* Restart the hardware countdown so the report gets its full display time. */
    wdt_arm_seconds(result_ms / 1000 + 15);
    fb_set_active(true);
    if (show_log)
        print_uart_tail();
    if (wbm) {
#ifndef J715_MU_DXE_SMOKE_HOST_TEST
        hv_j715_wbm_print_pmu();
#endif
        print_alloc_trace(wbm);
    }
    if (dxe_probe_winload) {
        printf("J715 Winload probe: last PC=0x%lx, winload PC=0x%lx, image=0x%lx\n",
               dxe_last_guest_pc, dxe_winload_pc, dxe_winload_base);
        if (wbm)
            printf("J715 Winload progress: loader=%u ExitBootServices event=%u\n",
                   dxe_winload_pc != 0, wbm->ebs_signaled);
    }
    if (dxe_winload_fault.seen) {
        printf("J715 Winload fault: ELR_EL1=0x%lx ESR_EL1=0x%lx FAR_EL1=0x%lx\n",
               dxe_winload_fault.elr, dxe_winload_fault.esr, dxe_winload_fault.far);
        printf("J715 Winload fault: SPSR_EL1=0x%lx opcode=0x%08x valid=%d\n",
               dxe_winload_fault.spsr, dxe_winload_fault.opcode, dxe_winload_fault.opcode_valid);
    }
    if (dxe_kernel_sample.base) {
        printf("J715 Kernel: first RVA=0x%lx last RVA=0x%lx base=0x%lx\n",
               dxe_kernel_sample.first_pc - dxe_kernel_sample.base,
               dxe_kernel_sample.pc - dxe_kernel_sample.base, dxe_kernel_sample.base);
        printf("J715 Kernel: lr=0x%lx instruction=0x%08x VBAR_EL1=0x%lx\n",
               dxe_kernel_sample.lr, dxe_kernel_sample.instruction, dxe_kernel_sample.vbar);
        printf("J715 Kernel EL1: ELR=0x%lx ESR=0x%lx FAR=0x%lx\n",
               dxe_kernel_sample.elr, dxe_kernel_sample.esr, dxe_kernel_sample.far);
        printf("J715 Kernel EL1: SPSR=0x%lx ELR instruction=0x%08x valid=%d\n",
               dxe_kernel_sample.spsr, dxe_kernel_sample.fault_instruction,
               dxe_kernel_sample.fault_instruction_valid);
    }
    if (dxe_bugcheck.valid) {
        printf("J715 Kernel BugCheck: code=0x%lx p1=0x%lx p2=0x%lx%s%s\n", dxe_bugcheck.data[0],
               dxe_bugcheck.data[1], dxe_bugcheck.data[2],
               dxe_bugcheck.proc[0] ? " proc=" : "", dxe_bugcheck.proc);
        if (dxe_bugcheck.has_eproc)
            printf("J715 BugCheck EPROCESS: pid=%lu exit_status=0x%08x\n", dxe_bugcheck.pid,
                   dxe_bugcheck.exit_status);
        printf("J715 Kernel BugCheck: p3=0x%lx p4=0x%lx (nt base=0x%lx)\n", dxe_bugcheck.data[3],
               dxe_bugcheck.data[4], dxe_kernel_sample.base);
        if (dxe_bugcheck.stack_len) {
            printf("J715 BugCheck stack:");
            for (u32 i = 0; i < dxe_bugcheck.stack_len; i++) {
                u64 addr = dxe_bugcheck.stack[i];
                if (dxe_kernel_sample.base && addr >= dxe_kernel_sample.base &&
                    addr - dxe_kernel_sample.base < NT_KERNEL_SIZE)
                    printf(" nt+0x%lx", addr - dxe_kernel_sample.base);
                else
                    printf(" 0x%lx", addr);
            }
            printf("\n");
        }
    }
#ifndef J715_MU_DXE_SMOKE_HOST_TEST
    if (dxe_probe_winload)
        hv_j715_print_percpu_telemetry();
#endif
    if (dxe_proxy_trap.seen) {
        printf("J715 Proxy trap: reason=%u type=%u cpu=%d EC=0x%lx ESR=0x%lx\n",
               dxe_proxy_trap.reason, dxe_proxy_trap.type, dxe_proxy_trap.cpu,
               (dxe_proxy_trap.esr >> 26) & 0x3f, dxe_proxy_trap.esr);
        printf("J715 Proxy trap: ELR=0x%lx pa=0x%lx insn=0x%08x valid=%d SPSR=0x%lx\n",
               dxe_proxy_trap.elr, dxe_proxy_trap.elr_phys, dxe_proxy_trap.insn,
               dxe_proxy_trap.insn_valid, dxe_proxy_trap.spsr);
        printf("J715 Proxy trap: FAR=0x%lx pa=0x%lx IPA=0x%lx AFSR1=0x%lx\n",
               dxe_proxy_trap.far, dxe_proxy_trap.far_phys, dxe_proxy_trap.ipa,
               dxe_proxy_trap.afsr1);
        printf("J715 Proxy trap: x0=0x%lx x1=0x%lx x2=0x%lx x3=0x%lx\n", dxe_proxy_trap.x[0],
               dxe_proxy_trap.x[1], dxe_proxy_trap.x[2], dxe_proxy_trap.x[3]);
        printf("J715 Proxy trap EL1: VBAR=0x%lx ELR=0x%lx ESR=0x%lx FAR=0x%lx\n",
               dxe_proxy_trap.el1_vbar, dxe_proxy_trap.el1_elr, dxe_proxy_trap.el1_esr,
               dxe_proxy_trap.el1_far);
        if (dxe_proxy_trap.l2c_valid)
            printf("J715 Proxy trap L2C: STS=0x%lx ADR=0x%lx INF=0x%lx\n",
                   dxe_proxy_trap.l2c_sts, dxe_proxy_trap.l2c_adr, dxe_proxy_trap.l2c_inf);
    }
    printf("\nJ715 MU DXE SMOKE: %s\nRebooting in %u seconds.\n", result, result_ms / 1000);
    iodev_console_flush();
    mdelay(result_ms);
    flush_and_reboot();
}

static void dxe_finish(const char *result, bool show_log) __attribute__((noreturn));
static void dxe_finish(const char *result, bool show_log)
{
    dxe_finish_wbm(result, show_log, NULL);
}

void hv_j715_mu_dxe_smoke_run(void)
{
    char msg[160];
    dxe_probe_winload = false;

    if (chip_id != T8132 || board_id != 0x2e || !adt_is_compatible(adt, 0, "J715AP"))
        dxe_finish("REFUSED (wrong board)", false);
    if (!fb.hwptr || !fb.width || !fb.height)
        dxe_finish("REFUSED (panel unavailable)", false);
    if (wdt_arm_seconds(DXE_WATCHDOG_SECONDS))
        dxe_finish("REFUSED (watchdog unavailable)", false);

    fb_set_active(true);
    printf("\nJ715 MU DXE SMOKE: RUNNING (40/60-second deadline, 90-second hardware reset)\n");

    u64 ram_start = cur_boot_args.phys_base;
    u64 ram_size = cur_boot_args.mem_size;
    u32 adt_size = cur_boot_args.devtree_size;
    if (ram_start < DXE_DRAM_BASE || ram_start > DXE_GUEST_BASE || !ram_size ||
        ram_start > UINT64_MAX - ram_size ||
        ram_start + ram_size < DXE_GUEST_BASE + DXE_GUEST_SIZE || cur_boot_args.revision < 1 ||
        cur_boot_args.revision > 3 || cur_boot_args.version < 1 || cur_boot_args.version > 3 ||
        !adt || !adt_size || adt_size > DXE_ADT_MAX)
        dxe_finish("FAIL (invalid host handoff)", false);

    u64 payload_pa = DXE_PAYLOAD_PA();
    u64 kdata_top = cur_boot_args.top_of_kernel_data;
    struct j715_dxe_payload_hdr hdr;
    if (payload_pa > UINT64_MAX - sizeof(hdr) || payload_pa + sizeof(hdr) > kdata_top)
        dxe_finish("FAIL (invalid embedded firmware)", false);

    const u8 *payload_ptr = DXE_PHYS_PTR(payload_pa);
    memcpy(&hdr, payload_ptr, sizeof(hdr));
    bool winpe = hdr.magic == DXE_WINPE_MAGIC;
    if ((!winpe && hdr.magic != DXE_PAYLOAD_MAGIC) || hdr.raw_size < 0x8000 ||
        hdr.raw_size > DXE_FD_RESERVATION || !hdr.gz_size ||
        hdr.gz_size > kdata_top - (payload_pa + sizeof(hdr)) || hdr.checkpoint_offset < 8 ||
        hdr.checkpoint_offset > hdr.raw_size - sizeof(u64) || (hdr.checkpoint_offset & 7))
        dxe_finish("FAIL (invalid embedded firmware)", false);

    dxe_guest_size = winpe ? DXE_WINPE_GUEST_SIZE : DXE_GUEST_SIZE;
    if (winpe && ram_start + ram_size < DXE_GUEST_BASE + dxe_guest_size)
        dxe_guest_size = DXE_WINPE_GUEST_FALLBACK;
    u64 fd_pa = winpe ? DXE_WINPE_FD_PA : DXE_GUEST_BASE;
    u64 src_ba = winpe ? DXE_WINPE_SRC_BA : DXE_SRC_BA;
    u64 src_adt = src_ba + DXE_PAGE;
    const u8 *ramdisk = payload_ptr + sizeof(hdr) + hdr.gz_size;
    u64 disk_size = 0;
    bool nvme_winpe = false;
    if (winpe) {
        u64 available = kdata_top - (payload_pa + sizeof(hdr) + hdr.gz_size);
        disk_size = appended_disk_size(ramdisk, available);
#ifndef J715_MU_DXE_SMOKE_HOST_TEST
        /* Stage-1 Mach-O has no appended NTASIRDK (iBoot places ADT/alignment before kdata_top). */
        if (!disk_size && (available < 8 || memcmp(ramdisk, "NTASIRDK", 8) != 0))
            nvme_winpe = true;
#endif
        if ((!disk_size && !nvme_winpe) || ram_start + ram_size < DXE_GUEST_BASE + dxe_guest_size)
            dxe_finish("FAIL (invalid WinPE RAM disk or guest window)", false);
    }

    u64 hv_flags = 0;
    bool fb_shadow = false;
#ifndef J715_MU_DXE_SMOKE_HOST_TEST
#ifdef AURA_J715_MTP
    if (winpe)
        hv_flags |= HV_WINDOWS_MTP;
#endif
    if (winpe && (cur_boot_args.video.depth & 0xff) == 30) {
        hv_flags |= HV_WINDOWS_FB_SHADOW;
        fb_shadow = true;
    }
    if (winpe)
        wdt_arm_seconds(DXE_WINPE_DEADLINE_SECONDS + 35);
#endif
    u64 high = heapblock_high_water();
    u64 limit = heapblock_limit();
    u64 fb_base = 0, fb_size = 0;
    if (cur_boot_args.video.base && cur_boot_args.video.stride && cur_boot_args.video.height &&
        cur_boot_args.video.stride <= (1ULL << 20) && cur_boot_args.video.height <= (1ULL << 20)) {
        u64 raw_fb = cur_boot_args.video.base;
        u64 raw_bytes = cur_boot_args.video.stride * cur_boot_args.video.height;
        fb_base = ALIGN_DOWN(raw_fb, DXE_PAGE);
        fb_size = ALIGN_UP((raw_fb - fb_base) + raw_bytes, DXE_PAGE);
    }
    if (!fb_size)
        dxe_finish("REFUSED (panel unavailable)", false);

    u64 hit_base, hit_size;
    if (window_is_reserved(DXE_GUEST_BASE, dxe_guest_size, fb_base, fb_size, &hit_base,
                           &hit_size)) {
        if (winpe && dxe_guest_size > DXE_WINPE_GUEST_FALLBACK &&
            !window_is_reserved(DXE_GUEST_BASE, DXE_WINPE_GUEST_FALLBACK, fb_base, fb_size,
                                &hit_base, &hit_size)) {
            dxe_guest_size = DXE_WINPE_GUEST_FALLBACK;
        } else {
            snprintf(msg, sizeof(msg), "FAIL (guest RAM overlaps reserved [0x%lx, +0x%lx))",
                     hit_base, hit_size);
            dxe_finish(msg, false);
        }
    }

    u64 heap_end = DXE_GUEST_BASE;
#ifndef J715_MU_DXE_SMOKE_HOST_TEST
    if (hv_flags & HV_WINDOWS_MTP) {
        if (window_is_reserved(HV_MTP_J715_STAGE_PA, HV_MTP_RESERVE_SIZE, fb_base, fb_size,
                               &hit_base, &hit_size))
            dxe_finish("FAIL (MTP staging overlaps reserved memory)", false);
        heap_end = HV_MTP_J715_STAGE_PA;
    }
#endif
    if (high > heap_end - DXE_PT_SLACK || (limit && limit < high + DXE_PT_SLACK))
        dxe_finish("FAIL (no room for guest)", false);
    /* Keep Aura's heap below both the MTP pool and guest RAM, including during hv_init. */
    if (!limit || limit > heap_end)
        heapblock_set_limit((void *)(uintptr_t)heap_end);
    if (hv_windows_configure(hv_flags) < 0 || hv_init() < 0)
        dxe_finish("FAIL (hypervisor initialization)", false);

    u8 *fd_ptr = DXE_PHYS_PTR(fd_pa);
    u8 *dest_ptr = DXE_PHYS_PTR(DXE_DEST_BA);
    memset(fd_ptr, 0, DXE_FD_RESERVATION);
    memset(DXE_PHYS_PTR(src_ba), 0, DXE_PAGE + DXE_ADT_MAX);
    memset(dest_ptr, 0, DXE_DEST_BYTES);

    unsigned int dest_len = (unsigned int)DXE_FD_RESERVATION;
    unsigned int src_len = hdr.gz_size;
    int uz = tinf_gzip_uncompress(fd_ptr, &dest_len, payload_ptr + sizeof(hdr), &src_len);
    if (uz != TINF_OK || dest_len != hdr.raw_size)
        dxe_finish("FAIL (firmware decompression)", false);

    u8 digest[32];
    aura_sha256(fd_ptr, hdr.raw_size, digest);
    if (memcmp(digest, hdr.raw_sha256, sizeof(digest)) != 0)
        dxe_finish("FAIL (firmware checksum)", false);

    u64 fd_hdr_size = 0;
    u64 initial_ckpt = 0;
    memcpy(&fd_hdr_size, fd_ptr + 0x10, sizeof(fd_hdr_size));
    memcpy(&initial_ckpt, fd_ptr + hdr.checkpoint_offset, sizeof(initial_ckpt));
    if (memcmp(fd_ptr + 0x38, "ARM\x64", 4) != 0 || fd_hdr_size != DXE_FD_RESERVATION ||
        memcmp(fd_ptr + hdr.checkpoint_offset - 8, "AURORAMU", 8) != 0 || initial_ckpt != 0)
        dxe_finish("FAIL (invalid firmware header)", false);

#ifndef J715_MU_DXE_SMOKE_HOST_TEST
    struct hv_ahci_nvme_req win11_req;
    bool win11_found = false;
    dxe_win11_nvme_attached = false;
#endif
    if (disk_size) {
        u8 *disk_ptr = DXE_PHYS_PTR(fd_pa + DXE_FD_RESERVATION);
        memcpy(disk_ptr, ramdisk, disk_size);
        dc_civac_range(disk_ptr, disk_size);
        printf("J715 WinPE: staged NTASIRDK at 0x%lx (0x%lx bytes)\n",
               (u64)(fd_pa + DXE_FD_RESERVATION), disk_size);
    } else if (nvme_winpe) {
#ifndef J715_MU_DXE_SMOKE_HOST_TEST
        j715_adopt_chained_sart(ramdisk, (const u8 *)(uintptr_t)kdata_top);
        u8 *disk_ptr = DXE_PHYS_PTR(fd_pa + DXE_FD_RESERVATION);
        u64 max_rdk = (DXE_GUEST_BASE + dxe_guest_size) - (fd_pa + DXE_FD_RESERVATION);
        if (!load_winpe_from_nvme(disk_ptr, max_rdk, &disk_size, &win11_req, &win11_found))
            dxe_finish("FAIL (NVMe J715WINPE load)", false);
        printf("J715 WinPE: staged NVMe NTASIRDK at 0x%lx (0x%lx bytes)\n",
               (u64)(fd_pa + DXE_FD_RESERVATION), disk_size);
#endif
    }

    struct boot_args *guest_ba = DXE_PHYS_PTR(src_ba);
    memcpy(DXE_PHYS_PTR(src_adt), adt, adt_size);
#ifndef J715_MU_DXE_SMOKE_HOST_TEST
    if (winpe) {
        const u32 mtp_disabled = (hv_flags & HV_WINDOWS_MTP) ? 0 : 1;
        size_t guest_adt_size = adt_size;
        if (!hv_windows_adt_set_or_insert(DXE_PHYS_PTR(src_adt), &guest_adt_size, DXE_ADT_MAX,
                                          "/chosen", "aura,windows-mtp-disabled", &mtp_disabled,
                                          sizeof(mtp_disabled)))
            dxe_finish("FAIL (publishing MTP handoff)", false);
        adt_size = guest_adt_size;
    }
#endif
    *guest_ba = cur_boot_args;
    guest_ba->phys_base = DXE_GUEST_BASE;
    guest_ba->mem_size = dxe_guest_size;
    if (cur_boot_args.virt_base > UINT64_MAX - (DXE_GUEST_BASE - ram_start))
        dxe_finish("FAIL (invalid host handoff)", false);
    guest_ba->virt_base = cur_boot_args.virt_base + (DXE_GUEST_BASE - ram_start);
    guest_ba->devtree = (void *)(uintptr_t)(guest_ba->virt_base + (src_adt - DXE_GUEST_BASE));
    guest_ba->devtree_size = adt_size;
    guest_ba->top_of_kernel_data = src_adt + ALIGN_UP(adt_size, DXE_PAGE);

    dc_civac_range(fd_ptr, DXE_FD_RESERVATION);
    dc_civac_range(guest_ba, DXE_PAGE + ALIGN_UP(adt_size, DXE_PAGE));
    dc_civac_range(dest_ptr, DXE_DEST_BYTES);
    sysop("dsb sy");
    ic_ialluis();
    sysop("dsb ish");
    sysop("isb");

    /* Same Stage-2 shape as every standalone Mu boot, restricted to one RAM window. */
    if (hv_map_hw(DXE_MMIO_BASE, DXE_MMIO_BASE, ram_start - DXE_MMIO_BASE) < 0 ||
        hv_map_hw(DXE_GUEST_BASE, DXE_GUEST_BASE, dxe_guest_size) < 0 ||
        (!fb_shadow && hv_map_hw(fb_base, fb_base, fb_size) < 0))
        dxe_finish("FAIL (guest mapping)", false);

#ifndef J715_MU_DXE_SMOKE_HOST_TEST
    if (winpe) {
        bool attached_nvme = false;
        if (win11_found) {
            if (hv_ahci_attach_j715_nvme(DXE_GUEST_BASE, dxe_guest_size, &win11_req) == 0) {
                attached_nvme = true;
                dxe_win11_nvme_attached = true;
                dxe_win11_diag = "NVME_OK";
                /* Publish 24-byte CarrierAhciHandshake (boot=0 -> AHCI Windows 11 first). */
                struct __attribute__((packed)) {
                    u64 abar;
                    u64 abar_size;
                    u32 gsiv;
                    u32 boot;
                } ahci_prop = {
                    .abar = HV_AHCI_ABAR,
                    .abar_size = HV_AHCI_ABAR_SIZE,
                    .gsiv = HV_AHCI_INTID,
                    .boot = 0,
                };
                size_t guest_adt_size = adt_size;
                if (hv_windows_adt_set_or_insert(DXE_PHYS_PTR(src_adt), &guest_adt_size,
                                                 DXE_ADT_MAX, "/chosen", "aura,windows-ahci-v1",
                                                 &ahci_prop, sizeof(ahci_prop))) {
                    adt_size = guest_adt_size;
                    guest_ba->devtree_size = adt_size;
                    guest_ba->top_of_kernel_data = src_adt + ALIGN_UP(adt_size, DXE_PAGE);
                    dc_civac_range(guest_ba, DXE_PAGE + ALIGN_UP(adt_size, DXE_PAGE));
                    sysop("dsb sy");
                }
            } else {
                extern const char *hv_ahci_nvme_last_error;
                dxe_win11_diag = hv_ahci_nvme_last_error;
                printf("J715 AHCI NVMe: attach failed (falling back to RAM disk + WinPE)\n");
                nvme_shutdown();
            }
        } else {
            dxe_win11_diag = "NOT_FOUND";
        }
        if (!attached_nvme) {
            u64 ahci_pa = DXE_GUEST_BASE + dxe_guest_size;
            u64 ahci_size = 256ULL << 20;
            u64 ahci_hit_base = 0, ahci_hit_size = 0;
            if (ram_start + ram_size >= ahci_pa + ahci_size &&
                !window_is_reserved(ahci_pa, ahci_size, fb_base, fb_size, &ahci_hit_base,
                                    &ahci_hit_size)) {
                memset(DXE_PHYS_PTR(ahci_pa), 0, ahci_size);
                dc_civac_range(DXE_PHYS_PTR(ahci_pa), ahci_size);
                if (hv_ahci_attach_j715_ram(DXE_GUEST_BASE, dxe_guest_size, ahci_pa, ahci_size) < 0)
                    printf("J715 AHCI: attach failed (continuing without AHCI)\n");
            }
        }
        /* Wake USB-C PD controllers (hpm0/hpm1 over SPMI) so 5V VBUS turns on. */
        spmi_dev_t *spmi = spmi_init("/arm-io/nub-spmi-a0");
        if (spmi) {
            static const char *const hpms[] = {"/arm-io/nub-spmi-a0/hpm0",
                                               "/arm-io/nub-spmi-a0/hpm1"};
            for (size_t i = 0; i < ARRAY_SIZE(hpms); i++) {
                tps6598x_dev_t *tps = tps6598x_init_spmi(hpms[i], spmi);
                if (tps) {
                    int pr = tps6598x_powerup(tps);
                    printf("J715 USB: %s powerup=%d\n", hpms[i], pr);
                    free(tps);
                }
            }
            spmi_shutdown(spmi);
        }
        /* Power up usb-drd1 (left-rear USB-C) and set dart-usb1 to 1:1 bypass for USBXHCI.SYS. */
        pmgr_adt_power_enable("/arm-io/dart-usb1");
        pmgr_adt_power_enable("/arm-io/usb-drd1");
        int dpath[8];
        if (adt_path_offset_trace(adt, "/arm-io/dart-usb1", dpath) > 0) {
            for (int inst = 0; inst < 2; inst++) {
                u64 dbase = 0, dsz = 0;
                if (adt_get_reg(adt, dpath, "reg", inst, &dbase, &dsz) == 0 && dbase) {
                    write32(dbase + 0x1000, 0x6);
                    write32(dbase + 0x1004, 0x6);
                    write32(dbase + 0x80, 0); /* TLB flush all */
                }
            }
            printf("J715 USB: dart-usb1 set to bypass mode\n");
        }
        int upath[8];
        u64 ubase = 0, usz = 0;
        if (adt_path_offset_trace(adt, "/arm-io/usb-drd1", upath) > 0 &&
            adt_get_reg(adt, upath, "reg", 0, &ubase, &usz) == 0 && ubase) {
            mask32(ubase + 0xc110, 0x3000, 0x1000); /* DWC3 GCTL PRTCAPDIR = host */
            mask32(ubase + 0xc200, BIT(6), 0);      /* GUSB2PHYCFG0 clear SUSPHY */
            mask32(ubase + 0xc2c0, BIT(17), 0);     /* GUSB3PIPECTL0 clear SUSPHY */
            printf("J715 USB: usb-drd1 0x%lx host mode GCTL=0x%x\n", ubase, read32(ubase + 0xc110));
        }
    }
#endif

    int uart_path[8];
    dxe_uart_total = 0;
    dxe_uart_base = 0;
    dxe_exception_match = 0;
    dxe_sync_exception_seen = false;
    if (adt_path_offset_trace(adt, "/arm-io/uart0", uart_path) > 0 &&
        adt_get_reg(adt, uart_path, "reg", 0, &dxe_uart_base, NULL) == 0 && dxe_uart_base) {
        if (hv_map_hook(dxe_uart_base, handle_dxe_uart, DXE_PAGE) < 0)
            dxe_finish("FAIL (guest mapping)", false);
    } else {
        dxe_finish("FAIL (UART0 missing from ADT)", false);
    }

    printf("J715 MU DXE SMOKE: Mu at 0x%lx, guest RAM [0x%lx, +0x%lx), fb 0x%lx (%lux%lu), "
           "UART0 0x%lx hooked\n",
           fd_pa, (u64)DXE_GUEST_BASE, dxe_guest_size, cur_boot_args.video.base,
           cur_boot_args.video.width, cur_boot_args.video.height, dxe_uart_base);
    printf("J715 MU DXE SMOKE: handing the panel to UEFI\n");
    iodev_console_flush();

    /* From here the panel belongs to Mu's GraphicsConsole until the guest exits. */
    fb_set_active(false);
    dxe_checkpoint_pa = fd_pa + hdr.checkpoint_offset;
    dxe_deadline_hit = false;
    dxe_probe_winload = winpe;
    dxe_last_guest_pc = 0;
    dxe_last_probe_page = 0;
    dxe_winload_pc = 0;
    dxe_winload_base = 0;
    memset(&dxe_winload_fault, 0, sizeof(dxe_winload_fault));
    memset(&dxe_kernel_sample, 0, sizeof(dxe_kernel_sample));
    memset(&dxe_proxy_trap, 0, sizeof(dxe_proxy_trap));
    memset(&dxe_bugcheck, 0, sizeof(dxe_bugcheck));
    dxe_start = DXE_NOW();
    dxe_active = true;

    u64 regs[4] = {src_ba, 0, 0, 0};
    int status = hv_start(fd_ptr, regs);

#ifndef J715_MU_DXE_SMOKE_HOST_TEST
    hv_j715_winload_restore_vbar_trap();
    hv_fb_shadow_ctl(HV_FB_SHADOW_CTL_PAUSE);
#endif
    dxe_active = false;
    u64 elapsed_ms = (DXE_NOW() - dxe_start) * 1000 / DXE_FREQ();
    u64 ckpt = read_guest_u64(dxe_checkpoint_pa);
    struct j715_dxe_record rec;
    dc_ivac_range(DXE_PHYS_PTR(DXE_RECORD_PA), 384);
    sysop("dsb sy");
    memcpy(&rec, DXE_PHYS_PTR(DXE_RECORD_PA), sizeof(rec));

    fb_set_active(true);
    printf("\nJ715 MU DXE TELEMETRY: status=%d prepi=0x%lx dxe=0x%lx ticks=%lu gop=%ux%u "
           "text=%ux%u time=%lums deadline=%d uart=%u\n",
           status, ckpt, rec.magic == DXE_RECORD_MAGIC ? rec.stage : 0,
           rec.magic == DXE_RECORD_MAGIC ? rec.timer_ticks : 0, rec.width, rec.height,
           rec.columns, rec.rows, elapsed_ms, dxe_deadline_hit, dxe_uart_total);
    bool bds = rec.magic == DXE_RECORD_MAGIC && rec.bds_magic == DXE_BDS_MAGIC;
    if (bds)
        printf("J715 MU BDS TELEMETRY: failures=0x%lx image=0x%lx memmap=%u free=%luMiB "
               "wait100=%ums blockio=%u fs=%u acpi=%u\n",
               rec.bds_failures, rec.image_base, rec.memmap_entries,
               rec.conventional_pages / 256, rec.wait_event_ms, rec.block_io_handles,
               rec.fs_handles, rec.acpi_tables);
    bool rdk_profile = rec.magic == DXE_RECORD_MAGIC && (rec.profile & DXE_PROFILE_RAMDISK);
    bool rdk = rdk_profile && rec.rdk_magic == DXE_RDK_MAGIC;
    if (rdk)
        printf("J715 MU RAMDISK TELEMETRY: failures=0x%lx disk=0x%lx+%luMiB bootaa64=%u "
               "marker=%u\n",
               rec.rdk_failures, rec.rdk_base, rec.rdk_size >> 20, rec.boot_file_size,
               rec.marker_bytes);
    bool ebs_profile = rec.magic == DXE_RECORD_MAGIC && (rec.profile & DXE_PROFILE_EBS);
    bool ebs = ebs_profile && rec.ebs_magic == DXE_EBS_MAGIC;
    if (ebs)
        printf("J715 MU EBS TELEMETRY: failures=0x%lx attempts=%u runtime=%u/%luKiB "
               "gettime=0x%lx exit=0x%lx rt-gettime=0x%lx rt-getvar=0x%lx svam=0x%lx "
               "virt-gettime=0x%lx rtc=%lu post-ebs=%ums reset-via=%s\n",
               rec.ebs_failures, rec.ebs_attempts, rec.runtime_descriptors,
               rec.runtime_pages * 4, rec.st_gettime_boot, rec.st_exit, rec.st_gettime_rt,
               rec.st_getvar_rt, rec.st_svam, rec.st_gettime_virt, rec.rtc_stamp,
               rec.post_ebs_ms, rec.reset_via ? "psci" : "ResetSystem");

    bool wbm_profile = rec.magic == DXE_RECORD_MAGIC && (rec.profile & DXE_PROFILE_WBM);
    bool wbm = wbm_profile && rec.wbm_magic == DXE_WBM_MAGIC;
    rec.last_text[DXE_WBM_TEXT - 1] = 0;
    for (int i = 0; i < DXE_WBM_TEXT - 1 && rec.last_text[i]; i++)
        if (rec.last_text[i] < 0x20 || rec.last_text[i] > 0x7e)
            rec.last_text[i] = '?';
    u32 wbm_alive_ms = rec.heartbeat > rec.heartbeat_at_boot ?
                           (rec.heartbeat - rec.heartbeat_at_boot) * 10 : 0;
    if (wbm)
        printf("J715 MU WBM TELEMETRY: loads=%u bootaa64=0x%lx+0x%lx machine=0x%x stamp=0x%x "
               "images=%u after=%u text=%u gop-setmode=%u ebs=%u alive=%ums last=\"%s\"\n",
               rec.boot_image_loads, rec.boot_image_base, rec.boot_image_size,
               rec.boot_image_machine, rec.boot_image_stamp, rec.loaded_images,
               rec.images_after_boot, rec.text_writes, rec.gop_set_modes, rec.ebs_signaled,
               wbm_alive_ms, rec.last_text);

    if (dxe_proxy_trap.seen)
        dxe_finish_wbm("STOP (unhandled EL2 proxy trap)", true, wbm ? &rec : NULL);
    if (status < 0)
        dxe_finish("FAIL (hypervisor refused to start the guest)", true);
    if (ckpt == DXE_PREPI_REJECT)
        dxe_finish("FAIL (Mu rejected handoff 0x7f)", true);
    if (rec.magic != DXE_RECORD_MAGIC) {
        snprintf(msg, sizeof(msg), "FAIL (DXE smoke driver never ran, PrePi checkpoint 0x%lx)",
                 ckpt);
        dxe_finish(msg, true);
    }
    if (wbm_profile) {
        if (dxe_sync_exception_seen ||
            !strncmp(rec.last_text, dxe_sync_exception, sizeof(dxe_sync_exception) - 1))
            dxe_finish_wbm("FAIL (WBM smoke: synchronous exception)", true, &rec);
        if (!wbm)
            dxe_finish_wbm("FAIL (WBM smoke: DXE observer record missing)", true, &rec);
        if (!rec.boot_image_loads) {
            snprintf(msg, sizeof(msg),
                     "FAIL (WBM smoke: BOOTAA64.EFI never loaded, DXE stage 0x%lx, %u images)",
                     rec.stage, rec.loaded_images);
            dxe_finish_wbm(msg, true, &rec);
        }
        if (rec.boot_image_machine != 0xaa64) {
            snprintf(msg, sizeof(msg), "FAIL (WBM smoke: BOOTAA64.EFI machine 0x%x)",
                     rec.boot_image_machine);
            dxe_finish_wbm(msg, true, &rec);
        }
        if (winpe && dxe_winload_fault.seen)
            dxe_finish_wbm("FAIL (winload.efi entered its synchronous EL1 exception vector)",
                           true, &rec);
        if (dxe_deadline_hit) {
            snprintf(msg, sizeof(msg),
                     "FAIL (WBM smoke: %u s deadline; heartbeat %u ms, text %u, EBS %u)",
                     dxe_deadline_seconds(), wbm_alive_ms, rec.text_writes, rec.ebs_signaled);
            dxe_finish_wbm(msg, true, &rec);
        }
        if (winpe && dxe_winload_pc)
            dxe_finish_wbm("OBSERVED winload.efi before guest exit", true, &rec);
        if (winpe)
            dxe_finish_wbm("INCONCLUSIVE (guest exited before winload.efi was observed)", true, &rec);
        if (status != 1 && status != 2) {
            snprintf(msg, sizeof(msg), "FAIL (WBM smoke: unexpected guest exit %d)", status);
            dxe_finish_wbm(msg, true, &rec);
        }
        snprintf(msg, sizeof(msg),
                 "PASS (Windows Boot Manager ran %u s: text %u, GOP modes %u, images %u, EBS %u; "
                 "end: %s)",
                 wbm_alive_ms / 1000, rec.text_writes, rec.gop_set_modes, rec.images_after_boot,
                 rec.ebs_signaled, status == 2 ? "guest reset" : "guest shutdown");
        dxe_finish_wbm(msg, rec.ebs_signaled != 0, &rec);
    }

    if (dxe_deadline_hit) {
        /* A BDS-smoke firmware stops at 0x40 when BDS never boots the app. */
        snprintf(msg, sizeof(msg), "FAIL (60 s deadline at DXE stage 0x%lx%s)", rec.stage,
                 rec.stage >= 0x60 && rec.stage <= 0x61 ? "; EBS smoke: before or inside ExitBootServices" :
                 rec.stage == 0x62 ? "; EBS smoke: in runtime services after ExitBootServices" :
                 rec.stage == 0x63 ? "; EBS smoke: inside SetVirtualAddressMap" :
                 rec.stage >= 0x64 && rec.stage <= 0x65 ? "; EBS smoke: in runtime services after SVAM" :
                 rec.stage == DXE_STAGE_TIMER && rdk_profile ?
                     "; RAM disk smoke: BOOTAA64.EFI never started" :
                 rec.stage == DXE_STAGE_TIMER ? "; BDS smoke: app never started" :
                 rec.stage >= DXE_STAGE_APP_ENTRY && rec.stage < DXE_STAGE_PASS ?
                     "; inside the BDS smoke app" : "");
        dxe_finish(msg, true);
    }
    if (status != 1) {
        snprintf(msg, sizeof(msg), "FAIL (guest exit %d at DXE stage 0x%lx)", status, rec.stage);
        dxe_finish(msg, true);
    }
    if (rec.stage != DXE_STAGE_PASS || !rec.timer_ticks) {
        snprintf(msg, sizeof(msg), "FAIL (DXE stage 0x%lx)", rec.stage);
        dxe_finish(msg, true);
    }
    if (rec.width != cur_boot_args.video.width || rec.height != cur_boot_args.video.height) {
        snprintf(msg, sizeof(msg), "FAIL (GOP %ux%u does not match panel %lux%lu)", rec.width,
                 rec.height, cur_boot_args.video.width, cur_boot_args.video.height);
        dxe_finish(msg, true);
    }

    if (ebs_profile) {
        if (!ebs) {
            dxe_finish("FAIL (EBS smoke: BOOTAA64.EFI never ran; another image finished)", true);
        }
        if (rec.ebs_failures) {
            snprintf(msg, sizeof(msg), "FAIL (EBS smoke checks 0x%lx, exit status 0x%lx after %u)",
                     rec.ebs_failures, rec.st_exit, rec.ebs_attempts);
            dxe_finish(msg, true);
        }
        snprintf(msg, sizeof(msg),
                 "PASS (ExitBootServices after %u, runtime GetTime/SVAM/GetTime, %u runtime ranges, "
                 "off via %s, %lu ticks)",
                 rec.ebs_attempts, rec.runtime_descriptors,
                 rec.reset_via ? "PSCI" : "ResetSystem", rec.timer_ticks);
        dxe_finish(msg, false);
    }

    if (rdk_profile) {
        if (!rdk) {
            dxe_finish("FAIL (RAM disk smoke: BOOTAA64.EFI never ran; another image finished)",
                       true);
        }
        if (rec.rdk_failures || rec.bds_failures) {
            snprintf(msg, sizeof(msg), "FAIL (RAM disk checks 0x%lx, app service checks 0x%lx)",
                     rec.rdk_failures, rec.bds_failures);
            dxe_finish(msg, true);
        }
        snprintf(msg, sizeof(msg),
                 "PASS (RAM disk %luMiB -> GPT -> FAT32 -> BOOTAA64.EFI %u B, %lu ticks, "
                 "memmap %u, ACPI %u, BlockIo %u, FS %u)",
                 rec.rdk_size >> 20, rec.boot_file_size, rec.timer_ticks, rec.memmap_entries,
                 rec.acpi_tables, rec.block_io_handles, rec.fs_handles);
        dxe_finish(msg, false);
    }

    if (bds) {
        if (rec.bds_failures) {
            snprintf(msg, sizeof(msg), "FAIL (BDS smoke app checks 0x%lx)", rec.bds_failures);
            dxe_finish(msg, true);
        }
        snprintf(msg, sizeof(msg),
                 "PASS (BDS -> EFI app, %lu timer ticks, memmap %u, %luMiB free, ACPI %u tables, "
                 "BlockIo %u, FS %u)",
                 rec.timer_ticks, rec.memmap_entries, rec.conventional_pages / 256,
                 rec.acpi_tables, rec.block_io_handles, rec.fs_handles);
        dxe_finish(msg, false);
    }

    snprintf(msg, sizeof(msg), "PASS (DXE core, UEFI console %ux%u, %lu timer ticks)", rec.width,
             rec.height, rec.timer_ticks);
    dxe_finish(msg, false);
}
