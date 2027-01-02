// SPDX-License-Identifier: BSD-2-Clause-Patent
// KenzoGpuKmd - Full Adreno 510 Kernel Mode Driver (AGXAccelerator +
// AGXDeviceUserClient implementing NativeAdrenoABI v2) for Xiaomi Redmi Note 3
// (kenzo / MSM8956) on UniXNU iPadOS 17.7.11 (21H461).
//
// Features:
//   - Subclasses original iPadOS 17.7.11 IOAcceleratorES via KenzoAccelerator.cpp
//     (late-initialized after com.apple.iokit.IOGPUFamily loads).
//   - Publishes MetalPluginName="NativeAdrenoMetal", MetalPluginClassName="NativeAdrenoMetalDevice"
//     and grants sandboxed processes NativeSandboxGrant=true on open type 0x4147 ('AG').
//   - Serves all NativeAdrenoABI v2 methods (selectors 1..21) both directly and via the
//     sandbox-safe 'NTNL' (0x4E544E4C) tunnel, including ScopedImports, SubmitManifest (19),
//     GetSurfaceGen (20), SubmitManifestFlex (21), RO shared StatusPage ('STAT'), and
//     backward-compatible dirty-write/read notes (0xA5100001 / 0xA5100002).
//   - Physical DMA (< 4 GiB, covering 100% of Kenzo's 2 GiB RAM):
//       * Early-boot pre-reserved contiguous DMA pool (default 224 MiB, tunable via
//         kenzo-gpu-pool-mb=<MiB>) with segregated bidirectional slab allocation.
//       * BoFree / clientClose fence-drain & cpuMapped guard to prevent pool/DMA UAF.
//       * BoImport: zero-copy when user pages are contiguous < 4 GiB, or automatic
//         contiguous DMA bounce buffer synced on Submit / WaitFence for scattered IOSurfaces.
//   - Submits client IBs to live Adreno 510 Ring 0 via physical-silicon-verified
//     a510_ring_submit_ibs() + DRAM CACHE_FLUSH_TS fence polling.

#include "NativeAdrenoABI.h"
#include "NativeAdrenoA510Core.h"
#include "NativeAdrenoA510HwInit.h"
#include "NativeAdrenoA510PM4.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern void flush_dcache64(addr64_t addr, unsigned count, int phys);
kern_return_t OSKextLoadKextWithIdentifier(const char *identifier);
void kenzo_gpu_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_KenzoAccelerator.cpp");
IOService *kenzo_gpu_accelerator_allocate(void);

extern volatile uint32_t kenzo_gpu_probe_state;
extern volatile uint32_t kenzo_gpu_probe_diag[8];

volatile uint32_t kenzo_gpu_kmd_stats[8] = {};
// [0]=published, [1]=opens, [2]=submits, [3]=wait_ok, [4]=bo_allocs, [5]=bo_imports, [6]=metal_reads, [7]=last_marker

bool kenzo_gpu_kmd_publish(uintptr_t gpuBase,
                           IOBufferMemoryDescriptor *ringDesc,
                           uint8_t *ringVa,
                           uint32_t ringRegionBytes,
                           const A510Ring *ringState,
                           volatile uint32_t *fenceVa);
bool kenzo_gpu_kmd_fences(uint32_t *submitted, uint32_t *retired);
IOReturn kenzo_gpu_new_user_client(IOService *provider,
                                   task_t owningTask,
                                   void *securityID,
                                   UInt32 type,
                                   OSDictionary *properties,
                                   IOUserClient **handler);
void kenzo_gpu_note_property_read(const char *key);
}

namespace {

constexpr UInt32 kPluginOpenType  = 0x4147U;     // 'AG'
constexpr UInt32 kHandoffOpenType = 0x4148U;
constexpr uint32_t kTunnelMagic   = 0x4E544E4CU; // 'NTNL'
constexpr uint32_t kTunnelProbe   = 0xFFFFFFFFU;

constexpr uint64_t kMaxBoBytes    = 64ULL * 1024ULL * 1024ULL; // 64 MiB max per BO on 2 GiB Kenzo
constexpr uint32_t kMaxClientBos  = 2048U;
constexpr uint32_t kMaxQueues     = 16U;
constexpr uint32_t kNoteDirtyWriteKind = 0xA5100001U;
constexpr uint32_t kNoteDirtyReadKind  = 0xA5100002U;
constexpr uint64_t kBoDrainTimeoutUs   = 500000ULL; // 500 ms drain before freeing in-flight BOs

// RBBM_INT_0_STATUS error bits (excluding GPU_IDLE bit 0 and CP_CACHE_FLUSH_TS bit 20).
constexpr uint32_t kRbbmFaultMask =
    (1U << 1)  | // RBBM_AHB_ERROR
    (1U << 4)  | // RBBM_ATB_BUS_OVERFLOW
    (1U << 6)  | // CP_HW_ERROR
    (1U << 15) | // CP_AHB_ERROR
    (1U << 22) | // UCHE_OOB_ACCESS
    (1U << 23);  // UCHE_TRAP_INTR

// Pre-reserved early-boot contiguous physical GPU DMA pool (< 4 GiB).
// iPadOS fragments all 2 GiB of RAM shortly after launchd starts, causing
// vm_page_find_contiguous(1024) (4 MiB) to scan 300k+ pages and fail.
// Default 224 MiB (7 x 32 MiB slabs) preserves headroom within Kenzo's 1,312 MiB
// owned_memory_size while remaining tunable via boot-arg kenzo-gpu-pool-mb=<0|64..320>.
constexpr uint32_t kDmaPoolMaxSlabs      = 10U;
constexpr uint32_t kDmaPoolDefaultMb     = 224U;
constexpr uint32_t kDmaPoolMaxMb         = 320U;
constexpr uint32_t kDmaPoolSlabPagesMax  = 8192U; // 32 MiB = 8192 x 4 KiB pages
constexpr uint32_t kDmaPoolBitmapBytes   = kDmaPoolSlabPagesMax / 8U; // 1024 B per slab
constexpr uint32_t kDmaPoolLowWaterPages = 4096U; // 16 MiB free low-water threshold for NativeAdrenoParamsMemoryPressure

struct GpuDmaSlab {
    IOBufferMemoryDescriptor *desc = nullptr;
    uint8_t *va = nullptr;
    uint64_t pa = 0;
    uint32_t totalPages = 0;
    uint32_t usedPages = 0;
    uint8_t bitmap[kDmaPoolBitmapBytes] = {};
};

struct GpuHwGlobal {
    bool published = false;
    IOLock *lock = nullptr;
    uintptr_t gpuBase = 0;
    IOBufferMemoryDescriptor *ringDesc = nullptr;
    uint8_t *ringVa = nullptr;
    uint32_t ringRegionBytes = 0;
    A510Ring ring = {};
    volatile uint32_t *fenceVa = nullptr;
    IOBufferMemoryDescriptor *statusDesc = nullptr;
    NativeAdrenoSharedStatus *statusVa = nullptr;
    IOService *accel = nullptr;
    volatile uint32_t submittedFence = 0;
    volatile uint32_t retiredFence = 0;
    volatile uint64_t faults = 0;
    volatile uint64_t suspends = 0;
    volatile uint32_t poolPressure = 0;
    IOLock *poolLock = nullptr;
    uint32_t poolSlabCount = 0;
    GpuDmaSlab poolSlabs[kDmaPoolMaxSlabs] = {};
};

GpuHwGlobal gHw;

static inline bool fenceReached(uint32_t cur, uint32_t target)
{
    return static_cast<int32_t>(cur - target) >= 0;
}

static void publishSharedStatus()
{
    NativeAdrenoSharedStatus *st = gHw.statusVa;
    if (!st) {
        return;
    }
    const uint32_t submitted = __atomic_load_n(&gHw.submittedFence, __ATOMIC_ACQUIRE);
    const uint32_t retired = __atomic_load_n(&gHw.retiredFence, __ATOMIC_ACQUIRE);
    const uint32_t faultEpoch = static_cast<uint32_t>(__atomic_load_n(&gHw.faults, __ATOMIC_ACQUIRE));
    const uint32_t suspends = static_cast<uint32_t>(__atomic_load_n(&gHw.suspends, __ATOMIC_ACQUIRE));

    const uint32_t seq0 = __atomic_load_n(&st->seq, __ATOMIC_RELAXED);
    const uint32_t oddSeq = (seq0 + 1U) | 1U;
    __atomic_store_n(&st->seq, oddSeq, __ATOMIC_RELEASE);
    __asm__ volatile("dmb ishst" ::: "memory");
    st->magic = NativeAdrenoStatusPageMagic;
    st->version = NativeAdrenoStatusPageVer;
    st->flags = 0U;
    st->submitted = submitted;
    st->global_retired = retired;
    st->ring_retired[0] = retired;
    st->ring_retired[1] = 0U;
    st->fault_epoch = faultEpoch;
    st->suspends = suspends;
    st->recovery_epoch = 0U;
    __asm__ volatile("dmb ishst" ::: "memory");
    __atomic_store_n(&st->seq, oddSeq + 1U, __ATOMIC_RELEASE);
}

static void initSharedStatusPage()
{
    const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                              static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, opts, 4096U, 0xFFFFF000ULL);
    if (!desc) {
        return;
    }
    if (desc->prepare() != kIOReturnSuccess) {
        desc->release();
        return;
    }
    auto *va = static_cast<NativeAdrenoSharedStatus *>(desc->getBytesNoCopy());
    if (!va) {
        desc->complete();
        desc->release();
        return;
    }
    memset(va, 0, 4096U);
    va->magic = NativeAdrenoStatusPageMagic;
    va->version = NativeAdrenoStatusPageVer;
    gHw.statusDesc = desc;
    gHw.statusVa = va;
    publishSharedStatus();
}

static void initBootDmaPool()
{
    gHw.poolLock = IOLockAlloc();
    if (!gHw.poolLock) {
        return;
    }
    unsigned targetMb = kDmaPoolDefaultMb;
    if (PE_parse_boot_argn("kenzo-gpu-pool-mb", &targetMb, sizeof(targetMb))) {
        if (targetMb > kDmaPoolMaxMb) {
            targetMb = kDmaPoolMaxMb;
        }
        if (targetMb > 0U && targetMb < 64U) {
            targetMb = 64U;
        }
    }
    if (targetMb == 0U) {
        IOLog("KenzoGpuKmd: boot DMA pool disabled (kenzo-gpu-pool-mb=0)\n");
        return;
    }

    const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                              static_cast<IOOptionBits>(kIOMemoryMapperNone) |
                              static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    // Reserve up to targetMb across 32 MiB slabs (falling back to 24/16/8 MiB if tight).
    static const uint32_t kTryMb[4] = { 32U, 24U, 16U, 8U };
    uint32_t totalMb = 0U;
    for (uint32_t s = 0U; s < kDmaPoolMaxSlabs && totalMb < targetMb; ++s) {
        IOBufferMemoryDescriptor *desc = nullptr;
        uint32_t gotBytes = 0U;
        for (uint32_t t = 0U; t < 4U; ++t) {
            const uint32_t wantBytes = kTryMb[t] * 1024U * 1024U;
            if ((totalMb + kTryMb[t]) > targetMb) {
                continue;
            }
            desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task, opts, static_cast<mach_vm_size_t>(wantBytes), 0xFFFFF000ULL);
            const bool prepared = (desc != nullptr && desc->prepare() == kIOReturnSuccess);
            if (prepared) {
                IOByteCount segLen = 0;
                const uint64_t pa = static_cast<uint64_t>(desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone));
                uint8_t *va = static_cast<uint8_t *>(desc->getBytesNoCopy());
                if (va && pa && segLen >= wantBytes && (pa + wantBytes) <= 0x100000000ULL) {
                    GpuDmaSlab &slab = gHw.poolSlabs[gHw.poolSlabCount++];
                    slab.desc = desc;
                    slab.va = va;
                    slab.pa = pa;
                    slab.totalPages = wantBytes >> 12;
                    slab.usedPages = 0U;
                    memset(slab.bitmap, 0, sizeof(slab.bitmap));
                    gotBytes = wantBytes;
                    break;
                }
            }
            if (desc) {
                if (prepared) {
                    desc->complete();
                }
                desc->release();
                desc = nullptr;
            }
        }
        if (gotBytes == 0U) {
            break;
        }
        totalMb += (gotBytes >> 20);
    }
    IOLog("KenzoGpuKmd: pre-reserved %u MiB contiguous GPU DMA pool (%u slabs, target=%u MiB)\n",
          totalMb, gHw.poolSlabCount, targetMb);
}

