// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Dpu B1b in the kernel (sm8750-dpu=2; docs/drivers/dpu.md sections 4.2, 6 and 8): DpuFlip.h's Hw (the MDSS/DPU block mapped
// once; the apps SMMU's page 0 and the DPU bank's page, stores only to that bank; the MDSS SPI 83 through ArmCpu with Sm8750Irq.h's
// storm guard; the table memory; the surfaces' wired pages; level 3's test pattern), the boot arguments,
// the ladder on the survey's thread, the watch while a surface is on the panel, and the "Sm8750DpuFlip" platform function.
//   sm8750-dpu-flip=N      1 (default): the boot framebuffer's addresses flushed again, 3 times; 2: + the boot framebuffer 64 rows
//                         lower for 2 s and back; 3: + the DPU's SMMU bank in place (identity + windows), a test pattern through
//                         window 0 for 2 s, the fault status after a minute, the bank back as found; 4: the bank in place and the
//                         flips served to NativeGopDisplay (native-gop-display-flip=1)
//   sm8750-dpu-flush=MASK  the CTL_FLUSH bits of a flip (default 0: the pipes' own bits)
//   sm8750-dpu-cadence=S   a "cadence N:" line every S s of flips: latched-flip intervals, the clean, the latch wait (default 0: off)
//   sm8750-dpu-watch=S     the fault/underrun check while a surface is on the panel (default 10, 0 off; nothing wakes while the boot
//                         framebuffer is)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <vm/memory_types.h>
#include "DpuFlip.h"
#include "DpuFlipKernel.h"
#if !SM8750_DPU_COMMAND_PANEL
#include "DpuTiming.h"
#endif
#include <Sm8750Bandwidth.h>
#include <Sm8750DpClient.h>
#include "Sm8750Irq.h"
#include <Sm8750SmmuLock.h>

extern "C" task_t kernel_task;
extern "C" volatile int32_t sm8750_dpu_stage;
extern "C" uint64_t gPhysBase, gPhysSize;
extern "C" vm_offset_t phystokv_range(uint64_t pa, vm_size_t *length);
extern "C" boolean_t pmap_valid_page(ppnum_t pn);
extern "C" unsigned pmap_cache_attributes(ppnum_t pn);

#if SM8750_DPU_IOSURFACE_CACHE_MODE
class IOSurface;
uint32_t ioSurfaceCacheMode(const IOSurface *) __asm("__ZNK9IOSurface12getCacheModeEv");
#endif

extern "C" boolean_t pmap_valid_address(uint64_t);
extern "C" int arm_aperture_contains_pa(unsigned long long);

namespace sm8750dpu {
namespace smmu {
bool managedPage(uint64_t pa) { return pmap_valid_address(pa); }
uint64_t dramEnd() { return gPhysBase + gPhysSize; }
} // namespace smmu
namespace {

using sm8750irq::dsb;
using sm8750irq::rd32;
using sm8750irq::wr32;   // a store from a general register, never wzr (the trapped SMMU)

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vlog(fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  sm8750_dpu_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// The CPU caches over [p, p + n) cleaned to the point of coherency by VA (DC CVAC: what the DPU and the SMMU's walker read is in
// memory; a read-permission operation, so a read-only alias takes it), then DSB.
void cleanRange(const void *p, size_t n)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15), end = reinterpret_cast<uintptr_t>(p) + n;
  for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1); a < end; a += line) __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
  dsb();
}

