# UniXNU Kenzo

Format 2 device port for the **Xiaomi Redmi Note 3 (`kenzo`, Qualcomm MSM8956 / Snapdragon 650, 2 GiB RAM)** running **Darwin 23.6.0 / XNU + iPadOS 17.7.11 (`21H461`)**.

## Current Progress (Device-Verified on Physical `kenzo`)

- **UEFI & Display Scanout (`CodeDevB7/uefi-kenzo`)**: PeilessSec EDK II boots via temporary `fastboot boot`, reconfigures MDP5 RGB0 to 1080×1920 32-bit `BGRX8888` GOP (`KenzoSimpleFbDxe`), decompresses KLZM FAT32 payloads into high DRAM (`0xA0000000`), and hands off to XNU via `DarwinBoot`.
- **6-Core Heterogeneous SMP & Interrupts**: All 6/6 cores (4× Cortex-A53 + 2× Cortex-A72) online via PSCI `CPU_ON` with GICv2 Virtual Timer PPI 20 IRQs and cross-cluster SGI IPIs (`patches/armcpu-gicv2.patch` rebased onto upstream `ArmCpu`).
- **Platform Power & Clocks**: `ShengPlatformPower` publishes `ApplePMGRNub` (`sheng-pmgr=2`) for AMFI; `KenzoCpuFreq` adds optional read-only probe, Nominal, and SAW2 VCTL Turbo scaling (`kenzo-cpufreq=1|2|3`).
- **Storage & Root (`SHNGROOT` on microSD + `RamBlock` `Data`)**: `NativeSdhciBlock` runs `SDCC2` external microSD with self-verifying 32-bit ADMA2 DMA, mounts `OS` + `SystemOS` (`SHNGROOT`), leaves internal eMMC Android (`mmcblk0`) untouched, and exports `native_ufs_store_*` (including batched `native_ufs_store_readv`) for optional persistent microSD `Data` (`data-persist=1|2`). `NativeRamBlock` provides the writable 3 GiB sparse `Data` volume at `/private/var` with `boot-payload-release=1` memory reclaim.
- **Display, Backlight & Input**: `KenzoLegacyDisplay` (portrait scaling, 90° CW landscape blitter, multi-layer compositing) + `IOSurface` + `/arm-io/gop-display` + `AppleKeyStore` present live iPadOS 17.7.11 graphics; `KenzoBacklight` drives PMI8950 WLED4 over SPMI (`backlight=1`); `KenzoTouchButtons` + `KenzoHidInput` implement Atmel maXTouch 10-finger touch over BLSP1 QUP4 and PM8950/GPIO physical buttons (`kenzo-hid=1 kenzo-buttons=1 kenzo-touch=1`).
- **Adreno 510 GPU KMD (`KenzoGpuKmd` / `KenzoGpuProbe`)**: Hardware Gates #1–#4 (Oxili CX/GX GDSC, SMMU clocks + TZ SCM `restore_sec_cfg`, `a510_hw_init`, Ring 0 PM4/IB execution) and full `AGXAccelerator` / `AGXDeviceUserClient` (`NativeAdrenoABI` v2 + `ScopedImports` + `SubmitManifest`/`SubmitManifestFlex` + `GetSurfaceGen` + RO `StatusPage`, configurable early-boot contiguous DMA pool via `kenzo-gpu-pool-mb=`, default 224 MiB, legacy-safe `kenzo-gpu-strict-bofree=0|1`, opt-in `kenzo-gpu-grant-safari=1`). Baseline build (`cefdb82`) booted physically from microSD to the iPadOS 17.7.11 Lock Screen with live GPU rendering (stutter/glitches targeted by the latest KMD hardening pass).

See [the porting record](porting.toml), [Stage 3 launchd/display evidence](evidence/2026-11-26-ipados-17.7.11-launchd-springboard-bringup.md), and [Adreno 510 KMD build record](evidence/2026-12-07-gpu-adreno510-kmd-bringup.md) for revisions and logs.

## On-Screen Telemetry Status Bar (`Q E X N r w D C F K B`)

All values on the top status bar are displayed in **hexadecimal (hex)** to monitor kernel & iPadOS boot progress in real time:

- **`Q`** (6 digits): Number of read requests to **microSD** (`NativeSdhciBlock`).
- **`E`** (2 digits): Number of **microSD read errors** (normally `00`).
- **`X`** (3 digits): Number of **4K code-signature** blobs validated.
- **`N`** (2 digits): Number of **active processes** in the kernel (`_nprocs`) — rises as `launchd` spawns iPadOS daemons.
- **`r`** (4 digits): Number of **read** operations to the RAM `Data` disk (`/private/var`).
- **`w`** (4 digits): Number of **write** operations to the RAM `Data` disk (`/private/var`).
- **`D`** (1 digit): **`NativeLegacyDisplay`** driver stage (`B` = registered & online).
- **`C`** (2 digits): Number of **userland graphics clients** (e.g. `backboardd` / `SpringBoard`) connected to the display.
- **`F`** (3 digits): Number of **iPadOS graphical frames** rendered (`> 0` stops debug text and hands the screen over to iPadOS).
- **`K`** (3 digits): Number of userland calls to **`AppleKeyStore`**.
- **`B`** (4 digits, green): Total **MiB** hashed by code-signature validation (mainly `dyld_shared_cache`, e.g. `0C45` = 3,141 MiB).

## Check Configuration & Build

From this repository, with the `UniXNU` checkout beside it:

```sh
python3 scripts/prepare-kernel-patches.py ../UniXNU
bash scripts/package.sh --check --os ipados-17.7.11-21H461
```

- **Device documentation** (GitHub Actions): validates `porting.toml` structure and changed areas via upstream `UniXNU/UniXNU`.
- **Kenzo DTS and ADT build** (GitHub Actions): compiles `dts/kenzo.dts` and generates `kenzo.adt`.
- **Kenzo macOS kernel build** (GitHub Actions): compiles `kernel.macho` (`0` PAN instructions) and uploads redacted build logs.

## License

This repository is licensed under **BSD-2-Clause-Patent** (see [LICENSE](LICENSE)), matching upstream `UniXNU/UniXNU`. Individual files that carry an explicit `SPDX-License-Identifier: MIT` header (`package/NativeAdreno*`, `package/KenzoBootPolicy.c`, `package/ShengPlatformPower.cpp`) remain under MIT.

> **Note**: Always boot test images temporarily into RAM with `fastboot boot <image>`. Never use `fastboot flash`.