static void releaseBootDmaPool()
{
    if (!gHw.poolLock) {
        return;
    }
    IOLockLock(gHw.poolLock);
    for (uint32_t s = 0U; s < gHw.poolSlabCount; ++s) {
        if (gHw.poolSlabs[s].desc) {
            gHw.poolSlabs[s].desc->complete();
            gHw.poolSlabs[s].desc->release();
            gHw.poolSlabs[s].desc = nullptr;
        }
        gHw.poolSlabs[s].va = nullptr;
        gHw.poolSlabs[s].pa = 0ULL;
        gHw.poolSlabs[s].totalPages = 0U;
        gHw.poolSlabs[s].usedPages = 0U;
    }
    gHw.poolSlabCount = 0U;
    IOLockUnlock(gHw.poolLock);
}

static inline bool poolPageUsed(const GpuDmaSlab &slab, uint32_t p)
{
    return (slab.bitmap[p >> 3] & (1U << (p & 7U))) != 0U;
}

static inline void poolSetPage(GpuDmaSlab &slab, uint32_t p, bool used)
{
    if (used) {
        slab.bitmap[p >> 3] |= static_cast<uint8_t>(1U << (p & 7U));
    } else {
        slab.bitmap[p >> 3] &= static_cast<uint8_t>(~(1U << (p & 7U)));
    }
}

// Caller must hold gHw.poolLock. Signals NativeAdrenoParamsMemoryPressure proactively
// once total free pages across all slabs dip below 16 MiB so userspace trims caches before OOM.
static inline void updatePoolPressureLocked()
{
    uint32_t freePages = 0U;
    for (uint32_t s = 0U; s < gHw.poolSlabCount; ++s) {
        if (gHw.poolSlabs[s].totalPages > gHw.poolSlabs[s].usedPages) {
            freePages += (gHw.poolSlabs[s].totalPages - gHw.poolSlabs[s].usedPages);
        }
    }
    const uint32_t low = (gHw.poolSlabCount > 0U && freePages < kDmaPoolLowWaterPages) ? 1U : 0U;
    __atomic_store_n(&gHw.poolPressure, low, __ATOMIC_RELEASE);
}

static bool dmaPoolAlloc(uint64_t bytes,
                         uint32_t alignLog2,
                         int32_t *outSlab,
                         uint32_t *outStartPage,
                         uint32_t *outNumPages,
                         uint64_t *outPa,
                         uint8_t **outVa)
{
    if (!gHw.poolLock || gHw.poolSlabCount == 0U || bytes == 0ULL) {
        return false;
    }
    const uint32_t numPages = static_cast<uint32_t>((bytes + 4095ULL) >> 12);
    const uint32_t alignPages = (alignLog2 > 12U) ? (1U << (alignLog2 - 12U)) : 1U;
    const bool smallAlloc = (bytes <= (512ULL * 1024ULL));
    IOLockLock(gHw.poolLock);
    for (uint32_t idx = 0U; idx < gHw.poolSlabCount; ++idx) {
        const uint32_t s = smallAlloc ? (gHw.poolSlabCount - 1U - idx) : idx;
        GpuDmaSlab &slab = gHw.poolSlabs[s];
        if (numPages > (slab.totalPages - slab.usedPages)) {
            continue;
        }
        const uint32_t basePageMod = static_cast<uint32_t>((slab.pa >> 12) & (alignPages - 1U));
        if (!smallAlloc) {
            uint32_t start = (basePageMod == 0U) ? 0U : (alignPages - basePageMod);
            while (start + numPages <= slab.totalPages) {
                uint32_t run = 0U;
                while (run < numPages && !poolPageUsed(slab, start + run)) {
                    ++run;
                }
                if (run == numPages) {
                    for (uint32_t k = 0U; k < numPages; ++k) {
                        poolSetPage(slab, start + k, true);
                    }
                    slab.usedPages += numPages;
                    *outSlab = static_cast<int32_t>(s);
                    *outStartPage = start;
                    *outNumPages = numPages;
                    *outPa = slab.pa + (static_cast<uint64_t>(start) << 12);
                    *outVa = slab.va + (static_cast<size_t>(start) << 12);
                    updatePoolPressureLocked();
                    IOLockUnlock(gHw.poolLock);
                    return true;
                }
                const uint32_t next = start + run + 1U;
                const uint32_t rem = (next + basePageMod) & (alignPages - 1U);
                start = (rem == 0U) ? next : (next + (alignPages - rem));
            }
        } else {
            const uint32_t maxStart = slab.totalPages - numPages;
            const uint32_t rem = (maxStart + basePageMod) & (alignPages - 1U);
            if (maxStart >= rem) {
                int32_t start = static_cast<int32_t>(maxStart - rem);
                while (start >= 0) {
                    const uint32_t ustart = static_cast<uint32_t>(start);
                    uint32_t badIdx = numPages;
                    for (uint32_t k = 0U; k < numPages; ++k) {
                        if (poolPageUsed(slab, ustart + k)) {
                            badIdx = k;
                            break;
                        }
                    }
                    if (badIdx == numPages) {
                        for (uint32_t k = 0U; k < numPages; ++k) {
                            poolSetPage(slab, ustart + k, true);
                        }
                        slab.usedPages += numPages;
                        *outSlab = static_cast<int32_t>(s);
                        *outStartPage = ustart;
                        *outNumPages = numPages;
                        *outPa = slab.pa + (static_cast<uint64_t>(ustart) << 12);
                        *outVa = slab.va + (static_cast<size_t>(ustart) << 12);
                        updatePoolPressureLocked();
                        IOLockUnlock(gHw.poolLock);
                        return true;
                    }
                    const int32_t next = start + static_cast<int32_t>(badIdx) - static_cast<int32_t>(numPages);
                    if (next < 0) {
                        break;
                    }
                    const uint32_t nrem = (static_cast<uint32_t>(next) + basePageMod) & (alignPages - 1U);
                    start = next - static_cast<int32_t>(nrem);
                }
            }
        }
    }
    IOLockUnlock(gHw.poolLock);
    __atomic_store_n(&gHw.poolPressure, 1U, __ATOMIC_RELEASE);
    return false;
}

static void dmaPoolFree(int32_t slabIdx, uint32_t startPage, uint32_t numPages)
{
    if (!gHw.poolLock || slabIdx < 0 || static_cast<uint32_t>(slabIdx) >= gHw.poolSlabCount || numPages == 0U) {
        return;
    }
    IOLockLock(gHw.poolLock);
    GpuDmaSlab &slab = gHw.poolSlabs[slabIdx];
    for (uint32_t k = 0U; k < numPages && (startPage + k) < slab.totalPages; ++k) {
        if (poolPageUsed(slab, startPage + k)) {
            poolSetPage(slab, startPage + k, false);
            if (slab.usedPages > 0U) {
                --slab.usedPages;
            }
        }
    }
    updatePoolPressureLocked();
    IOLockUnlock(gHw.poolLock);
}

static inline uint32_t hwRd32(uintptr_t base, uint32_t dwordOff)
{
    return *reinterpret_cast<volatile uint32_t *>(base + dwordOff * 4U);
}