IOMemoryMap *mapIo(uint64_t pa, uint64_t bytes)
{
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  return map;
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// A window owns the surface and wired backing.
struct Cookie {
  OSObject *surface;
  IOMemoryDescriptor *memory;
  bool prepared;
  unsigned references = 1;   // window, plus any in-flight readouts
};

bool aperturePage(uint64_t pa)
{
  // The allocator can supply pages outside the boot aperture after a server restart.
  // Use XNU's bank/hole map, also used by phystokv_range, rather than a contiguous envelope.
  return page_size == 4096 && !(pa & 4095) && arm_aperture_contains_pa(pa) &&
         pmap_valid_page(ppnum_t(pa >> 12));
}

// The 4 KiB pages of md (at most max); false with why when a segment is not 4 KiB aligned or there are too many.
bool listPages(IOMemoryDescriptor *md, uint64_t *pages, unsigned max, unsigned *count, const char **why)
{
  const uint64_t length = md->getLength();
  unsigned n = 0;
  for (uint64_t off = 0; off < length;) {
    const uint64_t remaining = length - off;
    IOByteCount seg = 0;
    const addr64_t pa = md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
    if (!pa || !seg) {
      *why = "no physical segment";
      return false;
    }
    if ((pa & 0xfffu) || (seg < remaining && (seg & 0xfffu))) {
      *why = "a segment not 4 KiB aligned";
      return false;
    }
    const uint64_t span = seg < remaining ? seg : remaining;
    const uint64_t pageCount = 1 + (span - 1) / 4096;
    if (pageCount > max - n) {
      *why = "more pages than a window";
      return false;
    }
    const uint64_t lastPage = (pageCount - 1) * 4096;
    if (lastPage > UINT64_MAX - pa) {
      *why = "physical segment address overflow";
      return false;
    }
    for (uint64_t i = 0; i < pageCount; ++i) pages[n++] = pa + i * 4096;
    off += span;
  }
  *count = n;
  if (!n) *why = "empty";
  return n != 0;
}

// ------------------------------------------------------------------------------------------------------------- the Hw
IOSimpleLock *volatile gIntrLock = nullptr;
IOLock *gTlbLock;   // the bank's TLB maintenance, one output at a time (Linux arm_smmu_device's cb_lock)

IOSimpleLock *ensureIntrLock()
{
  IOSimpleLock *lock = __atomic_load_n(&gIntrLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOSimpleLock *fresh = IOSimpleLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gIntrLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOSimpleLockFree(fresh);
  return lock;
}

// What the outputs' hardware objects have in common.
struct Block {
  // The MDSS block (0xae00000), the DPU behind it and the DSI hosts, one mapping. KernelHw reaches the first two.
  uintptr_t mdss = 0;
  // The apps SMMU: page 0 (IDR0/IDR2) and the DPU bank's page (the only page ever stored to).
  uintptr_t smmu0 = 0, bank = 0;
  uint32_t bankOff = 0;
  // The interrupt.
  sm8750irq::SpiLine line{};
  sm8750irq::MissGuard miss = sm8750irq::missGuard(3);
  bool attached = false;
  uint64_t deadCount = 0;   // the SPI's entries when it was declared lost: any entry since is a delivered interrupt again
};
constinit Block gBlock;

// The vsync of one output, written and called under gIntrLock.
struct Vsync {
  Sm8750DpuVsyncCallback callback = nullptr;
  void *context = nullptr;
  volatile uint64_t timeAbs = 0, seq = 0;
};

// One output's: its waits and what its interrupts left.
class KernelHw {
 public:
  uint64_t stores = 0, smmuStores = 0, refusedStores = 0;
  uint64_t readOnlyPrepares = 0;   // surfaces prepared kIODirectionOut because their own direction was refused
  sm8750irq::Waiter waiter{};
  volatile uint32_t sticky = 0;
  volatile uint64_t underruns = 0;   // underrun interrupts
  uint32_t seen = 0;
  Vsync vsync;

  uint32_t rd(uint64_t pa)
  {
    if (!gBlock.mdss || (pa & 3u) || pa < kMdss || pa > kMdp + kMdpBytes - 4) return 0xffffffffu;
    return rd32(gBlock.mdss + uintptr_t(pa - kMdss));
  }
  void wr(uint64_t pa, uint32_t v)
  {
    if (!gBlock.mdss || (pa & 3u) || ((pa < kMdp || pa > kMdp + kMdpBytes - 4) && !ubwc::isMdssWord(pa))) {   // nothing else outside the DPU
      ++refusedStores;
      return;
    }
    wr32(gBlock.mdss + uintptr_t(pa - kMdss), v);
    ++stores;
  }
  void barrier() { dsb(); }
  uint32_t smmuRd(uint32_t off)
  {
    if (off & 3u) return 0xffffffffu;
    if (gBlock.smmu0 && off < 0x1000) return rd32(gBlock.smmu0 + off);
    if (gBlock.bank && off >= gBlock.bankOff && off - gBlock.bankOff < 0x1000) return rd32(gBlock.bank + (off - gBlock.bankOff));
    return 0xffffffffu;
  }
  void smmuWr(uint32_t off, uint32_t v)
  {
    if (!gBlock.bank || (off & 3u) || off < gBlock.bankOff || off - gBlock.bankOff >= 0x1000) {   // the route (SMR, S2CR, CBAR, CBA2R) and other banks: never
      ++refusedStores;
      return;
    }
    Sm8750AppsSmmuGuard guard(0x44505531u);
    if (!guard.held) { ++refusedStores; return; }
    wr32(gBlock.bank + (off - gBlock.bankOff), v);
    dsb();
    ++smmuStores;
  }
  uint64_t nowUs() { return sm8750dpu::nowUs(); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }

  static void handler(void *);
  template <class Fn>
  void withTlbLock(Fn &&fn)
  {
    IOLockLock(gTlbLock);
    fn();
    IOLockUnlock(gTlbLock);
  }
  template <class Fn>
  void withIntrLock(Fn &&fn)
  {
    IOSimpleLock *lock = ensureIntrLock();
    if (!lock) {
      fn();
      return;
    }
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    fn();
    IOSimpleLockUnlockEnableInterrupt(lock, state);
  }
  uint64_t lastVsyncAbs() const { return __atomic_load_n(&vsync.timeAbs, __ATOMIC_ACQUIRE); }
  uint64_t lastVsyncSeq() const { return __atomic_load_n(&vsync.seq, __ATOMIC_ACQUIRE); }
  void attachIrq()
  {
    const uint32_t id = sm8750irq::intid(flip::kSpiMdss);
    const IOReturn r = gBlock.line.attach(id, false, &KernelHw::handler, nullptr);
    const uint32_t rb = gBlock.line.readback;
    gBlock.attached = r == kIOReturnSuccess;
    note("vsync: SPI %u (INTID %u, level) %s (%#x): readback %#x (group 1 %u, enabled %u, edge %u, priority %#x), router %#llx; %s",
         flip::kSpiMdss, id, gBlock.attached ? "attached" : "NOT attached", r, rb, rb & 1, (rb >> 1) & 1, (rb >> 2) & 1, (rb >> 8) & 0xff,
         (unsigned long long)gBlock.line.router, gBlock.attached ? (kPanelCommand ? "the panel's TE, a frame's start and its end wake a latch wait"
                                                                  : "INTF1's vsync wakes a latch wait, enabled only while a flush is pending")
                                                   : "CTL_FLUSH polled instead");
  }
  bool irqLive()
  {
    if (gBlock.miss.dead && gBlock.attached && gBlock.line.live() && gBlock.line.count() != gBlock.deadCount) {
      gBlock.miss.dead = false;
      gBlock.miss.run = 0;
      note("vsync: SPI 83 delivers again (count %llu): interrupt-driven waits again", (unsigned long long)gBlock.deadCount);
    }
    return gBlock.attached && gBlock.line.live() && !gBlock.miss.dead;
  }
  void irqMiss()
  {
    if (gBlock.miss.dead) return;
    if (gBlock.miss.miss()) {
      gBlock.deadCount = gBlock.line.count();
      note("vsync: %u pending vsyncs in a row not delivered (SPI 83 count %llu, %llu strays): polled until it delivers again", gBlock.miss.run,
           (unsigned long long)gBlock.deadCount, (unsigned long long)gBlock.line.strays);
    }
  }
  void irqDelivered() { gBlock.miss.delivered(); }
  uint64_t irqCount() const { return gBlock.attached ? gBlock.line.count() : 0; }
  uint32_t takeIrqBits() { return __atomic_exchange_n(&sticky, 0u, __ATOMIC_ACQ_REL); }
  void vsyncArm() { seen = waiter.now(); }
  bool waitVsync(uint32_t us)
  {
    if (!irqLive()) {
      IOSleep(1);
      return false;
    }
    const uint32_t ms = (us + 999) / 1000;
    const bool woke = waiter.wait(seen, ms ? ms : 1);
    seen = waiter.now();
    return woke;
  }

  void clean(const void *p, size_t n) { cleanRange(p, n); }

  // The tables: one physically contiguous, cacheable buffer (cleaned after every write), kept for the boot.
  IOBufferMemoryDescriptor *tableMemory = nullptr, *guardMemory = nullptr;
  bool contiguous(IOBufferMemoryDescriptor *&bmd, uint64_t bytes, uint64_t *pa)
  {
    if (!bmd)
      bmd = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
                                                                          IOOptionBits(kIOMemoryMapperNone), bytes, 16384);
    if (!bmd) return false;
    IOByteCount length = 0;
    *pa = bmd->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    return *pa && !(*pa & 0x3fffu) && length >= bytes && bmd->getBytesNoCopy();
  }
  bool allocTables(uint64_t **cpu, uint64_t *pa)
  {
    if (!contiguous(tableMemory, smmu::kTableBytes, pa)) return false;
    *cpu = static_cast<uint64_t *>(tableMemory->getBytesNoCopy());
    return true;
  }
  bool allocGuard(uint64_t *pa)
  {
    if (!contiguous(guardMemory, 16384, pa)) return false;
    bzero(guardMemory->getBytesNoCopy(), 16384);
    cleanRange(guardMemory->getBytesNoCopy(), 16384);
    return true;
  }

  uint64_t surfaceLength(const Sm8750DpuFlipRequest &r)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    return md ? md->getLength() : 0;
  }
  bool surfaceMap(const Sm8750DpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    OSObject *surface = static_cast<OSObject *>(r.surface);
    if (!md || !surface) {
      *why = "not an IOMemoryDescriptor";
      return false;
    }
    // The memory's own direction, read-only only when that is refused (Sm8750DpuFlipClient.h, sm8750PrepareSurface): a first prepare of
    // kIODirectionOut would mark WindowServer's frame "prepared read only" while its window keeps it, and NativeGopDisplay's copy of
    // it could not be prepared any more (2026-11-15: black copies for the rest of the boot after the first flips).
    const Sm8750Prepared how = sm8750PrepareSurface(
        [md](bool readOnly) { return md->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess; });
    if (how == sm8750PrepareNone) {
      *why = "prepare failed";
      return false;
    }
    if (how == sm8750PrepareReadOnly && readOnlyPrepares++ < 4)
      note("flip: a %llux%llu surface's memory could not be prepared with its own direction (prepared read-only elsewhere?): prepared "
           "read-only (%llu so far)", (unsigned long long)r.width, (unsigned long long)r.height, (unsigned long long)readOnlyPrepares);
    if (!listPages(md, pages, max, count, why)) {
      md->complete();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c) {
      md->complete();
      *why = "no memory";
      return false;
    }
    c->surface = surface;
    c->memory = md;
    c->prepared = true;
    c->references = 1;
    surface->retain();
    md->retain();
    *cookie = c;
    return true;
  }
  uint32_t surfaceCacheMode(void *cookie)
  {
    const Cookie *c = static_cast<Cookie *>(cookie);
    if (c->surface == c->memory && OSDynamicCast(IOBufferMemoryDescriptor, c->memory))
      return flip::bufferCacheMode(c->memory->getFlags());
#if SM8750_DPU_IOSURFACE_CACHE_MODE
    const auto *surface = c->surface->metaCast("IOSurface");
    return surface ? ioSurfaceCacheMode(reinterpret_cast<const IOSurface *>(surface)) : 0;
#else
    return 0;
#endif
  }
  flip::CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)
  {
    return flip::cachePages(count, [&](unsigned i) { return pages[i] & smmu::kOutMask; },
                            [](uint64_t pa, unsigned &attr) {
                              if (!aperturePage(pa)) return false;
                              attr = pmap_cache_attributes(ppnum_t(pa >> 12));
                              return true;
                            }, VM_WIMG_MASK, VM_WIMG_WCOMB);
  }
  bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes)
  {
    constexpr uint64_t window = smmu::kSurfaces.slotBytes > smmu::kExternalSurfaces.slotBytes ? smmu::kSurfaces.slotBytes : smmu::kExternalSurfaces.slotBytes;
    if (offset > window || bytes > window - offset) return false;
    // Use the same wired pages the DPU sees. The DRAM aperture is used solely for maintenance.
    // Bound each contiguous run and finish its DSB on the issuing CPU.
    while (bytes) {
      const uint64_t index = offset >> 12, inPage = offset & 4095;
      const uint64_t page = ptes[index] & smmu::kOutMask;
      if (!aperturePage(page)) return false;
      vm_size_t run = bytes < 4096 - inPage ? bytes : 4096 - inPage;
      for (unsigned i = 1; i < 64 && run < bytes; ++i) {
        const uint64_t next = ptes[index + i] & smmu::kOutMask;
        if (next != page + uint64_t(i) * 4096 || !aperturePage(next)) break;
        run += bytes - run < 4096 ? bytes - run : 4096;
      }
      const vm_offset_t va = phystokv_range(page + inPage, &run);
      if (!va || !run || run > bytes || run > UINTPTR_MAX - va) return false;
      disable_preemption();
      cleanRange(reinterpret_cast<const void *>(va), run);
      enable_preemption();
      offset += run;
      bytes -= run;
    }
    return true;
  }
  void surfaceRelease(void *cookie)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (!c || __atomic_sub_fetch(&c->references, 1, __ATOMIC_ACQ_REL)) return;
    if (c->prepared) c->memory->complete();   // a complete's direction only carries its error/valid flags: none here
    c->memory->release();
    c->surface->release();
    IOFree(c, sizeof(Cookie));
  }

  // Level 3: 3200x2136 'BGRA' at row 12800, eight vertical bars (white yellow cyan green magenta red blue black, NativeGopDisplay's
  // native-gop-display-bars), a 16-pixel white border, a 256x256 black-and-white checker of 32-pixel squares at the top left inside it.
  bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)
  {
    static const uint32_t bars[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    const uint64_t bytes = uint64_t(kPanelHeight) * kSplashStride;
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, (bytes + 16383) & ~16383ull, 16384);
    if (!b) return false;
    uint32_t *px = static_cast<uint32_t *>(b->getBytesNoCopy());
    for (uint32_t y = 0; y < kPanelHeight; ++y)
      for (uint32_t x = 0; x < kPanelWidth; ++x) {
        uint32_t v = bars[x * 8 / kPanelWidth];
        if (x < 16 || y < 16 || x >= kPanelWidth - 16 || y >= kPanelHeight - 16) v = 0xffffffff;
        else if (x < 16 + 256 && y < 16 + 256) v = (((x - 16) / 32 + (y - 16) / 32) & 1) ? 0xff000000 : 0xffffffff;
        px[size_t(y) * kPanelWidth + x] = v;
      }
    cleanRange(px, size_t(bytes));
    const char *why = nullptr;
    if (b->prepare(kIODirectionOut) != kIOReturnSuccess) {
      b->release();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c || !listPages(b, pages, max, count, &why)) {
      if (why) note("flip 3: the test buffer: %s", why);
      if (c) IOFree(c, sizeof(Cookie));
      b->complete(kIODirectionOut);
      b->release();
      return false;
    }
    b->retain();   // as surface and as memory: two references, as surfaceRelease drops them
    *c = Cookie{b, b, true};
    *cookie = c;
    return true;
  }

  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
  }
};

