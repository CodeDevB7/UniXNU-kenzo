# 2026-12-07 — Adreno 510 GPU Bring-Up (`KenzoGpuKmd` / `NativeAdrenoMetal`) on Kenzo (`d6a8a3b1`)

## Hardware & Software Inputs

- **GPU**: Qualcomm Adreno 510 (`chip_id = 0x05010000`, 256 KiB GMEM, HBB 14, single ring) on MSM8956 (Snapdragon 650), Kenzo `d6a8a3b1`.
- **Power & GDSC**: PM8004 S5 (`vdd_gfx`, 965 mV Nominal via SPMI PPID `0x520`), Oxili CX & GX GDSC (`ROOT_EN`).
- **SMMU**: Context banks CB0 (`0x01F08000`) & CB2 (`0x01F0A000`) gated by `gcc_smmu_cfg_clk` (`BIT20`/`0x1209C`), `gcc_gtcu_ahb_clk` (`BIT10`/`0x12034`), and TZ SCM `restore_sec_cfg(0x12, 0)`.
- **Clocks**: Stock Kenzo Nominal GPU clock default 266.67 MHz (`GPLL0/3`) with optional 200 MHz (`=1`) and 400 MHz (`=3`) via `kenzo-gpu-clk=`.
- **Firmware**: Stock header-stripped `a530_pm4.fw` and `a530_pfp.fw` supplied via `/chosen/a510-pm4-fw` & `a510-pfp-fw` (or `/chosen/boot-payload/` with upstream `payload.adt.boot_files`).
- **OS Profile**: `ipados-17.7.11-21H461` (`arm64`).

## Build & Artifacts

- **Baseline CI kernel build (run `47811301743`, `macos-26`, 8m25s, commit `cefdb82b25dec35c99ecc588f71333e445947d56`)**:
  - `kernel.macho` 52,277,248 bytes, SHA-256 `ee6cba870ebc5277123458c1cc6909ef3f1494670abe948500d1eede89f440ac`.
- **Hardened `UniXNU@c2ed8a26` CI kernel build (run `53300014362`, `macos-15`, 6m13s, commit `7437d06109f093e8765f1b0db137f65f8e73a6e2`)** + **ADT build (run `53299280467`, `ubuntu-latest`, 19s, commit `5265aa7`)**:
  - Clean `macos-15` (Xcode 26.0.1) kernel build against `UniXNU@c2ed8a2608a9` with rebased `ArmCpu@3c8744fc`, `GopFramebuffer@9c23b508`, `AppleKeyStoreState@25b0619f`, and hardened `KenzoGpuKmd.cpp` (`NativeAdrenoABI` v2 methods 1..21 + RO `StatusPage`).
- **Companion userspace (`CodeDevB7/A510Metal@a388627`) & UEFI (`CodeDevB7/uefi-kenzo@ab342e4`)**:
  - `A510Metal@a388627`: synced `NativeAdrenoABI_v2.h`, migrated `a510_queue_submit` from 3 MIG calls (15-handle cap) to 1-call 160-slot `ScopedImports` (128 tracked handles), added bounce-safe RO `StatusPage` (`'STAT'`) fast-path, guarded dead `cmd->xray` draw hotpath, upgraded `UniXNU/AdrenoMetal` to `73f3045143` (last `metal2vulkan@963f0e64` Vulkan 1.2 commit: shared shader cache, volatile/purgeable reclaim, wallpaper freeze, CoreAnimation priority encoding, YCbCr) + backported PR #79 (`NBCommandBuffer` monitor deadlock fix), switched CI to `macos-15`.
  - `uefi-kenzo@ab342e4`: synced `UniXNU` checkout to `c2ed8a2608a9` (`DarwinBoot@e27fa7b0` PoC cache clean `#15` + `ExitBootServices` hardening `#12` + outside-window memory reclaim `#8`).
- **Baseline userspace GPU bundle (`a510-vulkan-ios17`, Dec 7)**:
  - `NativeAdrenoMetal` (22,920,880 bytes) — Metal frontend (`AdrenoMetal`, metal2vulkan + Turnip)
  - `libvulkan_freedreno.dylib` (14,830,784 bytes) — Freedreno/Turnip Vulkan ICD
  - `kenzo-gpu-addon.ngpu` (25,402,944 bytes) — GPU addon bundle (`trust.json` cdhash `623c42bb...`, turnip `8d4ee58d...`, daemon `79b85bfb...`)