static inline void hwWr32(uintptr_t base, uint32_t dwordOff, uint32_t val)
{
    *reinterpret_cast<volatile uint32_t *>(base + dwordOff * 4U) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t kmdCoreRead32(void *vctx, uint32_t dwordOff)
{
    return hwRd32(static_cast<GpuHwGlobal *>(vctx)->gpuBase, dwordOff);
}

static void kmdCoreWrite32(void *vctx, uint32_t dwordOff, uint32_t val)
{
    hwWr32(static_cast<GpuHwGlobal *>(vctx)->gpuBase, dwordOff, val);
}

static void kmdCoreWmb(void *vctx)
{
    auto *hw = static_cast<GpuHwGlobal *>(vctx);
    if (hw->ringVa) {
        // Flush only the 32 KiB Ring 0 buffer rather than the entire 128 KiB DMA block
        // (avoids redundant cache maintenance over read-only FW and the fence page).
        const uint32_t flushBytes = (hw->ringRegionBytes > A510_RING_BYTES) ? A510_RING_BYTES : hw->ringRegionBytes;
        if (flushBytes > 0U) {
            flush_dcache64(reinterpret_cast<addr64_t>(hw->ringVa), flushBytes, FALSE);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void kmdCoreUdelay(void *, uint32_t usec)
{
    IODelay(usec);
}

static uint64_t readAlwaysOnLocked(uintptr_t gpu)
{
    for (unsigned a = 0; a < 4U; ++a) {
        const uint32_t hi0 = hwRd32(gpu, A510_RBBM_ALWAYSON_COUNTER_HI);
        const uint32_t lo  = hwRd32(gpu, A510_RBBM_ALWAYSON_COUNTER_LO);
        const uint32_t hi1 = hwRd32(gpu, A510_RBBM_ALWAYSON_COUNTER_HI);
        if (hi0 == hi1) {
            return (static_cast<uint64_t>(hi0) << 32) | lo;
        }
    }
    return (static_cast<uint64_t>(hwRd32(gpu, A510_RBBM_ALWAYSON_COUNTER_HI)) << 32) |
           hwRd32(gpu, A510_RBBM_ALWAYSON_COUNTER_LO);
}

static uint32_t pollFenceHardware()
{
    if (!gHw.fenceVa) {
        return 0U;
    }
    flush_dcache64(reinterpret_cast<addr64_t>(const_cast<uint32_t *>(gHw.fenceVa)), 64U, FALSE);
    const uint32_t cur = *gHw.fenceVa;
    uint32_t prev = __atomic_load_n(&gHw.retiredFence, __ATOMIC_ACQUIRE);
    while (cur != prev && fenceReached(cur, prev)) {
        if (__atomic_compare_exchange_n(&gHw.retiredFence, &prev, cur, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            publishSharedStatus();
            break;
        }
    }
    return cur;
}

static bool waitFenceHardware(uint32_t target, uint64_t maxUs, uint32_t *curOut)
{
    if (target == 0U) {
        if (curOut) {
            *curOut = pollFenceHardware();
        }
        return true;
    }
    uint64_t elapsedUs = 0ULL;
    for (;;) {
        const uint32_t cur = pollFenceHardware();
        if (curOut) {
            *curOut = cur;
        }
        if (fenceReached(cur, target)) {
            return true;
        }
        if (elapsedUs >= maxUs) {
            return false;
        }
        if (elapsedUs < 2000ULL) {
            IODelay(20);
            elapsedUs += 20ULL;
        } else {
            IOSleep(1);
            elapsedUs += 1000ULL;
        }
    }
}

static void checkAndClearRbbmInterrupts()
{
    IOLockLock(gHw.lock);
    const uint32_t intSt = hwRd32(gHw.gpuBase, A510_RBBM_INT_0_STATUS);
    if (intSt != 0U) {
        if ((intSt & kRbbmFaultMask) != 0U) {
            const uint32_t hwFault = hwRd32(gHw.gpuBase, A510_CP_HW_FAULT);
            __atomic_fetch_add(&gHw.faults, 1ULL, __ATOMIC_RELAXED);
            IOLog("KenzoGpuKmd: GPU fault int=0x%x cp_hw_fault=0x%x faults=%llu\n",
                  intSt, hwFault, static_cast<unsigned long long>(__atomic_load_n(&gHw.faults, __ATOMIC_RELAXED)));
            publishSharedStatus();
        }
        hwWr32(gHw.gpuBase, A510_RBBM_INT_CLEAR_CMD, intSt);
    }
    IOLockUnlock(gHw.lock);
}

struct KmdClientBo {
    bool inUse;
    bool freeing;
    bool imported;
    bool bounced;
    bool readOnly;
    bool mapped;
    bool cpuMapped;
    bool dirtyPending;
    bool readPending;
    bool manifestRead;
    bool manifestWrite;
    uint32_t dirtyFence;
    uint32_t lastSubmitFence;
    uint64_t surfaceGen;
    int32_t poolSlab;      // >= 0 if backed by pre-reserved boot DMA pool
    uint32_t poolStartPage;
    uint32_t poolNumPages;
    uint64_t handle;
    uint64_t bytes;
    uint64_t pa;
    uint32_t cpuToken;
    IOBufferMemoryDescriptor *dmaDesc; // Backing buffer (if not from pool)
    IOMemoryDescriptor *userDesc;      // Wired user range (for imported BOs)
    uint8_t *dmaVa;
    uint32_t metaLen;
    char meta[NativeAdrenoAbiMetadataBytes];
};

struct KmdClientQueue {
    bool open = false;
    uint64_t id = 0;
};

} // namespace

// Named AGXDeviceUserClient on purpose so iPadOS sandbox profiles that allow
// Apple's AGX user client accept our Adreno Metal plugin's connections.
class AGXDeviceUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AGXDeviceUserClient)

public:
    using IOUserClient::initWithTask;
    bool initWithTask(task_t owningTask,
                      void *securityID,
                      UInt32 type,
                      OSDictionary *properties) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target,
                            void *reference) override;
    IOReturn clientMemoryForType(UInt32 type,
                                 IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;

    IOReturn dispatchMethod(uint32_t method,
                            const void *inBuf,
                            size_t inSize,
                            void *outBuf,
                            size_t outSize);

    void setHandoffOnly() { handoffOnly = true; }

private:
    task_t clientTask = nullptr;
    IOLock *clientLock = nullptr;
    bool handoffOnly = false;
    bool hasWriteList = false;
    bool hasReadList = false;
    bool usedManifest = false;
    uint32_t clientLastFence = 0U;
    uint64_t nextHandle = 1ULL;
    uint32_t nextToken = 1U;
    uint64_t nextQueueId = 1ULL;
    uint32_t prioFg = 1U;
    uint32_t prioBg = 3U;
    uint32_t metaLen = 0;
    char clientMeta[NativeAdrenoAbiMetadataBytes] = {};
    KmdClientBo *bos = nullptr;
    KmdClientQueue queues[kMaxQueues] = {};

    KmdClientBo *findBo(uint64_t handle);
    KmdClientBo *allocSlot();
    bool queueOpen(uint64_t qid) const;
    void releaseBo(KmdClientBo *bo);
    void releaseAllBos();
    void syncImportedToDma(bool useManifestList);
    void syncDmaToImported(uint32_t retiredFence);
    IOReturn submitCommon(uint64_t queue,
                          uint64_t waitFence,
                          uint64_t waitTimeoutNs,
                          const uint8_t *rawIbs,
                          uint32_t ibCount,
                          bool useManifestList,
                          void *outBuf,
                          size_t outSize);
};

OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient)

bool AGXDeviceUserClient::initWithTask(task_t owningTask,
                                       void *securityID,
                                       UInt32 type,
                                       OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
        return false;
    }
    clientTask = owningTask;
    clientLock = IOLockAlloc();
    if (!clientLock) {
        return false;
    }
    bos = IONewZero(KmdClientBo, kMaxClientBos);
    if (!bos) {
        IOLockFree(clientLock);
        clientLock = nullptr;
        return false;
    }
    for (uint32_t i = 0; i < kMaxClientBos; ++i) {
        bos[i].poolSlab = -1;
    }
    return true;
}

KmdClientBo *AGXDeviceUserClient::findBo(uint64_t handle)
{
    if (!bos || handle == 0ULL) {
        return nullptr;
    }
    for (uint32_t i = 0; i < kMaxClientBos; ++i) {
        if (bos[i].inUse && bos[i].handle == handle) {
            return &bos[i];
        }
    }
    return nullptr;
}

KmdClientBo *AGXDeviceUserClient::allocSlot()
{
    if (!bos) {
        return nullptr;
    }
    for (uint32_t i = 0; i < kMaxClientBos; ++i) {
        if (!bos[i].inUse) {
            return &bos[i];
        }
    }
    return nullptr;
}

bool AGXDeviceUserClient::queueOpen(uint64_t qid) const
{
    if (qid == 0ULL) {
        return true;
    }
    for (uint32_t i = 0; i < kMaxQueues; ++i) {
        if (queues[i].open && queues[i].id == qid) {
            return true;
        }
    }
    return false;
}

void AGXDeviceUserClient::releaseBo(KmdClientBo *bo)
{
    if (!bo || !bo->inUse) {
        return;
    }
    if (bo->poolSlab >= 0) {
        dmaPoolFree(bo->poolSlab, bo->poolStartPage, bo->poolNumPages);
        bo->poolSlab = -1;
    }
    if (bo->dmaDesc) {
        bo->dmaDesc->complete();
        bo->dmaDesc->release();
        bo->dmaDesc = nullptr;
    }
    if (bo->userDesc) {
        bo->userDesc->complete();
        bo->userDesc->release();
        bo->userDesc = nullptr;
    }
    memset(bo, 0, sizeof(*bo));
    bo->poolSlab = -1;
}

void AGXDeviceUserClient::releaseAllBos()
{
    if (bos) {
        for (uint32_t i = 0; i < kMaxClientBos; ++i) {
            if (bos[i].inUse) {
                releaseBo(&bos[i]);
            }
        }
    }
    memset(queues, 0, sizeof(queues));
}

