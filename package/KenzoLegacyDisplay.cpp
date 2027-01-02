#include "NativeLegacyRequest.h"
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the unchanged original generic framebuffer implementation. Unknown
// backend leaves stop; this class is not yet a published system display.
#include "OriginalLegacyFramebufferABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned,void *,void *);
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);
extern "C" void native_legacy_registration_observed(IOService *);
extern "C" void native_legacy_swap_stage(unsigned);
extern "C" void native_legacy_client_enter(task_t,uint32_t);
extern "C" void native_legacy_client_observed(IOReturn,IOUserClient *);
extern "C" void native_legacy_pm_observed(unsigned,IOReturn,unsigned long);
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy);
extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other);
extern "C" void native_legacy_swap_validation_observed(bool,unsigned,const void *,const void *);
// The surface of a rejected swap, as the validator read it: width, height, format, planes, stride, allocation, descriptor length.
extern "C" void native_legacy_surface_rejected(uint64_t,uint64_t,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t);
extern "C" bool native_legacy_prepare_scanout(void);
extern "C" void native_legacy_transfer_observed(IOReturn,const void *,uint64_t);
extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);
extern "C" void native_legacy_retirement_observed(IOService *);
// GPU hand-off (boot-arg sheng-fb-gpu=1): the frame is offered to the privileged GPU client instead of being copied; the swap retires when the
// client reports the GPU copy done (native_legacy_gpu_complete). A refused offer or a failed copy uses the CPU copy below and is counted.
extern "C" bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
// The compositor's swapped surfaces, for a display that fetches them itself: [0] distinct surfaces seen, [1] swaps checked; for the first four, at
// [2 + 3 * k]: allocation bytes, physical segments, largest segment (KiB). The pages are wired for the count and released.
extern "C" {volatile uint32_t native_legacy_surfaces[14];}
// Direct scanout (sheng-dpu-scanout=2): the display's two pipes fetch the compositor's surface through the display bank's window
// (NativeUfs native_ufs_dpu_map). [0] flips, [1] surfaces mapped, [2] map failures, [3] latches that took over 50 ms, [4] longest latch (us),
// [5] latch total (us, for the mean), [6] surfaces let go, [7] swaps that fell back to the copy, [8] flips back to the boot memory.
extern "C" {volatile uint32_t native_legacy_direct[9];}
// sirius board fork: what the CPU copy costs, split for the USB heartbeat (package/NativeEmmc.cpp). [0] the last read-only pass over a
// source frame (the content scan of the first 32 frames) in counter ticks, [1] how many were timed; the cache mode (kIOMapCacheMask bits)
// the source surface and the scanout mappings actually received.
extern "C" {volatile uint64_t sirius_fb_read[2];volatile uint32_t sirius_fb_source_cache,sirius_fb_scanout_cache,sirius_fb_source_wimg;}
// The pmap's cache attribute (VM_WIMG_*) of a physical page: what the source surface really is, whatever its map options say.
extern "C" unsigned int pmap_cache_attributes(unsigned int pn);
// Clean and invalidate a virtual range to the point of coherency (osfmk/arm/caches_internal.h).
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
// The live diagnostics panel's first framebuffer row (package/BootProgress.c), 0 while it is not drawn.
extern "C" volatile unsigned boot_progress_panel_top __attribute__((weak_import));
extern "C" uint32_t native_ufs_dpu_map(unsigned slot,const uint64_t *pages,unsigned count) __attribute__((weak_import));
extern "C" volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
static void noteSurface(OSObject *surface,IOMemoryDescriptor *memory)
{
    static OSObject *seen[4];
    native_legacy_surfaces[1]=native_legacy_surfaces[1]+1;
    for(OSObject *known:seen)if(known==surface)return;
    const unsigned k=native_legacy_surfaces[0];
    native_legacy_surfaces[0]=k+1;
    if(k>=4)return;
    seen[k]=surface;
    if(memory->prepare()!=kIOReturnSuccess)return;
    uint32_t segments=0;uint64_t largest=0;
    for(IOByteCount offset=0,length=0;offset<memory->getLength() && segments<100000;offset+=length,++segments) {
        if(!memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone) || !length)break;
        if(length>largest)largest=length;
    }
    memory->complete();
    native_legacy_surfaces[2+3*k]=uint32_t(memory->getLength());native_legacy_surfaces[3+3*k]=segments;native_legacy_surfaces[4+3*k]=uint32_t(largest>>10);
}
extern "C" void native_legacy_gpu_fallback_observed(int status);
// Swaps retired when the GPU client took the frame (before its copy finished), and copies that then failed after such a retirement.
extern "C" {volatile uint64_t native_legacy_early_retires,native_legacy_early_failures;}
// Display refresh tick (boot-arg sheng-vsync=<Hz>, 0 or absent: off). The original family sends the compositor's vsync message (type 5)
// through native_legacy_vsync_notify, the unchanged original sender, but only a platform subclass calls it from the panel's vblank and
// that subclass is not part of this port: without it the render server never saw a vsync. The GOP scanout has no vblank interrupt, so a
// work-loop timer stands in for it while at least one client has vsync notifications enabled. Events: 0 armed, 1 sent, 2 idle (no client),
// 3 late (deadline passed, cadence restarted), 4 started, 5 refresh properties reported at that rate.
extern "C" void native_legacy_vsync_notify(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval);
// The unchanged original setDisplayRefreshProperties: publishes IOMFBDisplayRefresh from slot 301 (getRefreshAttributes below).
extern "C" bool native_legacy_set_refresh_properties(void *display);
extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);
extern "C" uint64_t mach_continuous_time(void);
// 32-bit BGRA, plain ('BGRA') or in Apple's lossless-compressed spelling ('&BGA', one plane): the GPU that renders the surface here writes plain rows
// either way (no compression is implemented), so the bytes are the same.
static inline bool nativeBgra(uint32_t format,uint32_t planes) {
    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1);
}
static uint16_t cachedColMap[2048];
static uint32_t cachedColMapW,cachedColMapLw;
static uint64_t scaledRowWords[1024];
struct SurfaceMapCache {
    OSObject *surface;
    IOMemoryDescriptor *memory;
    IOMemoryMap *map;
    uint64_t used;
};
static SurfaceMapCache surfaceMapCache[4];
static uint64_t surfaceMapClock;
static IOMemoryMap *getCachedSurfaceMap(OSObject *surface,IOMemoryDescriptor *memory,IOOptionBits options) {
    ++surfaceMapClock;
    for(unsigned i=0;i<4;++i) {
        if(surfaceMapCache[i].surface==surface && surfaceMapCache[i].memory==memory && surfaceMapCache[i].map) {
            surfaceMapCache[i].used=surfaceMapClock;
            surfaceMapCache[i].map->retain();
            return surfaceMapCache[i].map;
        }
    }
    IOMemoryMap *m=memory->map(options);
    if(!m)return nullptr;
    unsigned pick=0;
    for(unsigned i=1;i<4;++i) {
        if(!surfaceMapCache[i].map){pick=i;break;}
        if(surfaceMapCache[i].used<surfaceMapCache[pick].used)pick=i;
    }
    if(surfaceMapCache[pick].map)surfaceMapCache[pick].map->release();
    surfaceMapCache[pick]={surface,memory,m,surfaceMapClock};
    m->retain();
    return m;
}
static void clearSurfaceMapCache() {
    for(unsigned i=0;i<4;++i) {
        OSSafeReleaseNULL(surfaceMapCache[i].map);
        surfaceMapCache[i]={nullptr,nullptr,nullptr,0};
    }
}
class NativeLegacyDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeLegacyDisplay)
    IOMemoryMap *bootMapping=nullptr;
    uint32_t scanBudget=32;
    void *shadow=nullptr;uint64_t shadowBytes=0;bool shadowValid=false;
    bool primary=false;
    bool logicalPM=false;
    bool transferred=false;
    // Every request the validator accepted and the family has not retired yet. A client may submit swap N+1 while swap N is still on the GPU
    // (int-131: swap 3 was validated during swap 2's GPU copy and one remembered pointer lost swap 2, which then never retired and left
    // every wait on it busy), so more than one can be pending.
    const OriginalLegacySwapRequest *validated[8]={};
    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if(!request)return false;
        for(auto entry: validated)if(entry==request)return true;
        return false;
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {for(auto &entry: validated)if(entry==request)entry=nullptr;}
    void addValidated(const OriginalLegacySwapRequest *request) {
        if(isValidated(request))return;
        for(auto &entry: validated)if(!entry){entry=request;return;}
        validated[0]=request;
    }
    const OriginalLegacySwapRequest *gpuRequest=nullptr;
    uint64_t gpuLength=0;
    bool gpuBypass=false;
    // The swap of the frame the GPU client is copying already retired (boot-arg sheng-early-retire, default 1).
    bool gpuRetired=false;
    // The refresh tick runs on the family's work loop, the loop of the command gate that registers and removes the vsync clients, so the
    // client queue at +5592 never changes while the sender walks it.
    IOTimerEventSource *vsyncTimer=nullptr;
    uint64_t vsyncInterval=0,vsyncNext=0;
    unsigned vsyncHz=0;
    bool vsyncArmed=false;
    // Direct scanout state, used on the work loop only. DPU 9.2 inside the MDP block (0xae01000): VIG 0 and 1 at 0x4000 and 0x6000 (source
    // address 0 at +0x14, stride 0 at +0x24; VIG 1 takes the right half through its own source x), CTL 0 at 0x15000 (flush at +0x18, VIG 0
    // and 1 are bits 0 and 1). i562: a flush of the two pipes latched within 5.4 ms with no start (the panel refreshes by itself).
    struct DirectSlot {OSObject *surface;IOMemoryDescriptor *memory;uint32_t iova;uint64_t used;};
    static constexpr unsigned kDirectSlots=4;
    DirectSlot directSlots[kDirectSlots]={};
    IOMemoryMap *mdpMap=nullptr;
    volatile uint32_t *mdp=nullptr;
    uint64_t *directPages=nullptr;
    IOTimerEventSource *latchTimer=nullptr;
    const OriginalLegacySwapRequest *latchRequest=nullptr;
    uint64_t latchStart=0,directClock=0;
    int shownSlot=-1,pendingSlot=-1;
    bool directOn=false,directBoot=true;
    static constexpr uint32_t kVig[2]={0x4000,0x6000},kCtlFlush=0x15018,kBootIova=0xb8000000U,kBootStride=0x2fa0;
    void startDirect() {
        unsigned mode=0;PE_parse_boot_argn("sheng-dpu-scanout",&mode,sizeof(mode));
        if(mode<2 || !&native_ufs_dpu_map || !&native_ufs_dpu_state || !(native_ufs_dpu_state>>31) || !primary)return;
        IODeviceMemory *memory=IODeviceMemory::withRange(0xae01000,0x8f000);
        mdpMap=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(memory)memory->release();
        directPages=static_cast<uint64_t *>(IOMallocData(8192*sizeof(uint64_t)));
        IOWorkLoop *loop=getWorkLoop();
        latchTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::latchFired):nullptr;
        if(!mdpMap || !directPages || !latchTimer || loop->addEventSource(latchTimer)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(mdpMap);OSSafeReleaseNULL(latchTimer);
            if(directPages){IOFreeData(directPages,8192*sizeof(uint64_t));directPages=nullptr;}
            return;
        }
        mdp=reinterpret_cast<volatile uint32_t *>(mdpMap->getVirtualAddress());
        directOn=true;
    }
    void flip(uint32_t iova,uint32_t stride) {
        for(uint32_t vig:kVig){mdp[(vig+0x14)/4]=iova;mdp[(vig+0x24)/4]=stride&0xffff;}
        __asm__ volatile("dsb sy" ::: "memory");
        mdp[kCtlFlush/4]=0x3;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    // The slot that holds this surface, mapping it into a free one (never the one on screen or the one waiting to latch) the first time.
    int directSlot(OSObject *surface,IOMemoryDescriptor *memory) {
        ++directClock;
        int pick=-1;
        for(unsigned k=0;k<kDirectSlots;++k)if(directSlots[k].surface==surface && directSlots[k].memory==memory){directSlots[k].used=directClock;return int(k);}
        for(unsigned k=0;k<kDirectSlots;++k) {
            if(int(k)==shownSlot || int(k)==pendingSlot)continue;
            if(pick<0 || !directSlots[k].surface || (directSlots[pick].surface && directSlots[k].used<directSlots[pick].used))pick=int(k);
        }
        if(pick<0)return -1;
        DirectSlot &slot=directSlots[pick];
        if(slot.surface) {
            slot.memory->complete();OSSafeReleaseNULL(slot.memory);OSSafeReleaseNULL(slot.surface);
            native_legacy_direct[6]=native_legacy_direct[6]+1;
        }
        if(memory->getLength()>8192ull*4096 || memory->prepare()!=kIOReturnSuccess){native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        unsigned count=0;bool ok=true;
        for(IOByteCount offset=0;offset<memory->getLength() && ok;) {
            IOByteCount length=0;
            const addr64_t pa=memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!pa || (pa&0xfff) || !length){ok=false;break;}
            for(IOByteCount at=0;at<length && offset+at<memory->getLength();at+=4096)directPages[count++]=pa+at;
            offset+=length;
        }
        const uint32_t iova=ok?native_ufs_dpu_map(unsigned(pick),directPages,count):0;
        if(!iova){memory->complete();native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        surface->retain();memory->retain();
        slot={surface,memory,iova,directClock};
        native_legacy_direct[1]=native_legacy_direct[1]+1;
        return pick;
    }
    static void latchFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->latchTick();}
    void latchTick() {
        if(!latchRequest)return;
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-latchStart,&ns);
        if((mdp[kCtlFlush/4]&0x3) && ns<50000000ull){latchTimer->setTimeoutUS(500);return;}
        if(ns>=50000000ull)native_legacy_direct[3]=native_legacy_direct[3]+1;
        const uint32_t us=uint32_t(ns/1000);
        if(us>native_legacy_direct[4])native_legacy_direct[4]=us;
        native_legacy_direct[5]=native_legacy_direct[5]+us;
        shownSlot=pendingSlot;pendingSlot=-1;
        const OriginalLegacySwapRequest *request=latchRequest;latchRequest=nullptr;
        finishTransfer(request,true);
    }
    // Back to the boot loader's memory (the blank frame and the copy are drawn there).
    void directToBoot() {
        if(!directOn || directBoot)return;
        flip(kBootIova,kBootStride);directBoot=true;shownSlot=-1;
        native_legacy_direct[8]=native_legacy_direct[8]+1;
    }
    bool vsyncWanted() const {
        const void *head=nullptr;memcpy(&head,reinterpret_cast<const unsigned char *>(this)+5592,sizeof(head));return head;
    }
    // Selector 72's registration of a vsync client ends in kickSwapQueue (slot 290), which arms the tick; the tick stops by itself once
    // the last client is removed.
    void armVsync() {
        if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;
        vsyncArmed=true;vsyncNext=mach_absolute_time()+vsyncInterval;
        vsyncTimer->wakeAtTime(vsyncNext);native_legacy_vsync_observed(0,vsyncHz);
    }
    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}
    void vsyncTick() {
        vsyncArmed=false;
        if(!vsyncTimer)return;
        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}
        const uint64_t now=mach_absolute_time();
        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);
        native_legacy_vsync_observed(1,vsyncHz);
        vsyncNext+=vsyncInterval;
        if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}
        vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);
    }
    void startVsync() {
        unsigned hz=0;PE_parse_boot_argn("sheng-vsync",&hz,sizeof(hz));
        if(!hz || hz>240 || !primary || !bootMapping || vsyncTimer)return;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return;
        IOTimerEventSource *timer=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::vsyncFired);
        if(!timer)return;
        if(loop->addEventSource(timer)!=kIOReturnSuccess){timer->release();return;}
        nanoseconds_to_absolutetime(1000000000ull/hz,&vsyncInterval);
        vsyncHz=hz;vsyncTimer=timer;native_legacy_vsync_observed(4,hz);
        // A client may already have registered: arm under the gate, like the registration does.
        loop->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->armVsync();return kIOReturnSuccess;
        },this);
    }
    void stopVsync() {
        if(!vsyncTimer)return;
        vsyncTimer->cancelTimeout();
        if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(vsyncTimer);
        OSSafeReleaseNULL(vsyncTimer);vsyncArmed=false;
    }
    void releaseDirectResources() {
        latchRequest=nullptr;pendingSlot=-1;shownSlot=-1;
        if(latchTimer){latchTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(latchTimer);OSSafeReleaseNULL(latchTimer);}
        for(unsigned k=0;k<kDirectSlots;++k) {
            if(directSlots[k].memory)directSlots[k].memory->complete();
            OSSafeReleaseNULL(directSlots[k].memory);
            OSSafeReleaseNULL(directSlots[k].surface);
            directSlots[k]={nullptr,nullptr,0,0};
        }
        if(directPages){IOFreeData(directPages,8192*sizeof(uint64_t));directPages=nullptr;}
        OSSafeReleaseNULL(mdpMap);mdp=nullptr;directOn=false;
    }