## Physical Device Observation (Baseline `cefdb82`)

- **Command**: temporary `fastboot boot` of Kenzo iPadOS 17.7.11 boot image from microSD (`SHNGROOT` OS + SystemOS) with `kenzo-gpu-addon.ngpu` on physical Xiaomi Redmi Note 3 (`kenzo`, `d6a8a3b1`).
- **Observed Result**:
  - microSD boot, storage, display presentation, and system startup completed cleanly.
  - System reached the **iPadOS 17.7.11 Lock Screen with live Adreno 510 GPU rendering**.
  - Visual output showed noticeable frame stutter and GPU rendering bugs/glitches (attributed to `Submit` lock/sync race windows, `BoFree` releasing in-flight pool BOs without draining GPU fences, `kmdCoreWmb()` flushing the full 128 KiB block per submit instead of the 32 KiB ring, and missing fault tracking / upstream manifest & status-page paths).

## KMD Implementation & Hardening Summary

| Milestone | Key Changes |
| --- | --- |
| Hardware Gates #1–#4 (`7958e00`..`78b51e3`) | Oxili CX/GX GDSC, SMMU clock votes + TZ SCM `restore_sec_cfg(0x12,0)`, stock A510 56-reg HWCG & 17-reg `CP_PROTECT`, stock 7-dword `CP_ME_INIT`, Ring 0 `CP_MEM_WRITE` & Gate 4 IB smoke (`a510_wait_idle` reading `RBBM_STATUS` before `CP_RB_RPTR`). |
| Full KMD (`a2cacaa`..`02c3985`) | Late-staged `AGXAccelerator` (subclassing iPadOS 17.7.11 `IOAcceleratorES` inside `preModLoad`/`postModLoad`) + `AGXDeviceUserClient` (`NativeAdrenoABI` v2 + `'NTNL'` tunnel), heap-allocated BO table (`IONewZero`), 266/400 MHz GPU clocks. |
| Contiguous Boot DMA Pool (`3079905`..`cefdb82`) | Pre-reserved early-boot contiguous `< 4 GiB` DMA pool before `launchd` (segregated bidirectional allocation: small BOs top-down, large surfaces bottom-up), cap 2048 BOs, read-only `BoImport`, dirty-write sync (`0xA5100001`). Booted physically on Kenzo microSD to Lock Screen with live GPU rendering (stutter/glitches observed). |
| Hardening & Upstream ABI v2 Sync (2027-01-02) | Drained in-flight GPU fences in `BoFree`/`clientClose` before returning pool pages (with `kenzo-gpu-strict-bofree=0` default legacy compat so existing `kenzo-gpu-addon.ngpu` never leaks BOs if `BoFree` precedes `BoCpuUnmap`, and `=1` for strict refusal); fixed `Submit` integer overflow (`b.iova + b.bytes`); fixed `initBootDmaPool` `complete()`-without-`prepare()`; closed `clientLock -> gHw.lock` submit/dirtyFence race window & retry `readPending`; narrowed `kmdCoreWmb` flush to 32 KiB ring; added atomic `gHw.faults` tracking; added proactive 16 MiB DMA-pool low-water `NativeAdrenoParamsMemoryPressure` signaling; added `kenzo-gpu-pool-mb=` (default 224 MiB) & opt-in `kenzo-gpu-grant-safari=1`; adopted upstream `NativeAdrenoABI.h` (`ScopedImports`, `SubmitManifest`, `SubmitManifestFlex`, `GetSurfaceGen`, RO `StatusPage` `'STAT'`) paired with `CodeDevB7/A510Metal@a388627` while maintaining 100% backward compatibility with Methods 1–18 and `0xA5100001`/`0xA5100002` notes. |

## Verification Status

- **Physical Device (`d6a8a3b1`, baseline `cefdb82`)**: Booted iPadOS 17.7.11 from microSD via temporary `fastboot boot` to Lock Screen with live Adreno 510 GPU rendering (stutter and GPU glitches observed; microSD boot stable).
- **Host & CI Build (2027-01-02 hardening update)**: Verified via CI builds and host unit tests for DMA pool allocator, `Submit` bounds/overflow validation, `SubmitManifest`/`ScopedImports` parsing, and seqlock status page.
- **Next Physical Check**: Re-test the hardened `kernel.macho` + existing microSD `SHNGROOT` + `kenzo-gpu-addon.ngpu` via temporary `fastboot boot` on `d6a8a3b1` to confirm reduced stutter/glitches and zero regressions.