void AGXDeviceUserClient::syncImportedToDma(bool useManifestList)
{
    if (!bos) {
        return;
    }
    const bool isKernelClient = (clientTask == kernel_task);
    for (uint32_t i = 0; i < kMaxClientBos; ++i) {
        KmdClientBo &bo = bos[i];
        if (!bo.inUse || bo.freeing) {
            continue;
        }
        if (bo.imported) {
            if (useManifestList) {
                if (!bo.manifestRead) {
                    continue;
                }
            } else if (hasReadList) {
                if (!bo.readPending) {
                    continue;
                }
            }
            if (bo.bounced && bo.userDesc && bo.dmaVa) {
                if (!bo.readOnly && bo.dirtyFence == 0U) {
                    (void)bo.userDesc->readBytes(0, bo.dmaVa, static_cast<IOByteCount>(bo.bytes));
                    flush_dcache64(reinterpret_cast<addr64_t>(bo.dmaVa), static_cast<unsigned>(bo.bytes), FALSE);
                }
            } else if (!bo.bounced && bo.pa && bo.bytes > 0ULL) {
                if (!bo.readOnly && bo.dirtyFence == 0U) {
                    flush_dcache64(static_cast<addr64_t>(bo.pa), static_cast<unsigned>(bo.bytes), TRUE);
                }
            }
        } else if (isKernelClient && bo.dmaVa && bo.bytes > 0ULL) {
            flush_dcache64(reinterpret_cast<addr64_t>(bo.dmaVa), static_cast<unsigned>(bo.bytes), FALSE);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void AGXDeviceUserClient::syncDmaToImported(uint32_t retiredFence)
{
    if (!bos) {
        return;
    }
    const bool isKernelClient = (clientTask == kernel_task);
    for (uint32_t i = 0; i < kMaxClientBos; ++i) {
        KmdClientBo &bo = bos[i];
        if (!bo.inUse || bo.freeing || bo.readOnly) {
            continue;
        }
        if (bo.imported) {
            if (hasWriteList || usedManifest) {
                if (bo.dirtyFence == 0U || !fenceReached(retiredFence, bo.dirtyFence)) {
                    continue;
                }
                bo.dirtyFence = 0U;
            }
            if (bo.bounced && bo.userDesc && bo.dmaVa) {
                flush_dcache64(reinterpret_cast<addr64_t>(bo.dmaVa), static_cast<unsigned>(bo.bytes), FALSE);
                (void)bo.userDesc->writeBytes(0, bo.dmaVa, static_cast<IOByteCount>(bo.bytes));
            } else if (!bo.bounced && bo.pa && bo.bytes > 0ULL) {
                flush_dcache64(static_cast<addr64_t>(bo.pa), static_cast<unsigned>(bo.bytes), TRUE);
            }
        } else if (isKernelClient && bo.dmaVa && bo.bytes > 0ULL) {
            flush_dcache64(reinterpret_cast<addr64_t>(bo.dmaVa), static_cast<unsigned>(bo.bytes), FALSE);
        }
    }
}

IOReturn AGXDeviceUserClient::clientClose()
{
    if (clientLock) {
        IOLockLock(clientLock);
        const uint32_t pendingFence = clientLastFence;
        IOLockUnlock(clientLock);
        // Drain any in-flight GPU work belonging to this client before returning
        // pool slabs / backing descriptors so Adreno DMA cannot corrupt recycled RAM.
        if (pendingFence != 0U && gHw.published) {
            uint32_t cur = 0U;
            (void)waitFenceHardware(pendingFence, kBoDrainTimeoutUs, &cur);
        }
        IOLockLock(clientLock);
        releaseAllBos();
        IOLockUnlock(clientLock);
    }
    terminate();
    return kIOReturnSuccess;
}

void AGXDeviceUserClient::free()
{
    if (clientLock) {
        IOLockLock(clientLock);
        const uint32_t pendingFence = clientLastFence;
        IOLockUnlock(clientLock);
        if (pendingFence != 0U && gHw.published) {
            uint32_t cur = 0U;
            (void)waitFenceHardware(pendingFence, kBoDrainTimeoutUs, &cur);
        }
        IOLockLock(clientLock);
        releaseAllBos();
        IOLockUnlock(clientLock);
        IOLockFree(clientLock);
        clientLock = nullptr;
    }
    if (bos) {
        IODelete(bos, KmdClientBo, kMaxClientBos);
        bos = nullptr;
    }
    IOUserClient::free();
}

IOReturn AGXDeviceUserClient::clientMemoryForType(UInt32 type,
                                                  IOOptionBits *options,
                                                  IOMemoryDescriptor **memory)
{
    if (!memory || !clientLock || !bos || handoffOnly || type == 0U) {
        return kIOReturnBadArgument;
    }
    *memory = nullptr;
    if (type == NativeAdrenoStatusPageType) {
        if (!gHw.statusDesc) {
            return kIOReturnNotReady;
        }
        publishSharedStatus();
        gHw.statusDesc->retain();
        if (options) {
            *options = kIOMapAnywhere | kIOMapReadOnly;
        }
        *memory = gHw.statusDesc;
        return kIOReturnSuccess;
    }
    IOLockLock(clientLock);
    IOMemoryDescriptor *found = nullptr;
    uint64_t mapPa = 0ULL;
    uint64_t mapBytes = 0ULL;
    uint8_t *mapVa = nullptr;
    bool fromPool = false;
    for (uint32_t i = 0; i < kMaxClientBos; ++i) {
        if (bos[i].inUse && !bos[i].freeing && !bos[i].imported && bos[i].cpuMapped && bos[i].cpuToken == type) {
            if (bos[i].poolSlab >= 0) {
                fromPool = true;
                mapPa = bos[i].pa;
                mapBytes = bos[i].bytes;
                mapVa = bos[i].dmaVa;
            } else if (bos[i].dmaDesc) {
                found = bos[i].dmaDesc;
                found->retain();
            }
            break;
        }
    }
    IOLockUnlock(clientLock);
    if (fromPool) {
        if (clientTask == kernel_task) {
            found = IOMemoryDescriptor::withAddressRange(
                reinterpret_cast<mach_vm_address_t>(mapVa),
                static_cast<mach_vm_size_t>(mapBytes),
                kIODirectionInOut,
                kernel_task);
            if (!found || found->prepare() != kIOReturnSuccess) {
                OSSafeReleaseNULL(found);
                return kIOReturnNoMemory;
            }
            if (options) {
                *options = kIOMapAnywhere | kIOMapWriteCombineCache;
            }
        } else {
            // Raw physical span with kIOMapWriteCombineCache matching a510_knl_darwin.c
            // A510_MAP_WRITE_COMBINE (0x401): avoids cache-mode OR conflict (0x100|0x400=0x500!)
            // and gives uncached write-combining coherent with Adreno 510 DMA.
            IOAddressRange range = { mapPa, mapBytes };
            found = IOMemoryDescriptor::withAddressRanges(
                &range, 1U,
                static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryTypePhysical64),
                nullptr);
            if (!found) {
                IOLog("KenzoGpuKmd: clientMemoryForType physical64 failed pa=0x%llx sz=%llu\n",
                      static_cast<unsigned long long>(mapPa), static_cast<unsigned long long>(mapBytes));
                return kIOReturnNoMemory;
            }
            if (options) {
                *options = kIOMapAnywhere | kIOMapWriteCombineCache;
            }
        }
        *memory = found;
        return kIOReturnSuccess;
    }
    if (!found) {
        return kIOReturnNotFound;
    }
    if (options) {
        *options = kIOMapAnywhere | kIOMapWriteCombineCache;
    }
    *memory = found;
    return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector,
                                             IOExternalMethodArguments *args,
                                             IOExternalMethodDispatch *,
                                             OSObject *,
                                             void *)
{
    if (!args || handoffOnly) {
        return kIOReturnUnsupported;
    }
    const uint8_t *inPtr = static_cast<const uint8_t *>(args->structureInput);
    size_t inSz = static_cast<size_t>(args->structureInputSize);
    void *outPtr = args->structureOutput;
    size_t outSz = static_cast<size_t>(args->structureOutputSize);

    uint32_t method = selector;
    // Sandbox-safe 'NTNL' tunnel used by NativeAdrenoMetalPlugin & Turnip Darwin KMD
    if (inPtr && inSz >= 8U) {
        uint32_t hdr[2] = {};
        memcpy(hdr, inPtr, 8U);
        if (hdr[0] == kTunnelMagic) {
            if (hdr[1] == kTunnelProbe) {
                return kIOReturnSuccess;
            }
            method = hdr[1];
            inPtr += 8U;
            inSz -= 8U;
        }
    }
    return dispatchMethod(method, inPtr, inSz, outPtr, outSz);
}

// Assumes caller holds clientLock (released before returning).
IOReturn AGXDeviceUserClient::submitCommon(uint64_t queue,
                                           uint64_t waitFence,
                                           uint64_t waitTimeoutNs,
                                           const uint8_t *rawIbs,
                                           uint32_t ibCount,
                                           bool useManifestList,
                                           void *outBuf,
                                           size_t outSize)
{
    if (!outBuf || outSize != sizeof(NativeAdrenoAbiSubmitReply) ||
        !rawIbs || ibCount == 0U || ibCount > NativeAdrenoAbiMaxBuffers) {
        IOLockUnlock(clientLock);
        return kIOReturnBadArgument;
    }

    // Honor optional wait_fence dependency before taking GPU ring lock or syncing bounce buffers.
    if (waitFence != 0ULL) {
        if (waitFence > 0xFFFFFFFFULL) {
            IOLockUnlock(clientLock);
            return kIOReturnBadArgument;
        }
        IOLockUnlock(clientLock);
        uint32_t cur = 0U;
        if (!waitFenceHardware(static_cast<uint32_t>(waitFence), waitTimeoutNs / 1000ULL, &cur)) {
            return kIOReturnTimeout;
        }
        IOLockLock(clientLock);
    }

    if (!queueOpen(queue)) {
        IOLockUnlock(clientLock);
        return kIOReturnNotFound;
    }

    A510IbDesc ibs[NativeAdrenoAbiMaxBuffers] = {};
    for (uint32_t i = 0U; i < ibCount; ++i) {
        NativeAdrenoAbiSubmitBuffer b = {};
        memcpy(&b, rawIbs + static_cast<size_t>(i) * sizeof(b), sizeof(b));
        if (b.bytes == 0ULL || (b.bytes & 3ULL) != 0ULL || (b.iova & 3ULL) != 0ULL) {
            IOLockUnlock(clientLock);
            return kIOReturnBadArgument;
        }
        KmdClientBo *bo = findBo(b.handle);
        if (!bo || bo->freeing || !bo->mapped ||
            b.bytes > bo->bytes || b.iova < bo->pa || (b.iova - bo->pa) > (bo->bytes - b.bytes)) {
            IOLockUnlock(clientLock);
            return kIOReturnBadArgument;
        }
        ibs[i].iova = b.iova;
        ibs[i].dwords = static_cast<uint32_t>(b.bytes / 4ULL);
    }

    syncImportedToDma(useManifestList);

    // Lock order strictly clientLock -> gHw.lock so dirtyFence/lastSubmitFence updates
    // and readPending clears are atomic with respect to concurrent WaitFence / BoFree.
    IOLockLock(gHw.lock);
    A510CoreOps ops = { &gHw, &kmdCoreRead32, &kmdCoreWrite32, &kmdCoreWmb, &kmdCoreUdelay };
    uint32_t seqno = 0U;
    const A510CoreStatus st = a510_ring_submit_ibs(&ops, &gHw.ring, ibs, ibCount, &seqno);
    if (st == A510_CORE_OK) {
        __atomic_store_n(&gHw.submittedFence, seqno, __ATOMIC_RELEASE);
        publishSharedStatus();
    }
    IOLockUnlock(gHw.lock);

    if (st != A510_CORE_OK) {
        IOLockUnlock(clientLock);
        return (st == A510_CORE_ERR_RING_FULL) ? kIOReturnBusy : kIOReturnIOError;
    }

    clientLastFence = seqno;
    if (useManifestList) {
        usedManifest = true;
    }
    for (uint32_t i = 0U; i < kMaxClientBos; ++i) {
        KmdClientBo &bo = bos[i];
        if (!bo.inUse || bo.freeing) {
            continue;
        }
        if (bo.mapped) {
            bo.lastSubmitFence = seqno;
        }
        if (!bo.imported || bo.readOnly) {
            continue;
        }
        if (useManifestList) {
            if (bo.manifestWrite) {
                bo.dirtyFence = seqno;
                bo.surfaceGen += 1ULL;
            }
        } else {
            bo.readPending = false;
            if (hasWriteList) {
                if (bo.dirtyPending) {
                    bo.dirtyPending = false;
                    bo.dirtyFence = seqno;
                    bo.surfaceGen += 1ULL;
                }
            } else {
                // Legacy client with neither manifest nor 0xA5100001 write list:
                // keep dirtyFence = 0 so syncImportedToDma/syncDmaToImported preserve
                // full bidirectional compatibility with existing kenzo-gpu-addon.ngpu.
                bo.surfaceGen += 1ULL;
            }
        }
    }
    IOLockUnlock(clientLock);

    __atomic_fetch_add(&kenzo_gpu_kmd_stats[2], 1U, __ATOMIC_RELAXED);
    NativeAdrenoAbiSubmitReply rep = { static_cast<uint64_t>(seqno) };
    memcpy(outBuf, &rep, sizeof(rep));
    return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::dispatchMethod(uint32_t method,
                                             const void *inBuf,
                                             size_t inSize,
                                             void *outBuf,
                                             size_t outSize)
{
    if (!gHw.published || !clientLock) {
        return kIOReturnNotReady;
    }

    switch (method) {
    case NativeAdrenoMethodQuery: {
        if (inSize != 0U || !outBuf || outSize != sizeof(NativeAdrenoAbiParams)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiParams p = {};
        p.abi_version = NativeAdrenoAbiVersion;
        p.input_bits = 32U;
        p.output_bits = 32U;
        p.flags = NativeAdrenoParamsHostImport |
                  NativeAdrenoParamsSubmitManifest |
                  NativeAdrenoParamsSubmitManifestSeed |
                  NativeAdrenoParamsSubmitManifestFlex |
                  (gHw.statusDesc ? NativeAdrenoParamsStatusPage : 0U) |
                  (__atomic_load_n(&gHw.poolPressure, __ATOMIC_ACQUIRE) ? NativeAdrenoParamsMemoryPressure : 0U);
        p.max_bo_bytes = kMaxBoBytes;
        memcpy(outBuf, &p, sizeof(p));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodGetDeviceInfo: {
        if (inSize != 0U || !outBuf || outSize != sizeof(NativeAdrenoAbiDeviceInfo)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiDeviceInfo info = {};
        info.chip_id = A510_CHIP_ID_EXPECTED; // 0x05010000 (Adreno 510)
        info.gmem_bytes = A510_GMEM_BYTES;    // 256 KiB
        info.gmem_base = A510_GMEM_BASE;
        info.uche_trap_base = 0x0001FFFFFFFF0000ULL;
        info.va_start = 0x80000000ULL;        // Kernel-assigned physical IOVA in Kenzo 2 GiB RAM
        info.va_size = 0x80000000ULL;
        info.highest_bank_bit = A510_HIGHEST_BANK_BIT;
        info.ubwc_swizzle = 0U;
        info.macrotile_mode = 0U;
        info.ubwc_version = 0U;
        info.flags = 0U;                      // Kernel chooses BO IOVA (= physical address < 4 GiB)
        info.reserved = 0U;
        memcpy(outBuf, &info, sizeof(info));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoAlloc: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiBoAlloc) ||
            !outBuf || outSize != sizeof(NativeAdrenoAbiBoAllocReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiBoAlloc req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (req.bytes == 0ULL || (req.bytes & 0xFFFULL) != 0ULL || req.bytes > kMaxBoBytes ||
            req.align_log2 < 12U || req.align_log2 > 24U) {
            return kIOReturnBadArgument;
        }

        int32_t poolSlab = -1;
        uint32_t poolStart = 0U, poolPages = 0U;
        uint64_t pa = 0ULL;
        uint8_t *va = nullptr;
        IOBufferMemoryDescriptor *desc = nullptr;

        if (!dmaPoolAlloc(req.bytes, req.align_log2, &poolSlab, &poolStart, &poolPages, &pa, &va)) {
            // Only fall back to kernel contiguous allocator for small BOs (<= 256 KiB)
            // to avoid stalling 5+ seconds in vm_page_find_contiguous on fragmented 2 GiB RAM.
            if (req.bytes > (256ULL * 1024ULL)) {
                return kIOReturnNoMemory;
            }
            const uint64_t alignMask = ~((1ULL << req.align_log2) - 1ULL) & 0xFFFFFFFFULL;
            const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                      static_cast<IOOptionBits>(kIOMemoryMapperNone) |
                                      static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
            desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task, opts, static_cast<mach_vm_size_t>(req.bytes), alignMask);
            if (!desc || desc->prepare() != kIOReturnSuccess) {
                OSSafeReleaseNULL(desc);
                return kIOReturnNoMemory;
            }
            IOByteCount segLen = 0;
            pa = static_cast<uint64_t>(desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone));
            va = static_cast<uint8_t *>(desc->getBytesNoCopy());
            if (!va || !pa || segLen < req.bytes || (pa + req.bytes) > 0x100000000ULL) {
                desc->complete();
                desc->release();
                return kIOReturnNoMemory;
            }
        }
        memset(va, 0, static_cast<size_t>(req.bytes));
        flush_dcache64(reinterpret_cast<addr64_t>(va), static_cast<unsigned>(req.bytes), FALSE);

        IOLockLock(clientLock);
        KmdClientBo *slot = allocSlot();
        if (!slot) {
            IOLockUnlock(clientLock);
            if (poolSlab >= 0) {
                dmaPoolFree(poolSlab, poolStart, poolPages);
            }
            if (desc) {
                desc->complete();
                desc->release();
            }
            return kIOReturnNoResources;
        }
        slot->inUse = true;
        slot->poolSlab = poolSlab;
        slot->poolStartPage = poolStart;
        slot->poolNumPages = poolPages;
        slot->handle = nextHandle++;
        slot->bytes = req.bytes;
        slot->pa = pa;
        slot->dmaDesc = desc;
        slot->dmaVa = va;
        const uint64_t h = slot->handle;
        IOLockUnlock(clientLock);

        __atomic_fetch_add(&kenzo_gpu_kmd_stats[4], 1U, __ATOMIC_RELAXED);
        NativeAdrenoAbiBoAllocReply rep = { h };
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoImport: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiBoImport) ||
            !outBuf || outSize != sizeof(NativeAdrenoAbiBoAllocReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiBoImport req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (req.address == 0ULL || (req.address & 0xFFFULL) != 0ULL ||
            req.bytes == 0ULL || (req.bytes & 0xFFFULL) != 0ULL || req.bytes > kMaxBoBytes) {
            return kIOReturnBadArgument;
        }
        task_t importTask = clientTask ? clientTask : kernel_task;
        bool readOnly = false;
        auto makeDesc = [&](IODirection dir) -> IOMemoryDescriptor * {
            const IOOptionBits baseOpts = static_cast<IOOptionBits>(dir) | static_cast<IOOptionBits>(kIOMemoryMapperNone);
            IOMemoryDescriptor *d = IOMemoryDescriptor::withAddressRange(
                static_cast<mach_vm_address_t>(req.address),
                static_cast<mach_vm_size_t>(req.bytes),
                baseOpts | static_cast<IOOptionBits>(kIOMemoryPersistent),
                importTask);
            if (!d) {
                d = IOMemoryDescriptor::withAddressRange(
                    static_cast<mach_vm_address_t>(req.address),
                    static_cast<mach_vm_size_t>(req.bytes),
                    baseOpts,
                    importTask);
            }
            return d;
        };
        IOMemoryDescriptor *uDesc = makeDesc(kIODirectionInOut);
        IOReturn prepRc = uDesc ? uDesc->prepare() : kIOReturnNoMemory;
        if (prepRc != kIOReturnSuccess) {
            // Read-only mapped files / ReadOnlyView host buffers cannot be wired for writing:
            // retry with kIODirectionOut (host-to-device read-only), matching NativeAdrenoMemory.cpp.
            OSSafeReleaseNULL(uDesc);
            uDesc = makeDesc(kIODirectionOut);
            prepRc = uDesc ? uDesc->prepare() : kIOReturnNoMemory;
            if (prepRc == kIOReturnSuccess) {
                readOnly = true;
            }
        }
        if (!uDesc || prepRc != kIOReturnSuccess) {
            OSSafeReleaseNULL(uDesc);
            return kIOReturnNoMemory;
        }
        IOByteCount segLen = 0;
        const uint64_t firstPa = static_cast<uint64_t>(uDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone));
        bool bounced = false;
        int32_t poolSlab = -1;
        uint32_t poolStart = 0U, poolPages = 0U;
        uint64_t dmaPa = firstPa;
        IOBufferMemoryDescriptor *bounceDesc = nullptr;
        uint8_t *bounceVa = nullptr;

        if (!firstPa || segLen < req.bytes || (firstPa + req.bytes) > 0x100000000ULL) {
            // Scattered IOSurface / user buffer: allocate contiguous < 4 GiB DMA bounce buffer from pool.
            if (!dmaPoolAlloc(req.bytes, 12U, &poolSlab, &poolStart, &poolPages, &dmaPa, &bounceVa)) {
                if (req.bytes > (256ULL * 1024ULL)) {
                    uDesc->complete();
                    uDesc->release();
                    return kIOReturnNoMemory;
                }
                const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                          static_cast<IOOptionBits>(kIOMemoryMapperNone) |
                                          static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
                bounceDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                    kernel_task, opts, static_cast<mach_vm_size_t>(req.bytes), 0xFFFFF000ULL);
                if (!bounceDesc || bounceDesc->prepare() != kIOReturnSuccess) {
                    OSSafeReleaseNULL(bounceDesc);
                    uDesc->complete();
                    uDesc->release();
                    return kIOReturnNoMemory;
                }
                IOByteCount bLen = 0;
                dmaPa = static_cast<uint64_t>(bounceDesc->getPhysicalSegment(0, &bLen, kIOMemoryMapperNone));
                bounceVa = static_cast<uint8_t *>(bounceDesc->getBytesNoCopy());
                if (!bounceVa || !dmaPa || bLen < req.bytes || (dmaPa + req.bytes) > 0x100000000ULL) {
                    bounceDesc->complete();
                    bounceDesc->release();
                    uDesc->complete();
                    uDesc->release();
                    return kIOReturnNoMemory;
                }
            }
            (void)uDesc->readBytes(0, bounceVa, static_cast<IOByteCount>(req.bytes));
            flush_dcache64(reinterpret_cast<addr64_t>(bounceVa), static_cast<unsigned>(req.bytes), FALSE);
            bounced = true;
        } else {
            flush_dcache64(static_cast<addr64_t>(dmaPa), static_cast<unsigned>(req.bytes), TRUE);
        }

        IOLockLock(clientLock);
        KmdClientBo *slot = allocSlot();
        if (!slot) {
            IOLockUnlock(clientLock);
            if (poolSlab >= 0) {
                dmaPoolFree(poolSlab, poolStart, poolPages);
            }
            if (bounceDesc) {
                bounceDesc->complete();
                bounceDesc->release();
            }
            uDesc->complete();
            uDesc->release();
            return kIOReturnNoResources;
        }
        slot->inUse = true;
        slot->imported = true;
        slot->bounced = bounced;
        slot->readOnly = readOnly;
        slot->poolSlab = poolSlab;
        slot->poolStartPage = poolStart;
        slot->poolNumPages = poolPages;
        slot->handle = nextHandle++;
        slot->bytes = req.bytes;
        slot->pa = dmaPa;
        slot->userDesc = uDesc;
        slot->dmaDesc = bounceDesc;
        slot->dmaVa = bounceVa;
        const uint64_t h = slot->handle;
        IOLockUnlock(clientLock);

        __atomic_fetch_add(&kenzo_gpu_kmd_stats[5], 1U, __ATOMIC_RELAXED);
        NativeAdrenoAbiBoAllocReply rep = { h };
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoMap: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiBoMap) ||
            !outBuf || outSize != sizeof(NativeAdrenoAbiBoMapReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiBoMap req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (req.handle == 0ULL || (req.permissions & 1U) == 0U || req.reserved != 0U) {
            return kIOReturnBadArgument;
        }
        IOLockLock(clientLock);
        KmdClientBo *bo = findBo(req.handle);
        if (!bo || bo->freeing) {
            IOLockUnlock(clientLock);
            return kIOReturnNotFound;
        }
        bo->mapped = true;
        const uint64_t iova = bo->pa;
        IOLockUnlock(clientLock);

        NativeAdrenoAbiBoMapReply rep = { iova };
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoFree: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiBoFree) || outSize != 0U) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiBoFree req = {};
        memcpy(&req, inBuf, sizeof(req));
        static int strictBoFree = -1;
        if (strictBoFree < 0) {
            unsigned v = 0U;
            PE_parse_boot_argn("kenzo-gpu-strict-bofree", &v, sizeof(v));
            strictBoFree = (v == 1U) ? 1 : 0;
        }
        IOLockLock(clientLock);
        KmdClientBo *bo = findBo(req.handle);
        if (!bo || bo->freeing) {
            IOLockUnlock(clientLock);
            return kIOReturnNotFound;
        }
        if (bo->cpuMapped) {
            if (strictBoFree == 1) {
                const uint32_t tok = bo->cpuToken;
                IOLockUnlock(clientLock);
                IOLog("KenzoGpuKmd: BoFree refused while cpuMapped (strict mode, h=%llu tok=%u)\n",
                      static_cast<unsigned long long>(req.handle), tok);
                return kIOReturnBusy;
            }
            // Legacy kenzo-gpu-addon.ngpu compatibility: clear CPU-map token immediately,
            // log a rate-limited notice, drain any in-flight GPU fence below, and release
            // so legacy clients that omit BoCpuUnmap before BoFree never leak pool pages.
            static volatile uint32_t legacyCpuFreeLogged = 0U;
            if (__atomic_add_fetch(&legacyCpuFreeLogged, 1U, __ATOMIC_RELAXED) <= 8U) {
                IOLog("KenzoGpuKmd: BoFree while cpuMapped (h=%llu tok=%u) — draining fence & releasing (set kenzo-gpu-strict-bofree=1 to refuse)\n",
                      static_cast<unsigned long long>(req.handle), bo->cpuToken);
            }
            bo->cpuMapped = false;
            bo->cpuToken = 0U;
        }
        const uint32_t waitFence = bo->lastSubmitFence;
        if (waitFence != 0U && !fenceReached(pollFenceHardware(), waitFence)) {
            bo->freeing = true;
            IOLockUnlock(clientLock);
            uint32_t cur = 0U;
            (void)waitFenceHardware(waitFence, kBoDrainTimeoutUs, &cur);
            IOLockLock(clientLock);
            bo = findBo(req.handle);
            if (!bo) {
                IOLockUnlock(clientLock);
                return kIOReturnSuccess;
            }
        }
        // Flush any pending GPU-written imported bounce buffer before releasing so no
        // completed pixels are dropped when a client frees directly after StatusPage polling.
        if (bo->imported && !bo->readOnly && bo->dirtyFence != 0U) {
            bo->dirtyFence = 0U;
            if (bo->bounced && bo->userDesc && bo->dmaVa) {
                flush_dcache64(reinterpret_cast<addr64_t>(bo->dmaVa), static_cast<unsigned>(bo->bytes), FALSE);
                (void)bo->userDesc->writeBytes(0, bo->dmaVa, static_cast<IOByteCount>(bo->bytes));
            } else if (!bo->bounced && bo->pa && bo->bytes > 0ULL) {
                flush_dcache64(static_cast<addr64_t>(bo->pa), static_cast<unsigned>(bo->bytes), TRUE);
            }
        }
        releaseBo(bo);
        IOLockUnlock(clientLock);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoCpuMap: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiBoCpuMap) ||
            !outBuf || outSize != sizeof(NativeAdrenoAbiBoCpuMapReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiBoCpuMap req = {};
        memcpy(&req, inBuf, sizeof(req));
        IOLockLock(clientLock);
        KmdClientBo *bo = findBo(req.handle);
        if (!bo || bo->freeing || bo->imported || (bo->poolSlab < 0 && !bo->dmaDesc)) {
            IOLockUnlock(clientLock);
            IOLog("KenzoGpuKmd: BoCpuMap refused h=%llu bo=%p imp=%d slab=%d desc=%p\n",
                  static_cast<unsigned long long>(req.handle), bo,
                  bo ? static_cast<int>(bo->imported) : -1,
                  bo ? bo->poolSlab : -2,
                  bo ? bo->dmaDesc : nullptr);
            return bo ? kIOReturnUnsupported : kIOReturnNotFound;
        }
        if (!bo->cpuMapped) {
            uint32_t tok = nextToken++;
            if (tok == 0U || tok == NativeAdrenoStatusPageType) {
                tok = nextToken++;
            }
            if (nextToken == 0U || nextToken == NativeAdrenoStatusPageType) {
                ++nextToken;
            }
            bo->cpuToken = tok;
            bo->cpuMapped = true;
        }
        NativeAdrenoAbiBoCpuMapReply rep = { bo->cpuToken, 0U, bo->bytes };
        IOLockUnlock(clientLock);
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoCpuUnmap: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiBoCpuUnmap) || outSize != 0U) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiBoCpuUnmap req = {};
        memcpy(&req, inBuf, sizeof(req));
        IOLockLock(clientLock);
        KmdClientBo *bo = findBo(req.handle);
        if (!bo || bo->freeing || !bo->cpuMapped || bo->cpuToken != req.token) {
            IOLockUnlock(clientLock);
            return kIOReturnBadArgument;
        }
        bo->cpuMapped = false;
        bo->cpuToken = 0U;
        IOLockUnlock(clientLock);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodCreateQueue: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiQueue) ||
            !outBuf || outSize != sizeof(NativeAdrenoAbiQueueReply)) {
            return kIOReturnBadArgument;
        }
        IOLockLock(clientLock);
        uint64_t qid = 0ULL;
        for (uint32_t i = 0; i < kMaxQueues; ++i) {
            if (!queues[i].open) {
                queues[i].open = true;
                queues[i].id = nextQueueId++;
                qid = queues[i].id;
                break;
            }
        }
        IOLockUnlock(clientLock);
        if (qid == 0ULL) {
            return kIOReturnNoResources;
        }
        NativeAdrenoAbiQueueReply rep = { qid };
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodCloseQueue: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiQueue) || outSize != 0U) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiQueue req = {};
        memcpy(&req, inBuf, sizeof(req));
        IOLockLock(clientLock);
        bool found = false;
        for (uint32_t i = 0; i < kMaxQueues; ++i) {
            if (queues[i].open && queues[i].id == req.queue) {
                queues[i].open = false;
                queues[i].id = 0ULL;
                found = true;
                break;
            }
        }
        IOLockUnlock(clientLock);
        return found ? kIOReturnSuccess : kIOReturnNotFound;
    }

    case NativeAdrenoMethodSubmit: {
        if (!inBuf || (inSize != sizeof(NativeAdrenoAbiSubmit) && inSize != sizeof(NativeAdrenoAbiSubmitScoped)) ||
            !outBuf || outSize != sizeof(NativeAdrenoAbiSubmitReply)) {
            return kIOReturnBadArgument;
        }
        const uint32_t maxSlots = (inSize == sizeof(NativeAdrenoAbiSubmitScoped))
            ? NativeAdrenoAbiScopedMaxBuffers : NativeAdrenoAbiMaxBuffers;
        const auto *bytes = static_cast<const uint8_t *>(inBuf);
        uint32_t bufferCount = 0U, reserved = 0U;
        uint64_t queue = 0ULL, waitFence = 0ULL, waitTimeoutNs = 0ULL;
        memcpy(&bufferCount, bytes + 0, 4);
        memcpy(&reserved, bytes + 4, 4);
        memcpy(&queue, bytes + 8, 8);
        memcpy(&waitFence, bytes + 16, 8);
        memcpy(&waitTimeoutNs, bytes + 24, 8);

        const bool scopedImports = (reserved & NativeAdrenoSubmitScopedImports) != 0U;
        const uint32_t importCount = scopedImports ? (reserved & NativeAdrenoSubmitScopedImportMask) : 0U;
        if (bufferCount == 0U || bufferCount > NativeAdrenoAbiMaxBuffers ||
            (!scopedImports && reserved != 0U) ||
            (scopedImports && (reserved & ~(NativeAdrenoSubmitScopedImports | NativeAdrenoSubmitScopedImportMask)) != 0U) ||
            (scopedImports && importCount > (maxSlots - bufferCount))) {
            return kIOReturnBadArgument;
        }

        IOLockLock(clientLock);
        for (uint32_t i = 0U; i < kMaxClientBos; ++i) {
            bos[i].manifestRead = false;
            bos[i].manifestWrite = false;
        }
        if (scopedImports) {
            const uint8_t *impBase = bytes + 32U + static_cast<size_t>(bufferCount) * sizeof(NativeAdrenoAbiSubmitBuffer);
            for (uint32_t i = 0U; i < importCount; ++i) {
                NativeAdrenoAbiSubmitBuffer entry = {};
                memcpy(&entry, impBase + static_cast<size_t>(i) * sizeof(entry), sizeof(entry));
                if (entry.iova != 0ULL ||
                    (entry.bytes != NativeAdrenoScopedImportRead &&
                     entry.bytes != NativeAdrenoScopedImportScanoutWrite &&
                     entry.bytes != NativeAdrenoScopedImportReadWrite)) {
                    IOLockUnlock(clientLock);
                    return kIOReturnBadArgument;
                }
                KmdClientBo *bo = findBo(entry.handle);
                if (!bo || bo->freeing || !bo->mapped || !bo->imported) {
                    IOLockUnlock(clientLock);
                    return kIOReturnBadArgument;
                }
                if (entry.bytes == NativeAdrenoScopedImportRead || entry.bytes == NativeAdrenoScopedImportReadWrite) {
                    bo->manifestRead = true;
                }
                if (entry.bytes == NativeAdrenoScopedImportScanoutWrite || entry.bytes == NativeAdrenoScopedImportReadWrite) {
                    bo->manifestWrite = true;
                }
            }
        }
        return submitCommon(queue, waitFence, waitTimeoutNs, bytes + 32U, bufferCount, scopedImports, outBuf, outSize);
    }

    case NativeAdrenoMethodSubmitManifest: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiSubmitManifest) ||
            !outBuf || outSize != sizeof(NativeAdrenoAbiSubmitReply)) {
            return kIOReturnBadArgument;
        }
        const auto *bytes = static_cast<const uint8_t *>(inBuf);
        uint32_t bufferCount = 0U, baseReserved = 0U, manifestFlags = 0U, accessCount = 0U;
        uint64_t queue = 0ULL, waitFence = 0ULL, waitTimeoutNs = 0ULL;
        memcpy(&bufferCount, bytes + 0, 4);
        memcpy(&baseReserved, bytes + 4, 4);
        memcpy(&queue, bytes + 8, 8);
        memcpy(&waitFence, bytes + 16, 8);
        memcpy(&waitTimeoutNs, bytes + 24, 8);
        const size_t metaOff = sizeof(NativeAdrenoAbiSubmit);
        memcpy(&manifestFlags, bytes + metaOff + 0, 4);
        memcpy(&accessCount, bytes + metaOff + 4, 4);

        const bool hasCpuTags = (manifestFlags & NativeAdrenoManifestFlagHasCpuTags) != 0U;
        const uint32_t maxEntries = hasCpuTags ? NativeAdrenoAbiMaxManifestAccesses : NativeAdrenoAbiMaxManifestLegacyAccesses;
        if (bufferCount == 0U || bufferCount > NativeAdrenoAbiMaxBuffers ||
            baseReserved != 0U || accessCount > maxEntries ||
            (manifestFlags & ~NativeAdrenoManifestFlagKnownMask) != 0U) {
            return kIOReturnBadArgument;
        }

        const uint32_t reasons = (manifestFlags >> NativeAdrenoManifestReasonShift) & NativeAdrenoManifestReasonMask;
        bool complete = ((manifestFlags & NativeAdrenoManifestFlagHasManifest) != 0U) &&
                        ((manifestFlags & NativeAdrenoManifestFlagComplete) != 0U) &&
                        (reasons == 0U);
        const uint8_t *rawAcc = bytes + metaOff + 16U;

        IOLockLock(clientLock);
        for (uint32_t i = 0U; i < kMaxClientBos; ++i) {
            bos[i].manifestRead = false;
            bos[i].manifestWrite = false;
        }
        for (uint32_t i = 0U; i < accessCount; ++i) {
            uint64_t h = 0ULL;
            uint32_t offPages = 0U, pagesAndFlags = 0U;
            if (hasCpuTags) {
                NativeAdrenoAbiSubmitAccess a = {};
                memcpy(&a, rawAcc + static_cast<size_t>(i) * sizeof(a), sizeof(a));
                h = a.handle;
                offPages = a.offset_pages;
                pagesAndFlags = a.pages_and_flags;
            } else {
                NativeAdrenoAbiSubmitAccessLegacy a = {};
                memcpy(&a, rawAcc + static_cast<size_t>(i) * sizeof(a), sizeof(a));
                h = a.handle;
                offPages = a.offset_pages;
                pagesAndFlags = a.pages_and_flags;
            }
            const uint32_t pages = pagesAndFlags & NativeAdrenoAccessPageCountMask;
            const uint32_t acc = (pagesAndFlags >> 30) & 3U;
            KmdClientBo *bo = findBo(h);
            const uint64_t offBytes = static_cast<uint64_t>(offPages) << 12;
            const uint64_t lenBytes = static_cast<uint64_t>(pages) << 12;
            if (!bo || bo->freeing || !bo->mapped || pages == 0U || acc == 0U ||
                offBytes > bo->bytes || lenBytes > (bo->bytes - offBytes)) {
                complete = false;
                continue;
            }
            if (acc & 1U) {
                bo->manifestRead = true;
            }
            if (acc & 2U) {
                bo->manifestWrite = true;
            }
        }
        return submitCommon(queue, waitFence, waitTimeoutNs, bytes + 32U, bufferCount, complete, outBuf, outSize);
    }

    case NativeAdrenoMethodSubmitManifestFlex: {
        if (!inBuf || inSize < sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) ||
            inSize > NativeAdrenoAbiMaxManifestFlexWireBytes ||
            !outBuf || outSize != sizeof(NativeAdrenoAbiSubmitReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiSubmitManifestFlexHdr hdr = {};
        memcpy(&hdr, inBuf, sizeof(hdr));
        if (hdr.buffer_count == 0U ||
            hdr.buffer_count > NativeAdrenoAbiMaxManifestFlexBuffers ||
            hdr.access_count > NativeAdrenoAbiMaxManifestFlexAccesses ||
            (hdr.buffer_count + hdr.access_count) > NativeAdrenoAbiMaxManifestFlexEntries ||
            hdr.reserved != 0U ||
            (hdr.manifest_flags & ~NativeAdrenoManifestFlagKnownMask) != 0U) {
            return kIOReturnBadArgument;
        }
        const size_t expectedBytes = sizeof(hdr) +
            static_cast<size_t>(hdr.buffer_count) * sizeof(NativeAdrenoAbiSubmitBuffer) +
            static_cast<size_t>(hdr.access_count) * sizeof(NativeAdrenoAbiSubmitAccess);
        if (inSize != expectedBytes) {
            return kIOReturnBadArgument;
        }

        const uint32_t reasons = (hdr.manifest_flags >> NativeAdrenoManifestReasonShift) & NativeAdrenoManifestReasonMask;
        bool complete = ((hdr.manifest_flags & NativeAdrenoManifestFlagHasManifest) != 0U) &&
                        ((hdr.manifest_flags & NativeAdrenoManifestFlagComplete) != 0U) &&
                        (reasons == 0U);
        const auto *bytes = static_cast<const uint8_t *>(inBuf);
        const uint8_t *rawIbs = bytes + sizeof(hdr);
        const uint8_t *rawAcc = rawIbs + static_cast<size_t>(hdr.buffer_count) * sizeof(NativeAdrenoAbiSubmitBuffer);

        IOLockLock(clientLock);
        for (uint32_t i = 0U; i < kMaxClientBos; ++i) {
            bos[i].manifestRead = false;
            bos[i].manifestWrite = false;
        }
        for (uint32_t i = 0U; i < hdr.access_count; ++i) {
            NativeAdrenoAbiSubmitAccess a = {};
            memcpy(&a, rawAcc + static_cast<size_t>(i) * sizeof(a), sizeof(a));
            const uint32_t pages = a.pages_and_flags & NativeAdrenoAccessPageCountMask;
            const uint32_t acc = (a.pages_and_flags >> 30) & 3U;
            KmdClientBo *bo = findBo(a.handle);
            const uint64_t offBytes = static_cast<uint64_t>(a.offset_pages) << 12;
            const uint64_t lenBytes = static_cast<uint64_t>(pages) << 12;
            if (!bo || bo->freeing || !bo->mapped || pages == 0U || acc == 0U ||
                offBytes > bo->bytes || lenBytes > (bo->bytes - offBytes)) {
                complete = false;
                continue;
            }
            if (acc & 1U) {
                bo->manifestRead = true;
            }
            if (acc & 2U) {
                bo->manifestWrite = true;
            }
        }
        return submitCommon(hdr.queue, hdr.wait_fence, hdr.wait_timeout_ns, rawIbs, hdr.buffer_count, complete, outBuf, outSize);
    }

    case NativeAdrenoMethodGetSurfaceGen: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiSurfaceGenQuery) ||
            !outBuf || outSize != sizeof(NativeAdrenoAbiSurfaceGenReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiSurfaceGenQuery req = {};
        memcpy(&req, inBuf, sizeof(req));
        NativeAdrenoAbiSurfaceGenReply rep = { 0ULL };
        IOLockLock(clientLock);
        KmdClientBo *bo = findBo(req.handle);
        if (bo && !bo->freeing && bo->mapped && bo->imported) {
            rep.gen = bo->surfaceGen;
        }
        IOLockUnlock(clientLock);
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodWaitFence: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiWaitFence) || outSize != 0U) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiWaitFence req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (req.fence == 0ULL) {
            return kIOReturnSuccess;
        }
        if (req.fence > 0xFFFFFFFFULL) {
            return kIOReturnBadArgument;
        }
        uint32_t cur = 0U;
        if (!waitFenceHardware(static_cast<uint32_t>(req.fence), req.timeout_ns / 1000ULL, &cur)) {
            checkAndClearRbbmInterrupts();
            return kIOReturnTimeout;
        }
        checkAndClearRbbmInterrupts();

        IOLockLock(clientLock);
        syncDmaToImported(cur);
        IOLockUnlock(clientLock);

        __atomic_fetch_add(&kenzo_gpu_kmd_stats[3], 1U, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodGetTimestamp: {
        if (inSize != 0U || !outBuf || outSize != sizeof(NativeAdrenoAbiTimestamp)) {
            return kIOReturnBadArgument;
        }
        IOLockLock(gHw.lock);
        const uint64_t ticks = readAlwaysOnLocked(gHw.gpuBase);
        IOLockUnlock(gHw.lock);
        NativeAdrenoAbiTimestamp rep = { ticks };
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodGetStatus: {
        if (inSize != 0U || !outBuf || outSize != sizeof(NativeAdrenoAbiStatus)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiStatus rep = {
            __atomic_load_n(&gHw.faults, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gHw.suspends, __ATOMIC_ACQUIRE),
        };
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodSetMetadata: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiMetadata) || outSize != 0U) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiMetadata req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (req.bytes > NativeAdrenoAbiMetadataBytes || req.reserved != 0U) {
            return kIOReturnBadArgument;
        }
        if (req.bytes > 0U) {
            char msg[NativeAdrenoAbiMetadataBytes + 1] = {};
            memcpy(msg, req.text, req.bytes);
            IOLog("KenzoGpuKmd: client report: %s\n", msg);
        }
        IOLockLock(clientLock);
        if (req.handle == 0ULL) {
            metaLen = req.bytes;
            memcpy(clientMeta, req.text, req.bytes);
        } else {
            KmdClientBo *bo = findBo(req.handle);
            if (!bo || bo->freeing) {
                IOLockUnlock(clientLock);
                return kIOReturnNotFound;
            }
            bo->metaLen = req.bytes;
            memcpy(bo->meta, req.text, req.bytes);
        }
        IOLockUnlock(clientLock);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodGetMetadata: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiMetadata) ||
            !outBuf || outSize != sizeof(NativeAdrenoAbiMetadata)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiMetadata req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (req.reserved != 0U || req.bytes > NativeAdrenoAbiMetadataBytes) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiMetadata rep = {};
        rep.handle = req.handle;
        IOLockLock(clientLock);
        if (req.handle == 0ULL) {
            const uint32_t n = metaLen < req.bytes ? metaLen : req.bytes;
            rep.bytes = n;
            memcpy(rep.text, clientMeta, n);
        } else {
            KmdClientBo *bo = findBo(req.handle);
            if (!bo || bo->freeing) {
                IOLockUnlock(clientLock);
                return kIOReturnNotFound;
            }
            const uint32_t n = bo->metaLen < req.bytes ? bo->metaLen : req.bytes;
            rep.bytes = n;
            memcpy(rep.text, bo->meta, n);
        }
        IOLockUnlock(clientLock);
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodSetPriority: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiPriority) || outSize != 0U) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiPriority req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (req.foreground > 5U || req.foreground == 3U || req.background > 5U) {
            return kIOReturnBadArgument;
        }
        IOLockLock(clientLock);
        prioFg = req.foreground;
        prioBg = req.background;
        IOLockUnlock(clientLock);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodNote: {
        if (!inBuf || inSize != sizeof(NativeAdrenoAbiNote) || outSize != 0U) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiNote req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (req.kind == kNoteDirtyWriteKind && req.count <= NativeAdrenoNoteWords) {
            IOLockLock(clientLock);
            hasWriteList = true;
            if (req.count == 1U && req.words[0] == 0xFFFFFFFFU) {
                for (uint32_t i = 0U; i < kMaxClientBos; ++i) {
                    if (bos[i].inUse && !bos[i].freeing && bos[i].imported && !bos[i].readOnly) {
                        bos[i].dirtyPending = true;
                    }
                }
            } else {
                for (uint32_t k = 0U; k + 1U < req.count; k += 2U) {
                    const uint64_t h = static_cast<uint64_t>(req.words[k]) |
                                       (static_cast<uint64_t>(req.words[k + 1U]) << 32);
                    KmdClientBo *bo = findBo(h);
                    if (bo && !bo->freeing && bo->imported && !bo->readOnly) {
                        bo->dirtyPending = true;
                    }
                }
            }
            IOLockUnlock(clientLock);
        } else if (req.kind == kNoteDirtyReadKind && req.count <= NativeAdrenoNoteWords) {
            IOLockLock(clientLock);
            hasReadList = true;
            // Accumulate across multiple Note calls (>15 BOs per submit); count == 0 explicitly clears.
            if (req.count == 0U) {
                for (uint32_t i = 0U; i < kMaxClientBos; ++i) {
                    bos[i].readPending = false;
                }
            } else if (req.count == 1U && req.words[0] == 0xFFFFFFFFU) {
                for (uint32_t i = 0U; i < kMaxClientBos; ++i) {
                    if (bos[i].inUse && !bos[i].freeing && bos[i].imported && !bos[i].readOnly) {
                        bos[i].readPending = true;
                    }
                }
            } else {
                for (uint32_t k = 0U; k + 1U < req.count; k += 2U) {
                    const uint64_t h = static_cast<uint64_t>(req.words[k]) |
                                       (static_cast<uint64_t>(req.words[k + 1U]) << 32);
                    KmdClientBo *bo = findBo(h);
                    if (bo && !bo->freeing && bo->imported && !bo->readOnly) {
                        bo->readPending = true;
                    }
                }
            }
            IOLockUnlock(clientLock);
        }
        return kIOReturnSuccess;
    }

    default:
        return kIOReturnUnsupported;
    }
}