public:
    // Called by the GPU client's completion (any thread): the swap is finished on the framebuffer's work loop.
    void gpuComplete(int status) {
        struct Args {NativeLegacyDisplay *display;int status;} args={this,status};
        IOWorkLoop *loop=getWorkLoop();
        auto action=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
            Args *a=static_cast<Args *>(a0);a->display->finishGpuSwap(a->status);return kIOReturnSuccess;
        };
        if(loop)loop->runAction(action,this,&args);else finishGpuSwap(status);
    }
    void free() override {
        stopVsync();
        releaseDirectResources();
        if(primary)clearSurfaceMapCache();
        if(shadow){IOFreeAligned(shadow,static_cast<vm_size_t>(shadowBytes));shadow=nullptr;shadowBytes=0;shadowValid=false;}
        if(logicalPM){PMstop();logicalPM=false;}
        primary=false;OSSafeReleaseNULL(bootMapping);IOMobileFramebufferLegacy::free();
    }
    void stop(IOService *provider) override {
        stopVsync();
        transferred=false;for(auto &entry: validated)entry=nullptr;gpuRequest=nullptr;gpuRetired=false;
        directToBoot();
        releaseDirectResources();
        if(primary)clearSurfaceMapCache();
        if(shadow){IOFreeAligned(shadow,static_cast<vm_size_t>(shadowBytes));shadow=nullptr;shadowBytes=0;shadowValid=false;}
        if(logicalPM){PMstop();logicalPM=false;}
        primary=false;IOMobileFramebufferLegacy::stop(provider);OSSafeReleaseNULL(bootMapping);
    }
    // The panel is already lit by the firmware's GOP framebuffer, which is the one thing the original code's power-state word (display+5840,
    // the "powered" half of the state pair next to +5836) is meant to say; the platform subclass that normally writes it is not part of this
    // port, so without it the user client's wait (selector 6) answers kIOReturnBusy forever and the compositor never presents. This is the
    // original state setter (virtual 354, the one the original code calls with this same request shape) with only the powered word named.
    void announcePoweredByFirmware() {
        struct StateRequest {uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];} request={1,0,0,1,1,{}};
        typedef int (*Setter)(void *,StateRequest *,bool);
        Setter setter=reinterpret_cast<Setter *>(*reinterpret_cast<void **>(this))[354];
        setter(this,&request,false);
    }
    bool start(IOService *provider) override {
        if(!startDisplay(provider))return false;
        startVsync();startDirect();return true;
    }
    bool startDisplay(IOService *provider) {
        if(!IOMobileFramebufferLegacy::start(provider))return false;
        if(primary && bootMapping)announcePoweredByFirmware();
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-pm",&enabled,sizeof(enabled));
        if(!enabled)return true;
        unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
        if(enabled!=1 || phase!=4 || !provider || !bootMapping || !primary) {
            native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;
        }
        // Actual IOKit PM lifecycle for logical scanout scheduling only. GOP
        // provides no panel power switch: neither state advertises physical
        // power output, power control or a hardware power transition.
        static IOPMPowerState states[2]={};
        states[0].version=states[1].version=1;
        states[1].capabilityFlags=kIOPMDeviceUsable;
        PMinit();logicalPM=initialized;
        if(!logicalPM){native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;}
        provider->joinPMtree(this);
        IOReturn status=registerPowerDriver(this,states,2);native_legacy_pm_observed(1,status,0);
        if(status==kIOReturnSuccess){status=changePowerStateToPriv(1);native_legacy_pm_observed(2,status,1);}
        if(status!=kIOReturnSuccess){PMstop();logicalPM=false;IOMobileFramebufferLegacy::stop(provider);return false;}
        return true;
    }
    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {
        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        if(ordinal>1 || !bootMapping){native_legacy_pm_observed(3,kIOReturnUnsupported,ordinal);return kIOReturnUnsupported;}
        native_legacy_pm_observed(3,kIOReturnSuccess,ordinal);
        IOReturn status=IOMobileFramebufferLegacy::setPowerState(1,device);
        if(primary && bootMapping)announcePoweredByFirmware();
        native_legacy_pm_observed(4,status,ordinal);return status;
    }
    // The explicit offline system-client experiment publishes only the real
    // GOP mode. Unknown backend calls retain their stop-with-caller guards.
    void registerService(IOOptionBits options=0) override {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-register",&enabled,sizeof(enabled));
        if(enabled!=1)native_legacy_backend_guard(84,this,__builtin_return_address(0));
        // Nothing in the family publishes IOMFBDisplayRefresh (its platform subclass does), and without it the render server keeps its own
        // 1/60 s heartbeat (int-210: refresh=0). Publish it before any client can find the display, only when sheng-vsync asks for more.
        unsigned hz=0;PE_parse_boot_argn("sheng-vsync",&hz,sizeof(hz));
        if(primary && hz>60 && hz<=240)native_legacy_set_refresh_properties(this);
        IOService::registerService(options);native_legacy_registration_observed(this);
    }
    bool isMainDisplay() override {return primary;}
    // The render server paces its display timer by the minimum refresh interval in IOMFBDisplayRefresh (int-209: no vsync client ever
    // registered, frames came every 16.7 ms), and the generic slot 301 fixes it at 1/60 s. With sheng-vsync=<Hz> it reports the panel's
    // own rate instead; the maximum interval and the step keep the original values. Words in 32.32 seconds, then their mach times.
    // The original maximum interval is 1/24 s (int-240), which offers the render server a 24 to sheng-vsync Hz range. The panel has no
    // variable refresh, so sheng-vsync-fixed=1 reports the maximum interval equal to the minimum: one fixed rate.
    bool getRefreshAttributes(uint64_t *words,bool fixed) override {
        if(!IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed) || !words)return false;
        unsigned hz=0;PE_parse_boot_argn("sheng-vsync",&hz,sizeof(hz));
        if(hz<=60 || hz>240)return true;
        unsigned locked=0;PE_parse_boot_argn("sheng-vsync-fixed",&locked,sizeof(locked));
        const uint64_t interval=(1ull<<32)/hz;
        uint64_t machTime=0;nanoseconds_to_absolutetime(interval*1000000000ull>>32,&machTime);
        words[0]=interval;words[1]=machTime;
        if(fixed || locked==1){words[2]=interval;words[3]=machTime;}
        native_legacy_vsync_observed(5,hz);
        return true;
    }
    // A swap the client submitted while the previous one was still on its way (transferred) is not kicked by the family again: without the
    // re-kick after each retirement it waited for the next submission (int-143: every offer came one frame late, a still screen showed the
    // previous frame until the user touched it again). A retirement inside a kick only asks the running kick to loop.
    bool kicking=false,rekick=false;
    void kickSwapQueue() override {
        armVsync();
        if(kicking){rekick=true;return;}
        kicking=true;
        do {
            rekick=false;
            kickOnce();
            gpuBypass=false;
        } while(rekick && !transferred);
        kicking=false;
    }
    void kickOnce() {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-transfer",&enabled,sizeof(enabled));
        if(enabled!=1 || transferred || !logicalPM || !bootMapping || !primary)return;
        const OriginalLegacySwapRequest *request=pendingSwapRequest();
        if(!request || !isValidated(request))return;
        // This bounded first-frame transfer preserves the original queue's
        // resource ownership. Separately gated retirement follows the copy;
        // neither path signals a hardware fence, announces a vblank or
        // claims general producer synchronization.
        // The owned GPU instrument completes its work before submission.
        // The separate original software-renderer experiment uses completed
        // synchronous CPU surfaces, with no GPU or display fence fabricated.
        OSObject *surfaces[4]={};
        memcpy(surfaces,reinterpret_cast<const unsigned char *>(request)+2624,sizeof(surfaces));
        OSObject *surface=surfaces[0];
        PE_Video video={};
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        uint64_t length=(uint64_t)width*height*4;
        if(PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() ||
           video.v_depth!=32 || video.v_rotate ||
           !native_legacy_surface_bounds((uint32_t)video.v_width,(uint32_t)video.v_height,video.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
            transferred=true;native_legacy_transfer_observed(kIOReturnNotReady,request,0);finishTransfer(request);return;
        }
        const bool isRotLandscape=(video.v_width==height && video.v_height==width && video.v_width<video.v_height);
        if(!isRotLandscape && (video.v_width!=width || video.v_height!=height)) {
            transferred=true;native_legacy_transfer_observed(kIOReturnNotReady,request,0);finishTransfer(request);return;
        }
        static int sourceCached=-1;
        if(sourceCached<0){unsigned v=0;PE_parse_boot_argn("sirius-fb-cached",&v,sizeof v);sourceCached=(v==1);}
        bool strictSingle = surface && surface->metaCast("IOSurface") && !surfaces[1] && !surfaces[2] && !surfaces[3];
        IOMemoryDescriptor *memory = strictSingle ? native_legacy_surface_descriptor(surface) : nullptr;
        uint64_t sourceStride = strictSingle ? native_legacy_surface_stride(surface) : 0;
        uint64_t allocation = strictSingle ? native_legacy_surface_allocation(surface) : 0;
        if(!strictSingle || !memory || !memory->metaCast("IOMemoryDescriptor") ||
           !native_legacy_surface_bounds(width,height,sourceStride,allocation,memory->getLength()) ||
           native_legacy_surface_width(surface)<width || native_legacy_surface_height(surface)<height ||
           !nativeBgra(native_legacy_surface_format(surface),native_legacy_surface_planes(surface))) {
            // Composite / multi-layer / partial-rect / keep-alive swap path: never leave request unretired.
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            directToBoot();
            uint64_t copyTicks=0;
            uint32_t copyHeight=height;
            unsigned layersCopied=0;
            const unsigned char *reqBytes=reinterpret_cast<const unsigned char *>(request);
            for(unsigned k=0;k<4;++k) {
                OSObject *layerSurf=surfaces[k];
                if(!layerSurf || !layerSurf->metaCast("IOSurface"))continue;
                IOMemoryDescriptor *layerMem=native_legacy_surface_descriptor(layerSurf);
                uint64_t lw=native_legacy_surface_width(layerSurf),lh=native_legacy_surface_height(layerSurf);
                uint64_t lStride=native_legacy_surface_stride(layerSurf);
                if(!layerMem || !layerMem->metaCast("IOMemoryDescriptor") || !lw || !lh || lw>16384 || lh>16384 ||
                   lStride<lw*4 || layerMem->getLength()<lStride*lh)continue;
                IOMemoryMap *lMap=getCachedSurfaceMap(layerSurf,layerMem,kIOMapAnywhere|kIOMapReadOnly|(sourceCached?kIOMapCopybackCache:0));
                if(!lMap || !lMap->getVirtualAddress() || lMap->getLength()<lStride*lh){OSSafeReleaseNULL(lMap);continue;}
                sirius_fb_source_cache=(uint32_t)(lMap->getMapOptions()&kIOMapCacheMask);
                if(uint64_t physical=lMap->getPhysicalAddress())sirius_fb_source_wimg=pmap_cache_attributes((unsigned int)(physical>>12));
                uint32_t dr[4]={};memcpy(dr,reqBytes+81+k*16,sizeof(dr));
                uint32_t dstX=0,dstY=0;
                if(dr[2] && dr[3] && dr[0]<width && dr[1]<height && dr[2]<=width && dr[3]<=height){dstX=dr[0];dstY=dr[1];}
                else if((dr[2]>>16) && (dr[3]>>16) && (dr[0]>>16)<width && (dr[1]>>16)<height && (dr[2]>>16)<=width && (dr[3]>>16)<=height){
                    dstX=dr[0]>>16;dstY=dr[1]>>16;
                }
                if(isRotLandscape) {
                    if(sourceCached)flush_dcache64((addr64_t)lMap->getVirtualAddress(),(unsigned)(lh*lStride),FALSE);
                    uint64_t t0,t1;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(t0));
                    uintptr_t dstBase=(uintptr_t)bootMapping->getVirtualAddress();
                    uintptr_t srcBase=(uintptr_t)lMap->getVirtualAddress();
                    const uint32_t physW=(uint32_t)video.v_width, physH=(uint32_t)video.v_height;
                    if(layersCopied==0 && dstX==0 && dstY==0 && lw==width && lh==height) {
                        // Fast 32x32 cache-tiled 90 deg CW transpose: sequential src reads + sequential 64-bit WC stores.
                        uint32_t tile[32][32];
                        for(uint32_t by=0;by<physH;by+=32) {
                            const uint32_t th=(physH-by)<32?(physH-by):32;
                            for(uint32_t bx=0;bx<physW;bx+=32) {
                                const uint32_t tw=(physW-bx)<32?(physW-bx):32;
                                for(uint32_t tx=0;tx<tw;++tx) {
                                    const uint32_t sy=physW-1-(bx+tx);
                                    const uint32_t *in=reinterpret_cast<const uint32_t *>(srcBase+(uint64_t)sy*lStride)+by;
                                    for(uint32_t ty=0;ty<th;++ty)tile[ty][tx]=in[ty];
                                }
                                for(uint32_t ty=0;ty<th;++ty) {
                                    volatile uint32_t *out32=reinterpret_cast<volatile uint32_t *>(dstBase+(uint64_t)(by+ty)*video.v_rowBytes)+bx;
                                    uint32_t tx=0;
                                    if(((uintptr_t)out32 & 7U)==0U) {
                                        volatile uint64_t *out64=reinterpret_cast<volatile uint64_t *>(out32);
                                        const uint64_t *src64=reinterpret_cast<const uint64_t *>(tile[ty]);
                                        for(;tx+2<=tw;tx+=2)out64[tx/2]=src64[tx/2];
                                    }
                                    for(;tx<tw;++tx)out32[tx]=tile[ty][tx];
                                }
                            }
                        }
                    } else if(layersCopied==0 && dstX==0 && dstY==0) {
                        // Scaled full-frame landscape -> 90 deg CW portrait GOP (letterbox portrait splash lw<lh to preserve aspect!).
                        const bool aspectFit=(lw<lh);
                        const uint32_t fitW=aspectFit?(uint32_t)(((uint64_t)height*lw)/lh):width;
                        const uint32_t padX=(width>fitW)?(width-fitW)/2U:0U;
                        for(uint32_t dy=0;dy<physH;++dy) {
                            volatile uint32_t *out32=reinterpret_cast<volatile uint32_t *>(dstBase+(uint64_t)dy*video.v_rowBytes);
                            if(aspectFit && (dy<padX || dy>=padX+fitW)) {
                                for(uint32_t dx=0;dx<physW;++dx)out32[dx]=0xFF000000U;
                                continue;
                            }
                            uint32_t sx=aspectFit?(uint32_t)(((uint64_t)(dy-padX)*lw)/fitW):(uint32_t)(((uint64_t)dy*lw)/width);
                            if(sx>=lw)sx=(uint32_t)lw-1;
                            for(uint32_t dx=0;dx<physW;++dx) {
                                uint32_t sy=(uint32_t)(((uint64_t)(physW-1-dx)*lh)/height);
                                if(sy>=lh)sy=(uint32_t)lh-1;
                                const uint32_t *in=reinterpret_cast<const uint32_t *>(srcBase+(uint64_t)sy*lStride);
                                out32[dx]=in[sx];
                            }
                        }
                    } else if(dstX<width && dstY<height) {
                        uint32_t maxW=(uint32_t)lw<width-dstX?(uint32_t)lw:width-dstX;
                        uint32_t maxH=(uint32_t)lh<height-dstY?(uint32_t)lh:height-dstY;
                        for(uint32_t r=0;r<maxH;++r) {
                            const uint32_t *in=reinterpret_cast<const uint32_t *>(srcBase+(uint64_t)r*lStride);
                            const uint32_t dx=physW-1-(dstY+r);
                            for(uint32_t c=0;c<maxW;++c) {
                                volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(dstBase+(uint64_t)(dstX+c)*video.v_rowBytes)+dx;
                                *out=in[c];
                            }
                        }
                    }
                    __asm__ volatile("dsb sy\n\tisb\n\tmrs %0, cntpct_el0":"=r"(t1));
                    copyTicks+=t1-t0;
                } else if(layersCopied==0 && dstX==0 && dstY==0 && (lw!=width || lh!=height) && width<=2048 && lw!=height) {
                    // Full-frame scaled surface (e.g. iPad7,1 1536x2048 canvas -> 1080x2240 physical GOP scanout).
                    // Flush the entire source surface once outside the row loop so dsb sy does not stall write-combining on every row.
                    if(cachedColMapW!=width || cachedColMapLw!=(uint32_t)lw) {
                        for(uint32_t x=0;x<width;++x)cachedColMap[x]=(uint16_t)(((uint32_t)x*(uint32_t)lw)/width);
                        cachedColMapW=width;cachedColMapLw=(uint32_t)lw;
                    }
                    const uint16_t *colMap=cachedColMap;
                    uintptr_t dstBase=(uintptr_t)bootMapping->getVirtualAddress();
                    uintptr_t srcBase=(uintptr_t)lMap->getVirtualAddress();
                    if(sourceCached)flush_dcache64((addr64_t)srcBase,(unsigned)(lh*lStride),FALSE);
                    uint64_t t0,t1;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(t0));
                    uint32_t lastSy=UINT32_MAX;
                    uint64_t *rowWords=scaledRowWords;
                    const uint32_t words64=width/2;
                    for(uint32_t y=0;y<copyHeight;++y) {
                        uint32_t sy=(uint32_t)(((uint64_t)y*lh)/height);
                        if(sy>=lh)sy=(uint32_t)lh-1;
                        volatile uint64_t *out64=reinterpret_cast<volatile uint64_t *>(dstBase+(uint64_t)y*video.v_rowBytes);
                        if(sy!=lastSy) {
                            const uint32_t *in=reinterpret_cast<const uint32_t *>(srcBase+(uint64_t)sy*lStride);
                            uint32_t x=0;
                            for(;x+8<=width;x+=8) {
                                uint64_t a=(uint64_t)in[colMap[x]]|((uint64_t)in[colMap[x+1]]<<32);
                                uint64_t b=(uint64_t)in[colMap[x+2]]|((uint64_t)in[colMap[x+3]]<<32);
                                uint64_t c=(uint64_t)in[colMap[x+4]]|((uint64_t)in[colMap[x+5]]<<32);
                                uint64_t d=(uint64_t)in[colMap[x+6]]|((uint64_t)in[colMap[x+7]]<<32);
                                rowWords[x/2]=a;rowWords[x/2+1]=b;rowWords[x/2+2]=c;rowWords[x/2+3]=d;
                                out64[x/2]=a;out64[x/2+1]=b;out64[x/2+2]=c;out64[x/2+3]=d;
                            }
                            uint32_t *row32=reinterpret_cast<uint32_t *>(rowWords);
                            volatile uint32_t *out32=reinterpret_cast<volatile uint32_t *>(out64);
                            for(;x<width;++x){uint32_t px=in[colMap[x]];row32[x]=px;out32[x]=px;}
                            lastSy=sy;
                        } else {
                            uint32_t w=0;
                            for(;w+4<=words64;w+=4) {
                                out64[w]=rowWords[w];out64[w+1]=rowWords[w+1];out64[w+2]=rowWords[w+2];out64[w+3]=rowWords[w+3];
                            }
                            for(;w<words64;++w)out64[w]=rowWords[w];
                        }
                    }
                    __asm__ volatile("dsb sy\n\tisb\n\tmrs %0, cntpct_el0":"=r"(t1));
                    copyTicks+=t1-t0;
                } else {
                    if(sourceCached)flush_dcache64((addr64_t)lMap->getVirtualAddress(),(unsigned)lMap->getLength(),FALSE);
                    uint64_t t0,t1;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(t0));
                    if(layersCopied==0 && lw==height && lh==width) {
                        uintptr_t dstBase=(uintptr_t)bootMapping->getVirtualAddress();
                        uintptr_t srcBase=(uintptr_t)lMap->getVirtualAddress();
                        uint32_t rotH=(uint32_t)lw<copyHeight?(uint32_t)lw:copyHeight;
                        for(uint32_t sy=0;sy<lh && sy<width;++sy) {
                            const uint32_t *in=reinterpret_cast<const uint32_t *>(srcBase+(uint64_t)sy*lStride);
                            uint32_t dx=width-1-(uint32_t)sy;
                            for(uint32_t sx=0;sx<rotH;++sx) {
                                volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(dstBase+(uint64_t)sx*video.v_rowBytes)+dx;
                                *out=in[sx];
                            }
                        }
                    } else if(layersCopied==0 && dstX==0 && dstY==0) {
                        uint32_t maxW=(uint32_t)lw<width?(uint32_t)lw:width;
                        uint32_t maxH=(uint32_t)lh<copyHeight?(uint32_t)lh:copyHeight;
                        native_legacy_copy_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                            bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(lMap->getVirtualAddress()),
                            lMap->getLength(),lStride,maxW,maxH);
                    } else if(dstX<width && dstY<copyHeight) {
                        uint32_t maxW=(uint32_t)lw<width-dstX?(uint32_t)lw:width-dstX;
                        uint32_t maxH=(uint32_t)lh<copyHeight-dstY?(uint32_t)lh:copyHeight-dstY;
                        uintptr_t dstBase=(uintptr_t)bootMapping->getVirtualAddress();
                        uintptr_t srcBase=(uintptr_t)lMap->getVirtualAddress();
                        for(uint32_t r=0;r<maxH;++r) {
                            volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(dstBase+(uint64_t)(dstY+r)*video.v_rowBytes)+dstX;
                            const uint32_t *in=reinterpret_cast<const uint32_t *>(srcBase+(uint64_t)r*lStride);
                            for(uint32_t c=0;c<maxW;++c) {
                                uint32_t px=in[c];
                                if(layersCopied==0 || (px&0xff000000u)!=0)out[c]=px;
                            }
                        }
                    }
                    __asm__ volatile("dsb sy\n\tisb\n\tmrs %0, cntpct_el0":"=r"(t1));
                    copyTicks+=t1-t0;
                }
                OSSafeReleaseNULL(lMap);
                ++layersCopied;
            }
            if(layersCopied>0) {
                shadowValid=false;
                native_legacy_copy_timing_observed(copyTicks,length);
            }
            transferred=true;
            native_legacy_transfer_observed(kIOReturnSuccess,request,layersCopied?length:0);
            finishTransfer(request);
            return;
        }
        // The diagnostic renderer repaints the page over the scanout until it is told the system owns the display; the GPU path needs that as much
        // as the CPU copy (int-093: accepted swaps were GPU-copied under a page that kept drawing).
        if(!gpuBypass) {
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
        }
        noteSurface(surface,memory);
        if(directOn && !gpuBypass && !latchRequest) {
            const int slot=directSlot(surface,memory);
            if(slot>=0) {
                native_legacy_swap_stage(1);
                flip(directSlots[slot].iova,uint32_t(sourceStride));directBoot=false;
                native_legacy_direct[0]=native_legacy_direct[0]+1;
                shadowValid=false;pendingSlot=slot;latchRequest=request;transferred=true;
                latchStart=mach_absolute_time();latchTimer->setTimeoutUS(500);
                return;
            }
            native_legacy_direct[7]=native_legacy_direct[7]+1;
        }
        directToBoot();
        if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,native_legacy_surface_format(surface))) {
            // The GPU writes the scanout memory behind the CPU's back: the differential copy's picture of it is stale from now on.
            native_legacy_swap_stage(1);
            shadowValid=false;gpuRequest=request;gpuLength=length;transferred=true;
            // The compositor renders the next frame only after this swap retires, so retiring at the end of the copy serialized render and
            // copy (int-243: about 4.4 ms render then about 3 ms copy per frame). Retire now: the presenter holds its own reference to this
            // frame's memory, the previous frame's copy has finished (transferred held this one back), and the next swap still waits for
            // the copy because transferred stays set until finishGpuSwap.
            unsigned early=1;PE_parse_boot_argn("sheng-early-retire",&early,sizeof(early));
            if(early==1 && retireSwap(request,true)) {
                gpuRetired=true;native_legacy_early_retires=native_legacy_early_retires+1;
            }
            return;
        }
        IOMemoryMap *source=getCachedSurfaceMap(surface,memory,kIOMapAnywhere|kIOMapReadOnly|(sourceCached?kIOMapCopybackCache:0));
        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {
            OSSafeReleaseNULL(source);transferred=true;native_legacy_transfer_observed(kIOReturnNoMemory,request,0);finishTransfer(request);return;
        }
        sirius_fb_source_cache=(uint32_t)(source->getMapOptions()&kIOMapCacheMask);
        // Before the content scan and the copy read it: drop any line of this mapping older than the finished frame.
        if(sourceCached)flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),FALSE);
        if(uint64_t physical=source->getPhysicalAddress())sirius_fb_source_wimg=pmap_cache_attributes((unsigned int)(physical>>12));
        if(!isRotLandscape && !native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
            bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
            source->getLength(),sourceStride,width,height)) {
            OSSafeReleaseNULL(source);transferred=true;native_legacy_transfer_observed(kIOReturnBadArgument,request,0);finishTransfer(request);return;
        }
        if(isRotLandscape && (sourceStride<(uint64_t)width*4 || source->getLength()<sourceStride*height)) {
            OSSafeReleaseNULL(source);transferred=true;native_legacy_transfer_observed(kIOReturnBadArgument,request,0);finishTransfer(request);return;
        }
        // The two content scans read every pixel again; they only describe the first frames (the probe keeps 32).
        if(scanBudget) {
            --scanBudget;
            uint64_t scan[5];
            uint64_t readStart,readEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(readStart));
            bool scanned=native_legacy_frame_scan(reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height,scan);
            __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(readEnd));
            sirius_fb_read[0]=readEnd-readStart;sirius_fb_read[1]=sirius_fb_read[1]+1;
            if(scanned)
                native_legacy_frame_observed(0,scan[0],scan[1],scan[2],scan[3],scan[4]);
            uint32_t colors[4];uint64_t counts[4],other=0;
            if(native_legacy_frame_colors(reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height,colors,counts,&other))
                native_legacy_frame_colors_observed(colors,counts,other);
        }
        if(!native_legacy_prepare_scanout()) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
        uint64_t stored=UINT64_MAX;
        if(isRotLandscape) {
            // Fast 32x32 cache-tiled 90 deg CW rotate blitter (1920x1080 landscape -> 1080x1920 physical GOP).
            shadowValid=false;
            uintptr_t dstBase=(uintptr_t)bootMapping->getVirtualAddress();
            uintptr_t srcBase=(uintptr_t)source->getVirtualAddress();
            const uint32_t physW=(uint32_t)video.v_width, physH=(uint32_t)video.v_height;
            uint32_t tile[32][32];
            for(uint32_t by=0;by<physH;by+=32) {
                const uint32_t th=(physH-by)<32?(physH-by):32;
                for(uint32_t bx=0;bx<physW;bx+=32) {
                    const uint32_t tw=(physW-bx)<32?(physW-bx):32;
                    for(uint32_t tx=0;tx<tw;++tx) {
                        const uint32_t sy=physW-1-(bx+tx);
                        const uint32_t *in=reinterpret_cast<const uint32_t *>(srcBase+(uint64_t)sy*sourceStride)+by;
                        for(uint32_t ty=0;ty<th;++ty)tile[ty][tx]=in[ty];
                    }
                    for(uint32_t ty=0;ty<th;++ty) {
                        volatile uint32_t *out32=reinterpret_cast<volatile uint32_t *>(dstBase+(uint64_t)(by+ty)*video.v_rowBytes)+bx;
                        uint32_t tx=0;
                        if(((uintptr_t)out32 & 7U)==0U) {
                            volatile uint64_t *out64=reinterpret_cast<volatile uint64_t *>(out32);
                            const uint64_t *src64=reinterpret_cast<const uint64_t *>(tile[ty]);
                            for(;tx+2<=tw;tx+=2)out64[tx/2]=src64[tx/2];
                        }
                        for(;tx<tw;++tx)out32[tx]=tile[ty][tx];
                    }
                }
            }
            stored=length;
        } else {
            // Store only what changed since the previous frame (the scanout memory is slow device memory).
            uint64_t need=(uint64_t)width*height*4;
            static int diffOff=-1;
            if(diffOff<0){unsigned v=0;PE_parse_boot_argn("sheng-fb-diff",&v,sizeof v);diffOff=(v!=1);}
            if(!diffOff && !shadow && need<=(64ull<<20)){shadow=IOMallocAligned((vm_size_t)need,16384);if(shadow){shadowBytes=need;shadowValid=false;}}
            if(!diffOff && shadow && shadowBytes>=need)
                stored=native_legacy_copy_diff(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                    source->getLength(),sourceStride,width,height,shadow,shadowValid);
            if(stored!=UINT64_MAX)shadowValid=true;
        }
        if(stored==UINT64_MAX) {
            shadowValid=false;
            uint32_t copyHeight=height;
            if(!native_legacy_copy_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                source->getLength(),sourceStride,width,copyHeight)) {
                OSSafeReleaseNULL(source);transferred=true;native_legacy_transfer_observed(kIOReturnBadArgument,request,0);finishTransfer(request);return;
            }
            stored=length;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}
        OSSafeReleaseNULL(source);transferred=true;
        native_legacy_transfer_observed(kIOReturnSuccess,request,length);
        finishTransfer(request);
    }
    // The GPU client reported its copy (status 0) or lost it. Success retires the swap like a finished copy; anything else uses the CPU copy.
    void finishGpuSwap(int status) {
        const OriginalLegacySwapRequest *request=gpuRequest;
        if(!request)return;
        gpuRequest=nullptr;
        if(gpuRetired) {
            // The swap retired when the client took it; its copy ending only releases the next frame. A failed copy loses this frame
            // (the next one takes the CPU copy).
            gpuRetired=false;
            if(status==0)native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            else {native_legacy_early_failures=native_legacy_early_failures+1;native_legacy_gpu_fallback_observed(status);gpuBypass=true;}
            transferred=false;kickSwapQueue();return;
        }
        if(status==0) {
            native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            finishTransfer(request,true);return;
        }
        native_legacy_gpu_fallback_observed(status);
        transferred=false;gpuBypass=true;kickSwapQueue();
    }
    // Hands the pending head to the unchanged family's completion. Leaves transferred alone: the callers decide when the next frame may go.
    bool retireSwap(const OriginalLegacySwapRequest *request,bool force) {
        unsigned retire=0,cpuPresent=0;
        PE_parse_boot_argn("offline-legacy-retire",&retire,sizeof(retire));
        PE_parse_boot_argn("offline-legacy-cpu-present",&cpuPresent,sizeof(cpuPresent));
        if(!(retire==1 || cpuPresent==1 || force))return false;
        if(!activateOnlyPendingSwap(request))return false;
        removeValidated(request);
        IOMobileFramebufferLegacy::completeCurrentSwap();
        native_legacy_retirement_observed(this);
        return true;
    }
    // Separately gated retirement after a real scanout store, shared by copied and blank frames.
    void finishTransfer(const OriginalLegacySwapRequest *request,bool force=false) {
        // Only after the real copy and store barrier: select the actual pending head and let the unchanged family release it and wake
        // waiters. This reports memory scanout completion, not a panel vblank or hardware fence.
        if(!retireSwap(request,force))return;
        // The unchanged family has retired this generation and released its current reference. Permit the next independently validated
        // single pending frame. Keep the latch set while completion can reenter this method, and whenever retirement remains disabled.
        transferred=false;
        kickSwapQueue();
    }
    IOReturn collectCompletionReports(uint32_t,void *,uint32_t *count,uint32_t) override {
        // The original completion helper passes null optional outputs and
        // ignores this IOReturn. GOP exposes no hardware completion telemetry.
        if(count)*count=0;
        return kIOReturnUnsupported;
    }
    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        // Qualified original request fields are packed; use memcpy for each
        // access. Accept only one full-frame, untransformed, nonplanar BGRA
        // surface with real original backing memory. No generic capability
        // or success is supplied for other layer/format/geometry contracts.
        auto bytes=reinterpret_cast<const unsigned char *>(request);
        auto word=[&](unsigned offset){uint32_t value=0;memcpy(&value,bytes+offset,4);return value;};
        OSObject *surface=nullptr;unsigned reason=1;bool accepted=false;
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-validate",&enabled,sizeof(enabled));
        if(enabled==1 && logicalPM && primary && bootMapping && request) {
            reason=2;OSObject *surfaces[4]={};memcpy(surfaces,bytes+2624,sizeof(surfaces));surface=surfaces[0];
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            if(surface && surface->metaCast("IOSurface") && !surfaces[1] && !surfaces[2] && !surfaces[3] &&
               native_legacy_single_layer_state(word(792),word(796),word(800))) {
                reason=3;
                uint64_t surfW=native_legacy_surface_width(surface),surfH=native_legacy_surface_height(surface);
                uint32_t r0[4]={},r1[4]={};
                memcpy(r0,bytes+17,sizeof(r0));
                memcpy(r1,bytes+81,sizeof(r1));
                bool rectangles = r0[0]==0 && r0[1]==0 && (r0[2]==width || r0[2]==surfW) && (r0[3]==height || r0[3]==surfH) &&
                                  r1[0]==0 && r1[1]==0 && r1[2]==width && r1[3]==height;
                bool options=true;for(unsigned offset=804;offset<=812;offset+=4)options=options && word(offset)==0;
                if(width && height && rectangles && options && word(816)==width && word(820)==height) {
                    reason=4;
                    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
                    if(surfW>=width && surfH>=1024 &&
                       nativeBgra(native_legacy_surface_format(surface),native_legacy_surface_planes(surface)) &&
                       memory && memory->metaCast("IOMemoryDescriptor") &&
                       native_legacy_surface_bounds((uint32_t)surfW,(uint32_t)surfH,native_legacy_surface_stride(surface),
                           native_legacy_surface_allocation(surface),memory->getLength())) {
                        reason=0;accepted=true;
                    } else {
                        native_legacy_surface_rejected(surfW,surfH,
                            native_legacy_surface_format(surface),native_legacy_surface_planes(surface),native_legacy_surface_stride(surface),
                            native_legacy_surface_allocation(surface),memory?memory->getLength():0);
                    }
                }
            }
        }
        if(!accepted && reason==2 && !surface && enabled==1) {
            // No surface in any slot and every updated layer disabled over black: present a blank screen.
            OSObject *none[4]={};memcpy(none,bytes+2624,sizeof(none));
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            bool options=true;for(unsigned offset=804;offset<=812;offset+=4)options=options && word(offset)==0;
            if(!none[0] && !none[1] && !none[2] && !none[3] && width && height && options &&
               word(816)==width && word(820)==height && native_legacy_blank_state(word(792),word(796),word(800))) {
                reason=5;accepted=true;
            }
        }
        if(!accepted && enabled==1 && logicalPM && primary && bootMapping && request) {
            if(surface && surface->metaCast("IOSurface")) {
                IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
                native_legacy_surface_rejected(native_legacy_surface_width(surface),native_legacy_surface_height(surface),
                    native_legacy_surface_format(surface),native_legacy_surface_planes(surface),native_legacy_surface_stride(surface),
                    native_legacy_surface_allocation(surface),memory?memory->getLength():0);
            }
            native_legacy_swap_validation_observed(false,reason,request,surface);
            addValidated(request);
            native_legacy_swap_stage(0);
            return true;
        }
        if(accepted)addValidated(request);else removeValidated(request);
        native_legacy_swap_validation_observed(accepted,reason,request,surface);return accepted;
    }
    // The original slot-188 caller passes a uint32_t output and consumes an
    // IOReturn. Its implementation assumes an AppleARMIODevice provider.
    // Query our actual generic provider instead; GOP supplies no dot pitch.
    IOReturn getDotPitch(uint32_t *pitch) override {
        if(!pitch)return kIOReturnBadArgument;
        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;
        OSObject *property=provider->getProperty("dot-pitch");
        if(!property)return kIOReturnNotFound;
        OSData *data=OSDynamicCast(OSData,property);
        if(!data || data->getLength()!=sizeof(*pitch))return kIOReturnBadArgument;
        memcpy(pitch,data->getBytesNoCopy(),sizeof(*pitch));return kIOReturnSuccess;
    }
    // Selector 74 enumerates optional frame-info trace keys, not display
    // modes. This backend implements no trace-key subscription contract.
    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *key,uint32_t *mask) override {
        if(!count || !key || !mask)return kIOReturnBadArgument;
        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;
    }
    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client) override {
        native_legacy_client_enter(task,type);
        IOReturn status=IOMobileFramebufferLegacy::newUserClient(task,security,type,client);
        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;
    }
    bool startHardware() override {
        unsigned enabled=0;
        PE_parse_boot_argn("offline-legacy-gop",&enabled,sizeof(enabled));
        if(enabled!=1)return false;
        PE_Video video={};IOService *provider=getProvider();
        if(!provider || PE_current_console(&video) || !video.v_baseAddr ||
           !video.v_width || !video.v_height || video.v_depth!=32 || video.v_rotate ||
           video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4 ||
           video.v_rowBytes>UINT64_MAX/video.v_height)return false;
        // sirius board fork: sirius-fb-wc=1 maps the scanout write-combined (Normal non-cacheable). On Device memory every 64-bit
        // store of the CPU copy reaches the bus alone, 9.45 MB a frame took 180-210 ms on SDM710; the dsb sy after the copy orders it
        // for the display engine, which reads memory directly.
        unsigned writeCombine=0;
        PE_parse_boot_argn("sirius-fb-wc",&writeCombine,sizeof(writeCombine));
        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,writeCombine==1?kIOMapWriteCombineCache:kIOMapInhibitCache);
        if(!mapping)return false;
        sirius_fb_scanout_cache=(uint32_t)(mapping->getMapOptions()&kIOMapCacheMask);
        bool valid=mapping->getVirtualAddress() && mapping->getPhysicalAddress()==video.v_baseAddr &&
                   mapping->getLength()==video.v_rowBytes*video.v_height;
        if(valid) {
            unsigned landscapeArg=0;
            PE_parse_boot_argn("kenzo-landscape",&landscapeArg,sizeof(landscapeArg));
            const bool landscape=(landscapeArg==1U && video.v_width<video.v_height);
            const uint32_t logW=landscape?(uint32_t)video.v_height:(uint32_t)video.v_width;
            const uint32_t logH=landscape?(uint32_t)video.v_width:(uint32_t)video.v_height;
            installBootDimensions(logW,logH);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=(width==logW && height==logH);
            if(valid) {
                OSSafeReleaseNULL(bootMapping);bootMapping=mapping;mapping=nullptr;primary=video.v_display==1;
                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);
            }
        }
        OSSafeReleaseNULL(mapping);return valid;
    }
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override { native_legacy_backend_guard(n,this,__builtin_return_address(0)); }
    LEAF(211)
    LEAF(245)
    LEAF(246)
    LEAF(306)
    LEAF(307)
    LEAF(338)
    LEAF(345)
#undef LEAF
};
OSDefineMetaClassAndStructors(NativeLegacyDisplay,IOMobileFramebufferLegacy)
IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}
extern "C" void native_legacy_gpu_complete(void *display,int status) {if(display)static_cast<NativeLegacyDisplay *>(display)->gpuComplete(status);}
