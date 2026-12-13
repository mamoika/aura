# Apple MacBook Air 15-inch M4 (`Mac16,13` / `J715` / `T8132`) — Windows 11 ARM64 WinPE Bringup

Hardware-verified milestone: **Windows 11 ARM64 (Build 26100) WinPE boots cleanly on all 10 cores (6 E-cores + 4 P-cores) of an Apple M4 MacBook Air (`Mac16,13`, board `J715`, SoC `T8132`) and renders `cmd.exe` on the built-in 2880×1864 panel with zero BugChecks.**

Built on top of [Aurora Silicon Aura](https://github.com/aurora-silicon/aura) and [Aurora Silicon Project Mu](https://github.com/aurora-silicon/mu).

## Repositories & Exact Branches

- **Aura (EL2 hypervisor / bootloader):** `https://github.com/mamoika/aura` — branch `j715-winpe-bringup`
- **Project Mu (UEFI firmware):** `https://github.com/mamoika/mu` — branch `j715-winpe-bringup`

```bash
git clone -b j715-winpe-bringup https://github.com/mamoika/aura.git
git clone -b j715-winpe-bringup https://github.com/mamoika/mu.git
```

## Hardware-Verified Milestones on Physical M4 (`J715`, `T8132`)

1. **vGICv3 Carrier & Trap-All CPU Interface (`T8132`):**
   - Emulated GICv3 distributor (`0xf00000000`) and redistributors (`0xf10000000`) with `soft_gic_cpuif = true` and architectural timer PPIs 17 (`CNTP`) / 18 (`CNTV`) gated via `VM_TMR_FIQ_ENA_EL2`.
2. **10-Core SMP Bringup (BSP = CPU 6):**
   - `T8132_BOOT_CPU_UID = 6` (`MPIDR 0x10100`, cluster 1 P-core 0) placed first in `MADT_Static.aslc` per ACPI 6.3 §5.2.12.14.
   - `hv_psci_turn_on_cpu()` returns `PSCI_STATUS_ALREADY_ON` for `boot_cpu_idx`.
   - All 10 cores (`cpus=0x3ff`) come online with balanced `ack == eoi`, `CNTV` PPI 18 ticks, SGI/IPIs, and `WFI` idle (`HalProcessorIdle`).
3. **WBM / `winload.efi` / Kernel / EL0 PMU Emulation:**
   - Emulates `PMCCNTR_EL0` and PMU system registers across Windows Boot Manager, `winload.efi`, `ntoskrnl.exe`, and EL0 user-mode processes (`smss.exe`, `wininit.exe`, `csrss.exe`, `winlogon.exe`, `winpeshl.exe`, `cmd.exe`).
   - Handles Windows' Spectre-BHB frontend vector table (`KiArm64ExceptionBhbSbVectors` at `nt+0x630800`) branching directly into `KiArm64ExceptionVectors` (`nt+0x636800`).
4. **Live Display (`HV_WINDOWS_FB_SHADOW`):**
   - Converts Windows `BasicDisplay.sys` 8-bit BGRA8888 shadow framebuffer to Apple's native 10-bit `X2R10G10B10` 2880×1864 panel.

## Build Overview (macOS Apple Silicon Host)

> **Note:** No Microsoft / Windows binaries are included in this repository. Supply your own legally obtained Windows 11 ARM64 (Build 26100) ISO / WinPE image.

### 1. Build Project Mu (`MACBOOKAIR15M4_EFI.fd`)

```bash
cd mu
AURORA_J715_DXE_SMOKE=TRUE \
AURORA_J715_BDS_SMOKE=TRUE \
AURORA_J715_RAMDISK_SMOKE=TRUE \
AURORA_J715_WBM_SMOKE=TRUE \
  ./Tools/mu-build j715
```

### 2. Build Aura (`build/aura.bin`)

```bash
cd aura
make WINDOWS=1 WINDOWS_PROXY_ONLY=1 J715_MU_DXE_SMOKE=1 -j8
```

### 3. Prepare WinPE RAM Disk (< 460 MiB Mach-O Limit)

iBoot rejects custom kernelcaches larger than ~512 MiB (`Błąd uruchamiania własnego jądra`). Pack a trimmed Windows 11 ARM64 WinPE `boot.wim` (using non-solid LZX compression via `wimlib-imagex`, **not** `--solid`/LZMS) containing `Windows\INF` (including `errata.inf`), `Windows\WinSxS` manifests/common-controls, `BasicDisplay.sys`, `BasicRender.sys`, `wininit.exe`, `csrss.exe`, `winlogon.exe`, `winpeshl.exe`, and `cmd.exe` using `mu/Tools/j715-ramdisk-smoke.py`.

### 4. Pack the Single-File Mach-O Boot Image

```bash
python3 aura/tools/pack_j715_mu_smoke.py \
  --mode dxe \
  --ramdisk-header hdr-J715-RDK.bin \
  --ramdisk J715-RDK.img \
  aura/build/aura.bin \
  /path/to/MACBOOKAIR15M4_EFI.fd \
  j715-mu-winpe-gui.macho
```

Enroll `j715-mu-winpe-gui.macho` onto a dedicated lab APFS volume via `kmutil configure-boot` in macOS Recovery Terminal (keep your primary `Macintosh HD` untouched).

## Known Next Steps

- Input (MTP keyboard/trackpad or USB HID).
- Stage-2 / NVMe loading so full >512 MiB Windows 11 ARM64 Setup and installed OS volumes can boot directly from disk without the iBoot Mach-O size limit.