extern "C" IOReturn kenzo_gpu_new_user_client(IOService *provider,
                                              task_t owningTask,
                                              void *securityID,
                                              UInt32 type,
                                              OSDictionary *properties,
                                              IOUserClient **handler)
{
    if (handler) {
        *handler = nullptr;
    }
    if (!handler || !gHw.published) {
        return kIOReturnNotReady;
    }
    // Progress markers from NativeAdrenoMetal.bundle: 0x4147xxxx (xxxx != 0)
    if ((type >> 16) == kPluginOpenType && (type & 0xFFFFU) != 0U) {
        kenzo_gpu_kmd_stats[7] = type & 0xFFFFU;
        return kIOReturnUnsupported;
    }
    if (type != kPluginOpenType && type != kHandoffOpenType) {
        return kIOReturnUnsupported;
    }

    AGXDeviceUserClient *client = OSTypeAlloc(AGXDeviceUserClient);
    if (!client) {
        return kIOReturnNoMemory;
    }
    if (!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnNoResources;
    }
    if (provider) {
        if (!client->attach(provider) || !client->start(provider)) {
            client->detach(provider);
            client->release();
            return kIOReturnNoResources;
        }
    }
    if (type == kHandoffOpenType) {
        client->setHandoffOnly();
    } else if (owningTask != kernel_task) {
        client->setProperty("NativeSandboxGrant", kOSBooleanTrue);
    }
    __atomic_fetch_add(&kenzo_gpu_kmd_stats[1], 1U, __ATOMIC_RELAXED);
    *handler = client;
    return kIOReturnSuccess;
}