constinit flip::Shared gShared;
constinit KernelHw gHw;
constinit flip::Flipper<KernelHw> gFlipper(gHw, gShared);
#if SM8750_DPU_EXTERNAL
constinit KernelHw gExternalHw;    // its tableMemory: the external output's
constinit flip::Flipper<KernelHw, flip::ExternalOutput> gExternal(gExternalHw, gShared);
IOLock *volatile gExternalLock;    // the external output's flips, start and stop; taken alone or before gLock
volatile bool gExternalHeld;       // the DisplayPort driver works on hardware the display's power feeds; set only under gLock
bool gReclaiming, gFourPipes;  // external lock, and the panel lock (atomic hint to skip a contended lock) respectively
uint32_t gWideVote;              // source pixels per output frame, above the native vote
sm8750irq::Waiter gReturned;
sm8750irq::Waiter gPathReady;      // the panel's path serves (again)
#endif
IOLock *volatile gLock;
const OSSymbol *volatile gSymbol;
const OSSymbol *volatile gVsyncSymbol;
volatile bool gServing;            // step 4 ready: requests go to the engine (else refused without the lock)
volatile bool gPanelPaused;        // under gLock: no flips or watch while timing is stopped
sm8750irq::Waiter gWatch;           // the watch thread's wake-up: a surface came on the panel
IOService *gOwner;

void storeRaw(uint64_t pa, uint32_t v) { wr32(gBlock.mdss + uintptr_t(pa - kMdss), v); }

// An output's vsync interrupt on or off from the handler and the callers of vsyncFunction, both under gIntrLock.
template <class Output, class Engine>
void storeVsync(Engine &engine, bool on)
{
  if (on) {
    flip::intrClear(storeRaw, Output::kVsync);
    engine.intrEn |= Output::kVsync;
  } else {
    engine.intrEn &= ~Output::kVsync;
  }
  gShared.enabled[Output::kIndex] = engine.intrEn;
  flip::intrEnable(storeRaw, gShared.enabled[0] | gShared.enabled[1]);
  dsb();
}

// An output's interrupts, their status cleared by now.
template <class Output, class Engine>
void deliver(Engine &engine, KernelHw &hw, uint32_t bits, uint64_t at)
{
  __atomic_fetch_or(&hw.sticky, bits, __ATOMIC_RELEASE);
  if (bits & Output::kUnderrun) hw.underruns = hw.underruns + 1;
#if SM8750_DPU_COMMAND_PANEL
  if constexpr (Output::kCommand) {
    if (bits & engine.link.doneIrq()) engine.link.finished();
    else if (engine.link.overdue()) gWatch.kick();
  }
#endif
  if (bits & Output::kVsync) {
    IOSimpleLock *lock = __atomic_load_n(&gIntrLock, __ATOMIC_ACQUIRE);
    if (lock) IOSimpleLockLock(lock);
    const uint64_t seq = hw.vsync.seq + 1;
    hw.vsync.seq = seq;
    hw.vsync.timeAbs = at;
    if (engine.frameStarted()) storeVsync<Output>(engine, false);
    Sm8750DpuVsyncCallback cb = hw.vsync.callback;
    if (cb) cb(hw.vsync.context, at, seq);
    if (lock) IOSimpleLockUnlock(lock);
  }
  hw.waiter.kick();
}

void KernelHw::handler(void *)
{
  const uint64_t irqTs = mach_absolute_time();
  uint32_t bits = flip::serviceIrq([](uint64_t pa) { return gHw.rd(pa); }, storeRaw);
  dsb();
  if (!bits) {
    if (!gBlock.line.stray()) return;
    gHw.waiter.kick();   // a storm: the line is off at the GIC now, the waits poll
#if SM8750_DPU_EXTERNAL
    gExternalHw.waiter.kick();
#endif
    return;
  }
#if SM8750_DPU_EXTERNAL
  constexpr uint32_t external = flip::ExternalOutput::kVsync | flip::ExternalOutput::kUnderrun;
  if (bits & external) deliver<flip::ExternalOutput>(gExternal, gExternalHw, bits & external, irqTs);
  bits &= ~external;
  if (!bits) return;
#endif
  deliver<flip::PanelOutput>(gFlipper, gHw, bits, irqTs);
}

