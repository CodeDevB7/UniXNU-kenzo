# 2026-12-07 — Adreno 510 GPU Bring-Up (`KenzoGpuKmd` / `NativeAdrenoMetal`) on Kenzo (`d6a8a3b1`)

## Hardware & Software Inputs

- **GPU**: Qualcomm Adreno 510 (`chip_id = 0x05010000`, 256 KiB GMEM, HBB 14, single ring) on MSM8956 (Snapdragon 650), Kenzo `d6a8a3b1`.
- **Power & GDSC**: PM8004 S5 (`vdd_gfx`, 965 mV Nominal via SPMI PPID `0x520`), Oxili CX & GX GDSC (`ROOT_EN`).
- **SMMU**: Context banks CB0 (`0x01F08000`) & CB2 (`0x01F0A000`) gated by `gcc_smmu_cfg_clk` (`BIT20`/`0x1209C`), `gcc_gtcu_ahb_clk` (`BIT10`/`0x12034`), and TZ SCM `restore_sec_cfg(0x12, 0)`.
- **Clocks**: Stock Kenzo Nominal GPU clock default 266.67 MHz (`GPLL0/3`) with optional 200 MHz (`=1`) and 400 MHz (`=3`) via `kenzo-gpu-clk=`.
- **Firmware**: Stock header-stripped `a530_pm4.fw` and `a530_pfp.fw` supplied via `/chosen/a510-pm4-fw` & `a510-pfp-fw` (or `/chosen/boot-payload/` with upstream `payload.adt.boot_files`).
- **OS Profile**: `ipados-17.7.11-21H461` (`arm64`).

## Build & Artifacts

- **Baseline CI kernel build (run `47811301743`, `macos-26`, 8m25s, commit `cefdb82`)**:
  - `kernel.macho` 52,277,248 bytes, SHA-256 `ee6cba870ebc5277123458c1cc6909ef3f1494670abe948500d1eede89f440ac`.
- **Userspace GPU bundle (`a510-vulkan-ios17`)**:
  - `NativeAdrenoMetal` (22,920,880 bytes) — Metal frontend (`AdrenoMetal`, metal2vulkan + Turnip)
  - `libvulkan_freedreno.dylib` (14,830,784 bytes) — Freedreno/Turnip Vulkan ICD
  - `kenzo-gpu-addon.ngpu` (25,402,944 bytes) — GPU addon bundle (`trust.json` cdhash `623c42bb...`, turnip `8d4ee58d...`, daemon `79b85bfb...`)

## KMD Implementation & Hardening Summary

| Milestone | Key Changes |
| --- | --- |
| Hardware Gates #1–#4 (`7958e00`..`78b51e3`) | Oxili CX/GX GDSC, SMMU clock votes + TZ SCM `restore_sec_cfg(0x12,0)`, stock A510 56-reg HWCG & 17-reg `CP_PROTECT`, stock 7-dword `CP_ME_INIT`, Ring 0 `CP_MEM_WRITE` & Gate 4 IB smoke (`a510_wait_idle` reading `RBBM_STATUS` before `CP_RB_RPTR`). |
| Full KMD (`a2cacaa`..`02c3985`) | Late-staged `AGXAccelerator` (subclassing iPadOS 17.7.11 `IOAcceleratorES` inside `preModLoad`/`postModLoad`) + `AGXDeviceUserClient` (`NativeAdrenoABI` v2 + `'NTNL'` tunnel), heap-allocated BO table (`IONewZero`), 266/400 MHz GPU clocks. |
| Contiguous Boot DMA Pool (`3079905`..`cefdb82`) | Pre-reserved early-boot contiguous `< 4 GiB` DMA pool before `launchd` (segregated bidirectional allocation: small BOs top-down, large surfaces bottom-up), cap 2048 BOs, read-only `BoImport`, dirty-write sync (`0xA5100001`). |
| Security Hardening & Upstream ABI v2 Sync (2027-01-02) | Fixed pool BO UAF on `BoFree`/`clientClose` (reject free while `cpuMapped`, wait in-flight GPU fences before returning pool pages), fixed `Submit` integer overflow (`b.iova + b.bytes`), fixed `initBootDmaPool` `complete()`-without-`prepare()`, closed `clientLock` window around submit/dirtyFence & retry `readPending`, tightened `kmdCoreWmb` flush to 32 KiB ring, added `gHw.faults` tracking, added configurable `kenzo-gpu-pool-mb=` (default 224 MiB) & opt-in `kenzo-gpu-grant-safari=1`, and adopted upstream `NativeAdrenoABI.h` (`ScopedImports`, `SubmitManifest`, `SubmitManifestFlex`, `GetSurfaceGen`, RO `StatusPage` `'STAT'`) with backward-compatible `0xA5100001`/`0xA5100002` notes. |

## Verification Status

- **Host & CI Build**: Verified via CI kernel builds and host unit tests for DMA pool allocator, `Submit` bounds/overflow validation, `SubmitManifest`/`ScopedImports` parsing, and seqlock status page.
- **Physical Device (`d6a8a3b1`)**: Pending `fastboot boot` verification of the updated kernel + `kenzo-gpu-addon.ngpu` (with `AdrenoMetal` `a28c12ee` or existing addon) for live Metal/Vulkan GPU rendering.