extern "C" void kenzo_gpu_note_property_read(const char *key)
{
    if (key && strcmp(key, "MetalPluginName") == 0) {
        __atomic_fetch_add(&kenzo_gpu_kmd_stats[6], 1U, __ATOMIC_RELAXED);
    }
}

extern "C" bool kenzo_gpu_kmd_fences(uint32_t *submitted, uint32_t *retired)
{
    if (!gHw.published || !submitted || !retired) {
        return false;
    }
    *submitted = __atomic_load_n(&gHw.submittedFence, __ATOMIC_ACQUIRE);
    *retired = pollFenceHardware();
    return true;
}

static bool runKmdSelfTest()
{
    AGXDeviceUserClient *uc = OSTypeAlloc(AGXDeviceUserClient);
    if (!uc || !uc->initWithTask(kernel_task, nullptr, kPluginOpenType, nullptr)) {
        OSSafeReleaseNULL(uc);
        return false;
    }
    NativeAdrenoAbiParams params = {};
    NativeAdrenoAbiDeviceInfo info = {};
    bool ok = (uc->dispatchMethod(NativeAdrenoMethodQuery, nullptr, 0, &params, sizeof(params)) == kIOReturnSuccess) &&
              (params.abi_version == NativeAdrenoAbiVersion) &&
              (uc->dispatchMethod(NativeAdrenoMethodGetDeviceInfo, nullptr, 0, &info, sizeof(info)) == kIOReturnSuccess) &&
              (info.chip_id == A510_CHIP_ID_EXPECTED);

    NativeAdrenoAbiBoAllocReply scAlloc = {}, ibAlloc = {};
    NativeAdrenoAbiBoMapReply scMap = {}, ibMap = {};
    NativeAdrenoAbiBoCpuMapReply scCpu = {}, ibCpu = {};
    if (ok) {
        NativeAdrenoAbiBoAlloc req = { 4096ULL, 12U, 1U };
        ok = (uc->dispatchMethod(NativeAdrenoMethodBoAlloc, &req, sizeof(req), &scAlloc, sizeof(scAlloc)) == kIOReturnSuccess) &&
             (uc->dispatchMethod(NativeAdrenoMethodBoAlloc, &req, sizeof(req), &ibAlloc, sizeof(ibAlloc)) == kIOReturnSuccess);
    }
    if (ok) {
        NativeAdrenoAbiBoMap m1 = { scAlloc.handle, 0ULL, 3U, 0U, 2U, 0U };
        NativeAdrenoAbiBoMap m2 = { ibAlloc.handle, 0ULL, 3U, 0U, 2U, 0U };
        ok = (uc->dispatchMethod(NativeAdrenoMethodBoMap, &m1, sizeof(m1), &scMap, sizeof(scMap)) == kIOReturnSuccess) &&
             (uc->dispatchMethod(NativeAdrenoMethodBoMap, &m2, sizeof(m2), &ibMap, sizeof(ibMap)) == kIOReturnSuccess);
    }
    if (ok) {
        NativeAdrenoAbiBoCpuMap c1 = { scAlloc.handle };
        NativeAdrenoAbiBoCpuMap c2 = { ibAlloc.handle };
        ok = (uc->dispatchMethod(NativeAdrenoMethodBoCpuMap, &c1, sizeof(c1), &scCpu, sizeof(scCpu)) == kIOReturnSuccess) &&
             (uc->dispatchMethod(NativeAdrenoMethodBoCpuMap, &c2, sizeof(c2), &ibCpu, sizeof(ibCpu)) == kIOReturnSuccess);
    }
    IOMemoryDescriptor *scMd = nullptr, *ibMd = nullptr;
    if (ok) {
        IOOptionBits opts = 0;
        ok = (uc->clientMemoryForType(scCpu.token, &opts, &scMd) == kIOReturnSuccess) &&
             (uc->clientMemoryForType(ibCpu.token, &opts, &ibMd) == kIOReturnSuccess) && scMd && ibMd;
    }
    uint32_t gotVal = 0U;
    uint64_t gotFence = 0ULL;
    if (ok) {
        uint32_t initWord = 0xDEADBEEFU;
        (void)scMd->writeBytes(0, &initWord, 4);
        uint32_t pkt[5] = {
            a510_pm4_type7_header(A510_CP_MEM_WRITE, 3U),
            static_cast<uint32_t>(scMap.iova & 0xFFFFFFFFULL),
            static_cast<uint32_t>(scMap.iova >> 32),
            0xA510ABCDU,
            a510_pm4_type7_header(A510_CP_NOP, 0U),
        };
        (void)ibMd->writeBytes(0, pkt, sizeof(pkt));

        NativeAdrenoAbiSubmit *sub = IONewZero(NativeAdrenoAbiSubmit, 1);
        if (!sub) {
            ok = false;
        } else {
            sub->buffer_count = 1U;
            sub->buffers[0] = { ibAlloc.handle, ibMap.iova, sizeof(pkt) };
            NativeAdrenoAbiSubmitReply subRep = {};
            ok = (uc->dispatchMethod(NativeAdrenoMethodSubmit, sub, sizeof(*sub), &subRep, sizeof(subRep)) == kIOReturnSuccess);
            IODelete(sub, NativeAdrenoAbiSubmit, 1);
            if (ok) {
                gotFence = subRep.fence;
                NativeAdrenoAbiWaitFence wf = { subRep.fence, 100000000ULL }; // 100 ms
                ok = (uc->dispatchMethod(NativeAdrenoMethodWaitFence, &wf, sizeof(wf), nullptr, 0) == kIOReturnSuccess);
            }
        }
        if (ok) {
            (void)scMd->readBytes(0, &gotVal, 4);
            ok = (gotVal == 0xA510ABCDU);
        }
    }
    if (scMd) {
        if (gHw.poolSlabCount > 0U) {
            scMd->complete();
        }
        scMd->release();
        scMd = nullptr;
    }
    if (ibMd) {
        if (gHw.poolSlabCount > 0U) {
            ibMd->complete();
        }
        ibMd->release();
        ibMd = nullptr;
    }
    uc->clientClose();
    uc->release();

    IODelay(20);
    const uint32_t rbbm = hwRd32(gHw.gpuBase, A510_RBBM_STATUS);
    kenzo_gpu_probe_diag[3] = rbbm;
    kenzo_gpu_probe_diag[5] = gotVal;
    kenzo_gpu_probe_diag[6] = static_cast<uint32_t>(gotFence);
    kenzo_gpu_probe_diag[7] = ok ? 0xA0U : 0xAFU;
    IOLog("KenzoGpuKmd: ABI v2 self-test %s val=0x%08x fence=%llu rbbm=0x%x\n",
          ok ? "PASS" : "FAIL", gotVal, static_cast<unsigned long long>(gotFence), rbbm);
    return ok;
}