// The boot loader's table memory for the walk of a bank it translates (sm8750-dpu-smmu=3): pages mapped on demand, read only.
struct TablePage {
  uint64_t pa;
  IOMemoryMap *map;
};
TablePage gTablePages[16];
unsigned gTablePageCount;
uint64_t tableLoad64(uint64_t pa)
{
  if (pa & 7u) return 0;
  const uint64_t base = pa & ~0xfffull;
  uintptr_t va = 0;
  for (unsigned i = 0; i < gTablePageCount && !va; ++i)
    if (gTablePages[i].pa == base) va = uintptr_t(gTablePages[i].map->getVirtualAddress());
  if (!va && gTablePageCount < 16) {
    IOMemoryMap *map = mapIo(base, 0x1000);
    if (map) {
      gTablePages[gTablePageCount++] = {base, map};
      va = uintptr_t(map->getVirtualAddress());
    }
  }
  if (!va) return 0;
  return uint64_t(rd32(va + uintptr_t(pa & 0xfff))) | uint64_t(rd32(va + uintptr_t(pa & 0xfff) + 4)) << 32;
}

void publish(const char *what)
{
  if (!gOwner) return;
  OSString *s = OSString::withCString(what);
  if (s) {
    gOwner->setProperty("sm8750-dpu-b1b", s);
    s->release();
  }
}

}  // namespace

template <class Output, class Engine>
static IOReturn readShown(Engine &engine, IOLock *lock, Sm8750DpuScanoutRequest *request)
{
  if (!lock) return kIOReturnNotFound;   // no flip engine
  IOLockLock(lock);

  const auto target = engine.current;
  const int shown = engine.slots.shown;
  Cookie *cookie = nullptr;
  uint64_t offset = 0;
  if (target.surface && engine.state == flip::State::ready && unsigned(shown) < smmu::kSlots)
    cookie = static_cast<Cookie *>(engine.slots.slot[shown].cookie);
  // The diagnostic reader requires an IOSurface. Private A2D targets have no CPU mapping.
  if (cookie && cookie->surface == cookie->memory) cookie = nullptr;
  if (cookie) {
    offset = target.flagsStride ? target.flags - Output::kSurfaces.iova(unsigned(shown))
                                : (target.base - Output::kSurfaces.iova(unsigned(shown))) + uint64_t(target.sourceY) * target.stride + uint64_t(target.sourceX) * 4;
    __atomic_add_fetch(&cookie->references, 1, __ATOMIC_RELAXED);
  }
  const bool boot = Output::kPanel && flip::sameTarget(target, flip::Target{}) && engine.slots.pending < 0;
  IOLockUnlock(lock);
  if (!cookie && !boot) return kIOReturnNotReadable;

  IOMemoryMap *map = cookie ? cookie->memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly) : nullptr;
  IOMemoryMap *temporary = map;
  request->error = request->read(request->context, cookie ? cookie->surface : nullptr, map, offset, target.stride,
                                 cookie ? target.sourceWidth : 0, cookie ? target.sourceHeight : 0, target.flagsStride ? target.base - target.flags : 0);
  if (temporary) temporary->release();
  gHw.surfaceRelease(cookie);
  return kIOReturnSuccess;
}

IOReturn scanoutRead(Sm8750DpuScanoutRequest *request)
{
  if (!request || !request->read) return kIOReturnBadArgument;
#if SM8750_DPU_EXTERNAL
  if (request->output == kSm8750DpuExternal)
    return readShown<flip::ExternalOutput>(gExternal, __atomic_load_n(&gExternalLock, __ATOMIC_ACQUIRE), request);
#endif
  if (request->output != kSm8750DpuPanel) return kIOReturnBadArgument;
  return readShown<flip::PanelOutput>(gFlipper, __atomic_load_n(&gLock, __ATOMIC_ACQUIRE), request);
}

// The flip and slice workers share CTL_FLUSH. Hold this lock from staging through the latch.
IOLock *flipTransactionLock()
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOLock *fresh = IOLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOLockFree(fresh);
  return lock;
}

void flipInvalidateCleanEpochs()
{
  gFlipper.invalidateCleanEpochs();
}

uint32_t flipPendingUnderruns(bool clear)
{
  const uint32_t bits = clear ? __atomic_fetch_and(&gHw.sticky, ~flip::kUnderrunBits, __ATOMIC_ACQ_REL)
                              : __atomic_load_n(&gHw.sticky, __ATOMIC_ACQUIRE);
  return bits & flip::kUnderrunBits;
}

#if SM8750_DPU_EXTERNAL
static bool externalClient(bool redraw)
{
  bool ready = false;
  gExternalHw.withIntrLock([&] {
    auto &v = gExternalHw.vsync;
    ready = v.callback != nullptr;
    if (ready && redraw) v.callback(v.context, 0, 0);
  });
  return ready;
}
static void panelDemand()
{
  const bool full = !gFlipper.fitsPair(gFlipper.mode, gFlipper.current.sourceHeight);
  if (full == __atomic_load_n(&gFourPipes, __ATOMIC_RELAXED)) return;
  __atomic_store_n(&gFourPipes, full, __ATOMIC_RELEASE);
  if (!full && externalHeld()) externalClient(true);
}

// Called holding gLock, returns holding it. Only a transition to a four-pipe workload
// can wait for the other output. Neither output lock is held during the redraw.
static bool reclaim(unsigned mode, uint32_t sh)
{
  if (gPanelPaused || gFlipper.fitsPair(mode, sh)) return true;
  if (!gFlipper.compact) return !gFlipper.unlatched;
  IOLockUnlock(gLock);
  IOLockLock(gExternalLock);
  if (!gReclaiming && gExternal.scaleReady && gExternal.state == flip::State::ready) {
    gReclaiming = true;
    const auto seen = gReturned.now();
    const bool sent = externalClient(true);
    IOLockUnlock(gExternalLock);
    if (sent) gReturned.wait(seen, gExternal.cfg.latchMs);   // at most one flip budget, never assume success
    IOLockLock(gExternalLock);
    gReclaiming = false;
  }
  IOLockLock(gLock);
  const bool ok = !gPanelPaused && !gExternal.scaleReady && gFlipper.share(false);
  IOLockUnlock(gExternalLock);
  return ok;
}
#endif

void flipPanelBegin()
{
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
#if SM8750_DPU_EXTERNAL
    if (!gPanelPaused && externalHeld()) gFlipper.share(true);   // last opportunity before timing stops
#endif
    // Drain the current flip, then reject new ones while the panel worker runs. A panel that was on is stopped at its rate.
    if (!__atomic_exchange_n(&gPanelPaused, true, __ATOMIC_ACQ_REL) && gBlock.mdss && gFlipper.state == flip::State::ready) gFlipper.hold();
    gHw.withIntrLock([] {
      const bool off = gFlipper.vblank.disable();
      if (!gBlock.mdss || gFlipper.state != flip::State::ready) return;
      if (off) storeVsync<flip::PanelOutput>(gFlipper, false);
    });
    IOLockUnlock(lock);
  }
}

void flipPanelEnd(bool paused)
{
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
    __atomic_store_n(&gPanelPaused, paused, __ATOMIC_RELEASE);
    if (!paused) gFlipper.invalidateCleanEpochs();
    IOLockUnlock(lock);
    gWatch.kick();
#if SM8750_DPU_EXTERNAL
    if (!paused) gPathReady.kick();
#endif
  }
}

#if SM8750_DPU_COMMAND_PANEL
bool PanelLink::stop()
{
  IOLockLock(gLock);
  if (gFlipper.link.ready() && gFlipper.link.stop(gFlipper.wholeFlush())) return true;
  IOLockUnlock(gLock);
  return false;
}
void PanelLink::resume()
{
  gFlipper.link.resume();
  IOLockUnlock(gLock);
}
void PanelLink::dark()
{
  gFlipper.link.dark = true;
  IOLockUnlock(gLock);
}
bool PanelLink::show()
{
  IOLockLock(gLock);
  const bool sent = gFlipper.link.show(gFlipper.wholeFlush());
  return gFlipper.link.stop(gFlipper.wholeFlush()) && sent;
}
void PanelLink::setTeCount(uint32_t clocks) { gFlipper.link.setTeCount(clocks); }
void PanelLink::beforeFlush() { gFlipper.beforeFlush(gFlipper.programmed); }
void PanelLink::afterFlush() { gFlipper.afterFlush(); }

void flipCrash()
{
  if (gBlock.mdss) gFlipper.crashToBoot();
}
#endif

#if !SM8750_DPU_COMMAND_PANEL
namespace {
struct TimingIo {
  uint32_t rd(uint64_t pa) { return rd32(gBlock.mdss + uintptr_t(pa - kMdss)); }
  void wr(uint64_t pa, uint32_t v)
  {
    storeRaw(pa, v);
    dsb();
  }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  uint64_t nowUs() { return sm8750dpu::nowUs(); }
  uintptr_t irqOff() { return uintptr_t(ml_set_interrupts_enabled(FALSE)); }
  void irqRestore(uintptr_t s) { ml_set_interrupts_enabled(boolean_t(s)); }
  void waitVsync(uint32_t us) { gHw.waitVsync(us); }
  bool bandwidth(uint32_t kbps)
  {
    panelBandwidth(kbps);
    return !sm8750_bandwidth_settle();
  }
};
}  // namespace