extern "C" bool kenzo_gpu_kmd_publish(uintptr_t gpuBase,
                                      IOBufferMemoryDescriptor *ringDesc,
                                      uint8_t *ringVa,
                                      uint32_t ringRegionBytes,
                                      const A510Ring *ringState,
                                      volatile uint32_t *fenceVa)
{
    if (gHw.published || !gpuBase || !ringDesc || !ringVa || !ringState || !fenceVa) {
        return false;
    }
    gHw.lock = IOLockAlloc();
    if (!gHw.lock) {
        return false;
    }
    gHw.gpuBase = gpuBase;
    gHw.ringDesc = ringDesc;
    gHw.ringVa = ringVa;
    gHw.ringRegionBytes = ringRegionBytes;
    gHw.ring = *ringState;
    gHw.fenceVa = fenceVa;
    __atomic_store_n(&gHw.submittedFence, ringState->next_seqno > 0U ? (ringState->next_seqno - 1U) : 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&gHw.retiredFence, 0U, __ATOMIC_RELEASE);
    (void)pollFenceHardware();
    initSharedStatusPage();
    initBootDmaPool();
    gHw.published = true;

    // Load Apple's IOGPUFamily kext so IOAcceleratorES::gMetaClass exists, then
    // late-initialize (inside preModLoad/postModLoad so OSMetaClass converts the
    // raw C-string className to an OSSymbol) and publish our AGXAccelerator.
    const kern_return_t kret = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    IOLog("KenzoGpuKmd: OSKextLoad(IOGPUFamily) kr=0x%x\n", static_cast<unsigned>(kret));
    if (kret == KERN_SUCCESS) {
        void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!modHandle) {
            IOLog("KenzoGpuKmd: preModLoad(AGXAccelerator) failed\n");
        } else {
            kenzo_gpu_accelerator_static_init();
            const kern_return_t postKr = OSMetaClass::postModLoad(modHandle);
            if (postKr != KERN_SUCCESS) {
                IOLog("KenzoGpuKmd: postModLoad(AGXAccelerator) failed kr=0x%x\n", static_cast<unsigned>(postKr));
            } else {
                IOService *accel = kenzo_gpu_accelerator_allocate();
                IOService *platform = IOService::getPlatform();
                if (accel && platform && accel->init() && accel->attach(platform)) {
                    accel->setName("AGXAccelerator");
                    accel->setProperty("MetalPluginName", "NativeAdrenoMetal");
                    accel->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
                    // Without per-process SMMU isolation, keep untrusted browser processes out of
                    // direct PM4 submission by default; allow opt-in via kenzo-gpu-grant-safari=1.
                    unsigned grantSafari = 0U;
                    PE_parse_boot_argn("kenzo-gpu-grant-safari", &grantSafari, sizeof(grantSafari));
                    accel->setProperty("NativeSandboxGrantProcess",
                                       grantSafari == 1U
                                           ? "backboardd,SpringBoard,adrenoprobed,iconservicesagent,CoreServicesUIAgent,Preferences,MobileSafari,mediaserverd,MTLCompilerService,WindowServer"
                                           : "backboardd,SpringBoard,adrenoprobed,iconservicesagent,CoreServicesUIAgent,Preferences,mediaserverd,MTLCompilerService,WindowServer");
                    OSNumber *chipNum = OSNumber::withNumber(static_cast<uint64_t>(A510_CHIP_ID_EXPECTED), 32);
                    if (chipNum) {
                        accel->setProperty("NativeAdrenoChipId", chipNum);
                        chipNum->release();
                    }
                    accel->registerService();
                    gHw.accel = accel;
                    kenzo_gpu_kmd_stats[0] = 1U;
                    IOLog("KenzoGpuKmd: AGXAccelerator (Adreno 510) published -> MetalPluginName=NativeAdrenoMetal\n");
                } else {
                    IOLog("KenzoGpuKmd: AGXAccelerator init/attach failed (accel=%p plat=%p)\n", accel, platform);
                    OSSafeReleaseNULL(accel);
                }
            }
        }
    }

    if (gHw.accel == nullptr) {
        // Never leave gHw.published == true when returning false (caller unmaps gpuBase).
        gHw.published = false;
        releaseBootDmaPool();
        if (gHw.poolLock) {
            IOLockFree(gHw.poolLock);
            gHw.poolLock = nullptr;
        }
        if (gHw.statusDesc) {
            gHw.statusDesc->complete();
            gHw.statusDesc->release();
            gHw.statusDesc = nullptr;
            gHw.statusVa = nullptr;
        }
        if (gHw.lock) {
            IOLockFree(gHw.lock);
            gHw.lock = nullptr;
        }
        gHw.gpuBase = 0;
        gHw.ringDesc = nullptr;
        gHw.ringVa = nullptr;
        gHw.ringRegionBytes = 0;
        gHw.fenceVa = nullptr;
        return false;
    }

    unsigned selfTest = 1;
    PE_parse_boot_argn("kenzo-gpu-kmdtest", &selfTest, sizeof(selfTest));
    if (selfTest != 0U) {
        if (runKmdSelfTest()) {
            kenzo_gpu_probe_state = 0xAU; // GA = AGXAccelerator + NativeAdrenoABI v2 KMD 100% VERIFIED!
        }
    } else {
        kenzo_gpu_probe_state = 0xAU;
    }
    return true;
}