IOReturn modeFunction(unsigned mode)
{
  if (mode >= sizeof kModes / sizeof kModes[0]) return kIOReturnBadArgument;
  if (!__atomic_load_n(&gServing, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
  const uint64_t request = nowUs();
  IOLockLock(gLock);
  const uint64_t locked = nowUs();
#if SM8750_DPU_EXTERNAL
  if (!gPanelPaused) gFlipper.settle();
  if (gFlipper.unlatched || !reclaim(mode, gFlipper.current.sourceHeight)) {
    IOLockUnlock(gLock);
    return kIOReturnNotReady;
  }
#endif
  const uint64_t ready = nowUs();
  uint64_t start = ready, end = ready;
  const unsigned from = gFlipper.mode;
  const bool asleep = gPanelPaused;
  const char *why = nullptr;
  if (!asleep && mode != from) {
    TimingIo io;
    gFlipper.hold();
    start = nowUs();
    why = timing::change(io, unsigned(gFlipper.path.ctl), kModes[from], kModes[mode]);
    end = nowUs();
    if (!why) gFlipper.mode = mode;
    gFlipper.vsyncOff();
#if SM8750_DPU_EXTERNAL
    panelDemand();
#endif
  }
  IOLockUnlock(gLock);
  if (asleep) return kIOReturnNotReady;
  note("panel: %u Hz -> %u Hz: %s (us: lock %llu, settle/reclaim %llu, hold %llu, timing %llu)",
       kModes[from].hz, kModes[mode].hz, why ? why : "done", (unsigned long long)(locked - request),
       (unsigned long long)(ready - locked), (unsigned long long)(start - ready), (unsigned long long)(end - start));
  return why ? kIOReturnIOError : kIOReturnSuccess;
}
#endif

#if SM8750_DPU_EXTERNAL
static IOLock *externalLock()
{
  IOLock *lock = __atomic_load_n(&gExternalLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOLock *fresh = IOLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gExternalLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOLockFree(fresh);
  return lock;
}

// No sink, or it is on its way in another mode: the caller keeps the frame for the next one.
static void externalFlip(Sm8750DpuFlipRequest &r, bool producerComplete)
{
  IOLock *lock = __atomic_load_n(&gExternalLock, __ATOMIC_ACQUIRE);
  if (lock) IOLockLock(lock);
  if (lock && gExternal.state == flip::State::ready) {
    const bool before = gExternal.watching();
    const auto &t = gExternal.layout.timing;
    const bool base = !r.keepBase && r.surface;
    const bool scaled = base && (r.sourceWidth != t.width || r.sourceHeight != t.height || r.sourceX || r.sourceY);
    const uint32_t wide = scaled && (r.sourceWidth > t.width || r.sourceHeight > t.height) ?
        (r.sourceWidth > t.width ? r.sourceWidth : t.width) * (r.sourceHeight > t.height ? r.sourceHeight : t.height) : 0;
    if (gExternal.unlatched) gExternal.waitLatch(0, gExternal.pendingFlushMask);
    gExternal.settle();
    if (base && (r.outputWidth != t.width || r.outputHeight != t.height)) {
      r.result = kSm8750DpuFlipPaused;
    } else if (gExternal.unlatched) {
      r.result = kSm8750DpuFlipLatch;
    } else {
      bool admit = !scaled;
      if (scaled && !gReclaiming && gExternal.canScale(r.sourceWidth, r.sourceHeight) &&
          !flip::checkSurface(r, t.width, t.height, smmu::kExternalSurfaces.slotBytes).result) {
        if (!gExternal.scaleReady && !__atomic_load_n(&gFourPipes, __ATOMIC_ACQUIRE) && externalClient(false)) {
          IOLockLock(gLock);
          gExternal.scaleReady = gPanelPaused ? gFlipper.compact && !gFlipper.unlatched : gFlipper.share(true);
          IOLockUnlock(gLock);
        }
        admit = gExternal.scaleReady;
        if (admit && wide > gWideVote) {
          externalBandwidth(t, r.sourceWidth, r.sourceHeight);
          admit = !sm8750_bandwidth_settle();
          if (admit) gWideVote = wide;
          else externalBandwidth(t, gExternal.current.sourceWidth, gExternal.current.sourceHeight);
        }
      }
      if (admit) gExternal.request(r, producerComplete);
      else r.result = kSm8750DpuFlipSize;
      if (!gExternal.unlatched && !gExternal.usingVig() && gExternal.scaleReady) {
        gExternal.scaleReady = false;
        gReturned.kick();
      }
      if (!r.keepBase && wide < gWideVote && r.result == kSm8750DpuFlipShown) {
        externalBandwidth(t, r.sourceWidth, r.sourceHeight);
        gWideVote = wide;
      }
    }
    if (gExternal.watching() && !before) gWatch.kick();
  } else {
    r.result = kSm8750DpuFlipPaused;
    r.latchUs = r.workUs = 0;
    r.latched = 0;
    r.latchTimeAbs = r.latchSeq = 0;
  }
  if (lock) IOLockUnlock(lock);
}

static bool externalRunning() { return gExternal.state == flip::State::ready; }
bool externalHeld() { return __atomic_load_n(&gExternalHeld, __ATOMIC_ACQUIRE); }

// Once the panel's path serves and is not asleep: the display's power stays from here on (sleepScanoutPreSleep looks after it paused
// the path). The caller asks again for as long as it has a display to show.
static IOReturn holdPath(uint32_t ms)
{
  const uint64_t until = nowUs() + uint64_t(ms) * 1000;
  for (;;) {
    const uint32_t seen = gPathReady.now();
    if (__atomic_load_n(&gServing, __ATOMIC_ACQUIRE)) {
      IOLockLock(gLock);
      const bool held = !gPanelPaused;
      if (held) __atomic_store_n(&gExternalHeld, true, __ATOMIC_RELEASE);
      IOLockUnlock(gLock);
      if (held) return kIOReturnSuccess;
    }
    const uint64_t now = nowUs();
    if (now >= until) return kIOReturnNotReady;
    gPathReady.wait(seen, uint32_t((until - now + 999) / 1000));
  }
}

IOReturn outputFunction(Sm8750DpuOutputRequest *r)
{
  if (!r || r->size < sizeof(Sm8750DpuOutputRequest) || r->version != kSm8750DpuOutputVersion) return kIOReturnBadArgument;
  if (r->op == kSm8750DpuOutputStart && !sm8750DpuMixers(r->timing)) return kIOReturnUnsupported;
  IOLock *lock = externalLock();
  if (!lock) return kIOReturnNoMemory;
  if (r->op == kSm8750DpuOutputHold) return holdPath(1000);
  IOReturn result = kIOReturnSuccess;
  IOLockLock(lock);
  switch (r->op) {
    case kSm8750DpuOutputRelease:
      __atomic_store_n(&gExternalHeld, false, __ATOMIC_RELEASE);
      break;
    case kSm8750DpuOutputStart: {
      if (gExternal.state == flip::State::failed && !gExternal.stop()) { result = kIOReturnTimeout; break; }
      if (gExternal.state != flip::State::off) { result = kIOReturnNotReady; break; }
      gWideVote = 0;
      gExternal.scaleReady = false;
      if (!gExternal.pages) gExternal.pages = static_cast<uint64_t *>(IOMalloc(smmu::kExternalSurfaces.slotPages() * sizeof(uint64_t)));
      gExternal.cfg.watchS = gFlipper.cfg.watchS;
      gExternal.cfg.summaryS = gFlipper.cfg.summaryS;
      gExternalHw.underruns = 0;
      externalBandwidth(r->timing);
      if (!externalHeld() || sm8750_bandwidth_settle() || !gExternal.start(r->timing, kExternalMixer)) {
        externalBandwidth({});
        result = kIOReturnError;
      }
      break;
    }
    case kSm8750DpuOutputStop: {
      const bool clean = gExternal.stop();
      if (!clean) result = kIOReturnTimeout;
      if (clean || !gExternal.scaleReady) {
        gWideVote = 0;
        gExternal.scaleReady = false;
        gReturned.kick();
        externalBandwidth({});
        IOLockLock(gLock);
        if (!gPanelPaused && gFlipper.compact) gFlipper.share(false);
        IOLockUnlock(gLock);
      }
      break;
    }
    default: result = kIOReturnBadArgument;
  }
  IOLockUnlock(lock);
  if (r->op == kSm8750DpuOutputStart || r->op == kSm8750DpuOutputStop) {
    note("external output: %s %ux%u (%u kHz, %u mixers from LM%u): %#x", r->op == kSm8750DpuOutputStart ? "start" : "stop", r->timing.width,
         r->timing.height, r->timing.pixelKhz, gExternal.layout.mixers, kExternalMixer, result);
    gWatch.kick();
  }
  return result;
}
#endif

bool flipFunction(const OSSymbol *name, void *request, void *handoff, IOReturn *result)
{
  const OSSymbol *ours = __atomic_load_n(&gSymbol, __ATOMIC_ACQUIRE);
  if (!name || !ours || !name->isEqualTo(ours)) return false;
  Sm8750DpuFlipRequest *r = static_cast<Sm8750DpuFlipRequest *>(request);
  *result = kIOReturnSuccess;
  if (!r || r->size < sizeof(Sm8750DpuFlipRequest) || r->version != kSm8750DpuFlipVersion) {
    if (r && sm8750DpuFlipResultFits(r->size)) r->result = kSm8750DpuFlipVersionMismatch;
    *result = kIOReturnBadArgument;
    return true;
  }
#if SM8750_DPU_EXTERNAL
  if (r->output == kSm8750DpuExternal) {
    externalFlip(*r, reinterpret_cast<uintptr_t>(handoff) == kSm8750DpuFlipProducerComplete);
    return true;
  }
#endif
  if (r->output != kSm8750DpuPanel) {
    *result = kIOReturnBadArgument;
    return true;
  }
  if (!__atomic_load_n(&gServing, __ATOMIC_ACQUIRE)) {   // not serving: nothing on the panel but the boot framebuffer
    r->result = (r->surface || r->keepBase) ? kSm8750DpuFlipOff : kSm8750DpuFlipShown;
    r->latchUs = r->workUs = 0;
    r->latched = 0;
    r->latchTimeAbs = r->latchSeq = 0;
    return true;
  }
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  if (__atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE)) {
    r->result = kSm8750DpuFlipPaused;
    r->latchUs = r->workUs = 0;
    r->latched = 0;
    r->latchTimeAbs = r->latchSeq = 0;
    IOLockUnlock(lock);
    return true;
  }
#if SM8750_DPU_EXTERNAL
  gFlipper.settle();
  if (!r->keepBase && !reclaim(gFlipper.mode, r->sourceHeight)) {
    r->result = kSm8750DpuFlipOff;
    IOLockUnlock(lock);
    return true;
  }
#endif
  const bool before = gFlipper.watching();
  gFlipper.request(*r, reinterpret_cast<uintptr_t>(handoff) == kSm8750DpuFlipProducerComplete);
#if SM8750_DPU_EXTERNAL
  panelDemand();
#endif
  const bool after = gFlipper.watching();
  IOLockUnlock(lock);
  if (after && !before) gWatch.kick();
  return true;
}

// serving(): whether the output's vsync interrupt may be enabled, asked under the lock its stop takes.
template <class Output, class Engine, class Serving>
static IOReturn vsyncRequest(Engine &engine, KernelHw &hw, Serving serving, Sm8750DpuVsyncRequest *r)
{
  IOReturn result = kIOReturnSuccess;
  const auto quiet = [&] {
    engine.vblankKeepFrames = 0;
    engine.vblank.idleLeft = 0;
    if (!engine.vblank.flipBusy && engine.vblank.enabled && gBlock.mdss && engine.state == flip::State::ready) {
      engine.vblank.enabled = false;
      storeVsync<Output>(engine, false);
      engine.still(true);
    }
  };
  const bool irqLive = hw.irqLive();
  hw.withIntrLock([&] {
    const bool live = irqLive && serving();
    switch (r->op) {
      case kSm8750DpuVsyncRegister:
        hw.vsync.callback = r->callback;
        hw.vsync.context = r->context;
        if (!r->callback) quiet();
        break;
      case kSm8750DpuVsyncActivity: {
        const uint32_t frames = r->idleFrames ? r->idleFrames : kSm8750DpuVsyncOffFrames;
        engine.vblankKeepFrames = frames;
        if (live && engine.vblank.activity(frames)) {
          storeVsync<Output>(engine, true);
          engine.still(false);
        }
        break;
      }
      case kSm8750DpuVsyncDisable: quiet(); break;
      case kSm8750DpuVsyncQuery: break;
      default: result = kIOReturnBadArgument; return;
    }
    r->timestampAbs = hw.vsync.timeAbs;
    r->seq = hw.vsync.seq;
    r->irqLive = live ? 1u : 0u;
    r->active = engine.vblank.enabled ? 1u : 0u;
  });
  return result;
}

static bool panelServing()
{
  return __atomic_load_n(&gServing, __ATOMIC_ACQUIRE) && !__atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE);
}

bool vsyncFunction(const OSSymbol *name, void *request, IOReturn *result)
{
  if (!name) return false;
  const OSSymbol *ours = __atomic_load_n(&gVsyncSymbol, __ATOMIC_ACQUIRE);
  if (ours ? !name->isEqualTo(ours) : !name->isEqualTo(kSm8750DpuVsyncFunction)) return false;
  Sm8750DpuVsyncRequest *r = static_cast<Sm8750DpuVsyncRequest *>(request);
  if (!r || r->size < sizeof(Sm8750DpuVsyncRequest) || r->version != kSm8750DpuVsyncVersion) {
    *result = kIOReturnBadArgument;
    return true;
  }
  if (!ensureIntrLock()) {
    *result = kIOReturnNoMemory;
    return true;
  }
#if SM8750_DPU_EXTERNAL
  if (r->output == kSm8750DpuExternal) {
    *result = vsyncRequest<flip::ExternalOutput>(gExternal, gExternalHw, externalRunning, r);
    return true;
  }
#endif
  if (r->output != kSm8750DpuPanel) {
    *result = kIOReturnBadArgument;
    return true;
  }
  *result = vsyncRequest<flip::PanelOutput>(gFlipper, gHw, panelServing, r);
  return true;
}

IOReturn steadyFunction(bool on)
{
  if (!ensureIntrLock()) return kIOReturnNoMemory;
  const bool irqLive = gHw.irqLive();
  gHw.withIntrLock([&] {
    gFlipper.steady = on;
    if (!irqLive || !panelServing()) return;
    if (gFlipper.vblank.activity(kSm8750DpuVsyncOffFrames)) storeVsync<flip::PanelOutput>(gFlipper, true);
    gFlipper.still(false);
  });
  return kIOReturnSuccess;
}

namespace {

int cleanSkipSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  int value = !gFlipper.cfg.forceFullClean;
  IOLockUnlock(lock);
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  IOLockLock(lock);
  gFlipper.cfg.forceFullClean = !value;
  ++gFlipper.st.cleanPolicyWrites;
  // Restart epoch qualification even for a slot that is idle during the control.
  flipInvalidateCleanEpochs();
  IOLockUnlock(lock);
  return 0;
}

// What the registry shows of the flipper, copied under the flip lock.
struct WatchState {
  flip::Stats st;
  uint64_t smmuFaults, refusedStores;
  bool cursorReady;
  uint32_t frames;
};
WatchState watchState()
{
  return {gFlipper.st, gFlipper.smmuFaults(), gHw.refusedStores, gFlipper.cursorReady, gPanelPaused ? 0 : gFlipper.frames()};
}
#if SM8750_DPU_EXTERNAL
// The external output's watch, and its counts in the registry.
bool watchExternal()
{
  IOLock *lock = __atomic_load_n(&gExternalLock, __ATOMIC_ACQUIRE);
  if (!lock) return false;
  IOLockLock(lock);
  const bool running = externalRunning();
  if (running) gExternal.watch();
  const bool watching = running && gExternal.watching();
  const uint32_t frames = running ? gExternal.frames() : 0;
  const flip::Stats st = gExternal.st;
  IOLockUnlock(lock);
  if (!gOwner) return watching;
  gOwner->setProperty("sm8750-dpu-external", running);
  gOwner->setProperty("sm8750-dpu-external-frames", frames, 32);
  gOwner->setProperty("sm8750-dpu-external-flips", st.flips, 64);
  gOwner->setProperty("sm8750-dpu-external-cursor-flips", st.cursorFlips, 64);
  gOwner->setProperty("sm8750-dpu-external-underruns", gExternalHw.underruns, 64);
  gOwner->setProperty("sm8750-dpu-external-latch-timeouts", st.latchTimeouts, 64);
  gOwner->setProperty("sm8750-dpu-external-smmu-faults", gExternal.smmuFaults(), 64);
  return watching;
}
#endif
void publishWatchProperties(const WatchState &w)
{
  if (!gOwner) return;
  gOwner->setProperty("sm8750-dpu-latch-timeouts", w.st.latchTimeouts, 64);
  gOwner->setProperty("sm8750-dpu-late-latches", w.st.lateLatches, 64);
  gOwner->setProperty("sm8750-dpu-underruns", w.st.underruns, 64);
  gOwner->setProperty("sm8750-dpu-smmu-faults", w.smmuFaults, 64);
  gOwner->setProperty("sm8750-dpu-refused-stores", w.refusedStores, 64);
  gOwner->setProperty("sm8750-dpu-cursor-ready", w.cursorReady);
  gOwner->setProperty("sm8750-dpu-cursor-flips", w.st.cursorFlips, 64);
  gOwner->setProperty("sm8750-dpu-cursor-only-flips", w.st.cursorOnlyFlips, 64);
  gOwner->setProperty("sm8750-dpu-cursor-maps", w.st.cursorMaps, 64);
  gOwner->setProperty("sm8750-dpu-frames", w.frames, 32);
  gOwner->setProperty("sm8750-dpu-flips", w.st.flips, 64);
  gOwner->setProperty("sm8750-dpu-compressed-flips", w.st.compressedFlips, 64);
  gOwner->setProperty("sm8750-dpu-decode-errors", w.st.decodeErrors, 64);
}

// The mixers' signatures of one frame. The external output's are left out when it stops meanwhile.
int misrSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return ENODEV;
  IOLockLock(lock);
  if (!gBlock.mdss || __atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE)) {
    IOLockUnlock(lock);
    return EAGAIN;
  }
  unsigned mixers = cursor::kMixers;
#if SM8750_DPU_EXTERNAL
  if (externalRunning()) mixers += gExternal.layout.mixers;
#endif
  const auto reg = [](unsigned m, uint32_t off) {
#if SM8750_DPU_EXTERNAL
    if (m >= cursor::kMixers) m += kExternalMixer - cursor::kMixers;
#endif
    return kMdp + kLmBase + kLmStride * m + off;
  };
  const uint64_t t0 = nowUs();
  for (unsigned m = 0; m < mixers; ++m) gHw.wr(reg(m, kLmMisrCtrl), kMisrStatusClear);
  gHw.barrier();
  for (unsigned m = 0; m < mixers; ++m) gHw.wr(reg(m, kLmMisrCtrl), kMisrFrameCount | kMisrEnable | kMisrFreeRun);
  gHw.barrier();
  bool done = false;
  uint32_t ctrl[6] = {}, sig[6] = {};
  IOSleep(12);
  for (unsigned tries = 0; tries < 30; ++tries) {
    done = true;
    for (unsigned m = 0; m < mixers; ++m) {
      ctrl[m] = gHw.rd(reg(m, kLmMisrCtrl));
      if (!(ctrl[m] & kMisrStatus)) done = false;
    }
    if (done) break;
    IOSleep(2);
  }
  for (unsigned m = 0; m < mixers; ++m) {
    sig[m] = gHw.rd(reg(m, kLmMisrSig));
    gHw.wr(reg(m, kLmMisrCtrl), 0);
  }
  gHw.barrier();
  const uint32_t ms = uint32_t((nowUs() - t0) / 1000);
  const WatchState watched = watchState();
  IOLockUnlock(lock);
  publishWatchProperties(watched);
  char out[256];
  size_t n = size_t(snprintf(out, sizeof out, "ok=%u lm0=%08x lm1=%08x lm2=%08x lm3=%08x ctrl=%08x,%08x,%08x,%08x ms=%u", unsigned(done), sig[0],
                             sig[1], cursor::kMixers == 4 ? sig[2] : 0, cursor::kMixers == 4 ? sig[3] : 0, ctrl[0], ctrl[1],
                             cursor::kMixers == 4 ? ctrl[2] : 0, cursor::kMixers == 4 ? ctrl[3] : 0, ms));
  for (unsigned m = cursor::kMixers; m < mixers; ++m)
    n += size_t(snprintf(out + n, sizeof out - n, " external%u=%08x", m - cursor::kMixers, sig[m]));
  return SYSCTL_OUT(req, out, strlen(out) + 1);
}

void registerCleanSkipSysctl()
{
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "sm8750_dpu_clean_skip";
  oid.oid_handler = cleanSkipSysctl;
  oid.oid_fmt = "I";
  oid.oid_descr = "Sm8750Dpu WC-clean policy (0 full clean, 1 conditional)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);

  static struct sysctl_oid oidMisr;
  oidMisr.oid_parent = &sysctl__machdep_children;
  oidMisr.oid_number = OID_AUTO;
  oidMisr.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oidMisr.oid_name = "sm8750_dpu_misr";
  oidMisr.oid_handler = misrSysctl;
  oidMisr.oid_fmt = "A";
  oidMisr.oid_descr = "Sm8750Dpu's mixers' hardware pixel MISR signatures";
  oidMisr.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oidMisr);
}

}  // namespace

void flipRun(IOService *owner, const Survey &s, const SmmuSurvey &m, uint32_t smmuLevel)
{
  using sm8750irq::bootArg;
  gOwner = owner;
  flip::Config &cfg = gFlipper.cfg;
  cfg.level = bootArg("sm8750-dpu-flip", 1);
  if (cfg.level < 1) cfg.level = 1;
  if (cfg.level > 4) cfg.level = 4;
  cfg.flush = bootArg("sm8750-dpu-flush", 0);
  cfg.underrun = cfg.level < 4;   // serving counts underruns per frame (DpuFlip.h)
  cfg.summaryS = bootArg("sm8750-dpu-status", 0) ? 60 : 0;
  cfg.watchS = bootArg("sm8750-dpu-watch", 10);
  if (cfg.watchS > 3600) cfg.watchS = 3600;
  cfg.cadenceS = bootArg("sm8750-dpu-cadence", 0);
  if (cfg.cadenceS > 3600) cfg.cadenceS = 3600;
  stage(6, "B1b: zero-copy flips (docs/drivers/dpu.md section 8)");
  note("B1b: sm8750-dpu-flip=%u irq=%u flush=%#x underrun-stops-ladder=%u latch=%u ms watch=%u s smmu=%u cadence=%u s", cfg.level,
       cfg.irq, cfg.flush, cfg.underrun, cfg.latchMs, cfg.watchS, smmuLevel, cfg.cadenceS);
  IOMemoryMap *mdss = mapIo(kMdss, kDsi[1] + kDsiBytes - kMdss);
  if (!mdss) {
    stage(-6, "B1b: the MDSS/DPU block does not map");
    publish("failed: no mapping");
    return;
  }
  gBlock.mdss = uintptr_t(mdss->getVirtualAddress());
  // The SMMU pages: page 0, and the bank the survey found for stream 0x800 (its page is the only one ever stored to).
  bool identity = false;
  const SmmuEntry *e = nullptr;
  for (unsigned i = 0; i < m.count && !e; ++i)
    if (smrCovers(m.found[i].smr, kStreamDpu)) e = &m.found[i];
  if (cfg.level >= 3 && e && !m.error && ((e->s2cr >> 16) & 3u) == 0 && (e->s2cr & 0xffu) < m.banks) {
    IOMemoryMap *p0 = mapIo(kSmmu, 0x1000);
    gBlock.bankOff = (m.pages + (e->s2cr & 0xffu)) * 4096;
    IOMemoryMap *pb = gBlock.bankOff + 0x1000 <= kSmmuBytes ? mapIo(kSmmu + gBlock.bankOff, 0x1000) : nullptr;
    if (!p0 || !pb) {
      stage(-6, "B1b: the SMMU's page 0 or the DPU bank's page does not map");
      publish("failed: SMMU pages");
      return;
    }
    gBlock.smmu0 = uintptr_t(p0->getVirtualAddress());
    gBlock.bank = uintptr_t(pb->getVirtualAddress());
    if (route(m) == Route::bankOn) {
      if (smmuLevel >= 3) {
        unsigned walks = 0;
        uint64_t bad = 0;
        identity = flip::splashIdentity(e->bank, tableLoad64, &walks, &bad);
        if (identity) note("B1b: the boot loader's tables map the boot framebuffer to itself (%u walks)", walks);
        else note("B1b: the boot loader's tables do NOT map the boot framebuffer to itself (first at iova %#llx, %u walks)", (unsigned long long)bad, walks);
      } else {
        note("B1b: the DPU's bank translates (the boot loader's tables): sm8750-dpu-smmu=3 walks them before it is taken over");
      }
    }
  }
  IOLock *lock = flipTransactionLock();
  const OSSymbol *symbol = OSSymbol::withCStringNoCopy(kSm8750DpuFlipFunction);
  const OSSymbol *vsyncSym = OSSymbol::withCStringNoCopy(kSm8750DpuVsyncFunction);
  gTlbLock = IOLockAlloc();
  if (!lock || !gTlbLock || !ensureIntrLock() || !symbol || !vsyncSym) {
    stage(-6, "B1b: no lock");
    publish("failed: no lock");
    return;
  }
  __atomic_store_n(&gSymbol, symbol, __ATOMIC_RELEASE);
  __atomic_store_n(&gVsyncSymbol, vsyncSym, __ATOMIC_RELEASE);
  if (cfg.level == 4) registerCleanSkipSysctl();   // machdep.sm8750_dpu_clean_skip=0: every flip cleans whole
  gFlipper.pages = static_cast<uint64_t *>(IOMalloc(smmu::kSurfaces.slotPages() * sizeof(uint64_t)));   // kept for the boot
  stage(7, cfg.level == 1 ? "B1b step 1: the boot framebuffer's addresses flushed again"
           : cfg.level == 2 ? "B1b step 2: the boot framebuffer shifted by 64 rows and back"
           : cfg.level == 3 ? "B1b step 3: the DPU's SMMU bank in place and a test pattern"
                            : "B1b step 4: the DPU's SMMU bank in place and flips for NativeGopDisplay");
  IOLockLock(lock);
  const bool ok = gFlipper.ladder(s, m, identity);
  const bool ready = gFlipper.state == flip::State::ready;
#if !SM8750_DPU_COMMAND_PANEL
  if (ready) {
    TimingIo io;
    gFlipper.stretches = gHw.irqLive() && timing::prepareStill(io, unsigned(gFlipper.path.ctl), kModes[gFlipper.mode]);
    note("panel: a still picture %s", gFlipper.stretches ? "slows the refresh" : "keeps the refresh: the timing engines did not take the words");
  }
#endif
  IOLockUnlock(lock);
  note("B1b: %llu DPU stores, %llu SMMU stores (all to bank page %#x), %llu refused stores", (unsigned long long)gHw.stores,
       (unsigned long long)gHw.smmuStores, gBlock.bankOff, (unsigned long long)gHw.refusedStores);
  char what[160];
  snprintf(what, sizeof what, "step %u %s%s%s", cfg.level, ok ? (ready ? "serving" : "passed") : "failed", gFlipper.failure ? ": " : "",
           gFlipper.failure ? gFlipper.failure : "");
  publish(what);
  if (!ok) {
    stage(-7, "B1b: a step failed (the lines above say which); the boot framebuffer stays");
    return;
  }
  stage(8, ready ? "B1b: serving" : "B1b: done");
  if (!ready) return;
#if SM8750_DPU_EXTERNAL
  uint64_t tables = 0;
  if (sm8750DpMode() != kSm8750DpOff) {   // now: this much contiguous memory is there at boot
    if (gExternalHw.contiguous(gExternalHw.tableMemory, smmu::kExternalTableBytes, &tables))
      smmu::addExternal(gShared.tables, static_cast<uint64_t *>(gExternalHw.tableMemory->getBytesNoCopy()), tables, cleanRange);
    else
      note("external output: no memory for its tables (%u pages, physically contiguous)", smmu::kExternalTablePages);
  }
#endif
  __atomic_store_n(&gServing, true, __ATOMIC_RELEASE);
#if SM8750_DPU_EXTERNAL
  gPathReady.kick();
#endif
  // The watch: every sm8750-dpu-watch s while a surface is on the panel, else asleep until one is (an idle desktop on the boot
  // framebuffer wakes nothing here).
  for (;;) {
    const uint32_t seen = gWatch.now();   // before the look: a surface shown after it wakes the wait below
    IOLockLock(lock);
    const bool paused = __atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE);
    if (!paused) gFlipper.watch();
    bool watching = !paused && gFlipper.watching();
    const WatchState watched = watchState();
    IOLockUnlock(lock);
    publishWatchProperties(watched);
#if SM8750_DPU_EXTERNAL
    watching |= watchExternal();
#endif
    gWatch.wait(seen, watching ? cfg.watchS * 1000 : 3600u * 1000);
  }
}

}  // namespace sm8750dpu
