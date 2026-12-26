// SPDX-License-Identifier: BSD-2-Clause-Patent
// The SM8750 DisplayPort driver: what the USB-C port has for a display and the client's wishes in, DpOutput.h's sequences out, in the
// port's passes (Sm8750UsbcPort.h). Boot argument sm8750-dp (Sm8750DpClient.h): at 0, or on a board without an external display, it
// writes no register.
// Copyright (c) 2026 hvp4cjj6yj
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <Sm8750DpClient.h>
#include <Sm8750MmVotes.h>
#include <Sm8750UsbcPort.h>
#include "DpBoard.h"
#include "DpOutput.h"
#include "Sm8750RpmhVote.h"

extern "C" {   // Sm8750Gpu
extern volatile uint32_t sm8750_mm_votes_owner;
extern volatile uint32_t sm8750_mm_votes[32];
}

namespace {

using namespace sm8750dp;

constexpr uint64_t kCmdDb = 0x81c60000;
constexpr uint32_t kCmdDbBytes = 0x20000;
constexpr uint32_t kMmTag = 0x44505458;     // "DPTX"
constexpr uint32_t kMmcxNeed = 0x140;       // NOM_L1, the display subsystem's own (DpuSlices.cpp kMmcxNeed)

struct Window {
    uint64_t base;
    uint32_t bytes;
    uintptr_t va = 0;
};

// DpOutput's Host.
struct DpHost {
    IOService *volatile dpu = nullptr;
    IOLock *lock = nullptr;
    Sm8750DpClient client = {};
    void *context = nullptr;
    Sm8750DpSoundClient soundClient = {};
    void *soundContext = nullptr;
    volatile bool soundOn = false;
    void (*withdrawn)(IOService *) = nullptr;
    IOService *owner = nullptr;
    // DpBlock's order.
    Window windows[3] = {{0x0af00000, 0x9000}, {0x088e8000, 0x4000}, {0x0af54000, 0x3000}};
    Sm8750MmArc mmcx = {};
    Sm8750MmVotes votes = {};
    bool prepared = false;

    uint32_t rd(DpBlock block, uint32_t offset)
    {
        uint32_t v;
        __asm__ volatile("ldr %w0, [%1]\n dsb ld" : "=r"(v) : "r"(windows[unsigned(block)].va + offset) : "memory");
        return v;
    }
    void wr(DpBlock block, uint32_t offset, uint32_t v)
    {
        __asm__ volatile("str %w0, [%1]\n dsb sy" ::"r"(v), "r"(windows[unsigned(block)].va + offset) : "memory");
    }
    void delayUs(unsigned us) { us < 1000 ? IODelay(us) : IOSleep((us + 999) / 1000); }
    void sleepMs(unsigned ms) { IOSleep(ms); }
    bool wanted() { return !sm8750_port_stale(); }
    bool phy(bool on, uint8_t lanes, bool reverse) { return sm8750_port_phy(on, lanes, reverse); }

    bool scanout(Sm8750DpuOutputOp op, const Sm8750DpuTiming *timing) { return request(op, timing) == kIOReturnSuccess; }
    // One wait, of a second at most: the panel may stay dark for long, and the port has a USB session to look after.
    bool hold()
    {
        const IOReturn r = request(kSm8750DpuOutputHold, nullptr);
        if (r == kIOReturnNotReady) sm8750_port_kick();
        return r == kIOReturnSuccess;
    }
    IOReturn request(Sm8750DpuOutputOp op, const Sm8750DpuTiming *timing)
    {
        IOService *service = __atomic_load_n(&dpu, __ATOMIC_ACQUIRE);
        if (!service) return kIOReturnNoDevice;
        Sm8750DpuOutputRequest r = {};
        r.size = sizeof r;
        r.version = kSm8750DpuOutputVersion;
        r.op = op;
        if (timing) r.timing = *timing;
        return service->callPlatformFunction(kSm8750DpuOutputFunction, false, &r, nullptr, nullptr, nullptr);
    }
    bool power(bool on);
    bool prepare();
    void plugged(const Sm8750DpDisplay &display) { client.plugged(context, &display); }
    void unplugged()
    {
        client.unplugged(context);
        withdrawn(owner);
    }
    bool soundAsked() { return __atomic_load_n(&soundOn, __ATOMIC_ACQUIRE); }
    void sound(Sm8750DpSound sound, const Sm8750DpDisplay &display)
    {
        IOLockLock(lock);
        const Sm8750DpSoundClient to = soundClient;
        IOLockUnlock(lock);
        if (to.changed) to.changed(soundContext, sound, &display);
    }
};

const Sm8750MmVotesOps kMmOps = {
    nullptr,
    [](void *context, unsigned r) { return r == SM8750_MM_MMCX ? static_cast<DpHost *>(context)->mmcx.addr : 0; },
    [](void *context, unsigned r, uint32_t vlvl, uint32_t *hlvl) {
        return r == SM8750_MM_MMCX ? sm8750_mm_arc_level(&static_cast<DpHost *>(context)->mmcx, vlvl, hlvl) : -3;
    },
    [](void *, const Sm8750MmCmd *cmds, unsigned count) {
        sm8750_rpmh_cmd c[SM8750_MM_RESOURCES];
        for (unsigned i = 0; i < count; ++i) c[i] = {cmds[i].addr, cmds[i].data, 1};
        return sm8750_rpmh_write_batch(0, c, count) ? -5 : 0;
    },
    [](void *, uint32_t ms) { IOSleep(ms); },
    nullptr,
};

// Once: the register windows, and MMCX's levels from AOP's command database.
bool DpHost::prepare()
{
    for (Window &w : windows) {
        IODeviceMemory *memory = IODeviceMemory::withRange(w.base, w.bytes);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;   // kept
        OSSafeReleaseNULL(memory);
        if (!map) return false;
        w.va = uintptr_t(map->getVirtualAddress());
    }
    IODeviceMemory *memory = IODeviceMemory::withRange(kCmdDb, kCmdDbBytes);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(memory);
    uint8_t *db = map ? static_cast<uint8_t *>(IOMallocData(kCmdDbBytes)) : nullptr;
    bool found = db;
    if (db) {
        const auto *words = reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress());
        for (uint32_t i = 0; i < kCmdDbBytes / 4; ++i) reinterpret_cast<uint32_t *>(db)[i] = words[i];
        found = sm8750_mm_cmd_db_arc(db, kCmdDbBytes, "mmcx.lvl", &mmcx) == 0;
        IOFreeData(db, kCmdDbBytes);
    }
    OSSafeReleaseNULL(map);
    votes = {.words = sm8750_mm_votes, .lock = &sm8750_mm_votes_owner, .tag = kMmTag, .client = SM8750_MM_DP};
    votes.floor[SM8750_MM_MMCX] = kMmcxNeed;
    static Sm8750MmVotesOps ops = kMmOps;
    ops.context = this;
    votes.ops = &ops;
    return found;
}

// MMCX, the controller's and DISPCC's domain, while the display runs.
bool DpHost::power(bool on)
{
    if (on && !prepared && !(prepared = prepare())) return false;
    if (!prepared) return true;
    const uint32_t need[SM8750_MM_RESOURCES] = {0, on ? kMmcxNeed : 0, 0};
    return !sm8750_mm_votes_update(&votes, 1u << SM8750_MM_MMCX, need);
}

const char *name(DpHotplugStatus status)
{
    switch (status) {
        case DpHotplugStatus::Disconnected: return "off";
        case DpHotplugStatus::Active: return "active";
        case DpHotplugStatus::InvalidPinLanes: return "no lanes";
        case DpHotplugStatus::EdidAuxError: return "EDID not read";
        case DpHotplugStatus::BadEdid: return "EDID not understood";
        case DpHotplugStatus::TrainFailed: return "link not trained";
        case DpHotplugStatus::NoMode: return "no mode fits";
        case DpHotplugStatus::StreamFailed: return "stream not started";
        case DpHotplugStatus::NoSink: return "adapter without a display";
    }
    return "?";
}

}  // namespace

class Sm8750Dp : public IOService {
    OSDeclareDefaultStructors(Sm8750Dp)

public:
    bool start(IOService *provider) override;
    IOReturn callPlatformFunction(const OSSymbol *function, bool wait, void *p1, void *p2, void *p3, void *p4) override;

private:
    Sm8750DpMode mode;
    DpHost host;
    DpOutput<DpHost> *output;
    // Under host.lock.
    DpDemand demand;
    bool clientFresh, soundClientFresh;

    static bool dpuPublished(void *self, void *, IOService *dpu, IONotifier *);
    static void withdrawn(IOService *self);
    static void pass(void *self, const Sm8750PortDisplay *port);
    void publish(uint32_t plugs);
};
OSDefineMetaClassAndStructors(Sm8750Dp, IOService)

bool Sm8750Dp::dpuPublished(void *context, void *, IOService *dpu, IONotifier *)
{
    auto *self = static_cast<Sm8750Dp *>(context);
    IOService *none = nullptr;
    dpu->retain();
    if (__atomic_compare_exchange_n(&self->host.dpu, &none, dpu, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) sm8750_port_kick();
    else dpu->release();
    return true;
}

// The client's wishes went with its display.
void Sm8750Dp::withdrawn(IOService *service)
{
    auto *self = static_cast<Sm8750Dp *>(service);
    IOLockLock(self->host.lock);
    self->demand.on = true;
    self->demand.mode = {};
    IOLockUnlock(self->host.lock);
}

// On the port's thread.
void Sm8750Dp::pass(void *context, const Sm8750PortDisplay *port)
{
    auto *self = static_cast<Sm8750Dp *>(context);
    IOLockLock(self->host.lock);
    DpDemand demand = self->demand;
    demand.port = *port;
    demand.client = self->host.client.plugged;
    const bool fresh = self->clientFresh, soundFresh = self->soundClientFresh;
    self->clientFresh = self->soundClientFresh = false;
    IOLockUnlock(self->host.lock);
    if (fresh) self->output->clientChanged();
    if (soundFresh) self->output->soundClientChanged();
    self->output->reconcile(demand);
    self->publish(port->plugs);
}

void Sm8750Dp::publish(uint32_t plugs)
{
    const DpHotplugStatus status = output->status();
    const bool active = status == DpHotplugStatus::Active;
    const DpLink link = output->link();
    const Sm8750DpDisplay &d = output->display();
    const char *failure = output->source().failure;
    const auto &fault = output->source().auxFault;
    const uint8_t (&s)[kDpSinkStatusBytes] = output->sinkStatus();
    char text[200];
    if (active) {
        const Sm8750DpuTiming &t = d.modes[d.current].timing;
        snprintf(text, sizeof text, "%s: %s %ux%u, %u kHz, %u lanes at %u Mbit/s, sink %02x %02x %02x %02x %02x", name(status), d.name,
                 t.width, t.height, t.pixelKhz, link.lanes, link.rateKhz / 100, s[0], s[1], s[2], s[3], s[4]);
    } else if (status == DpHotplugStatus::Disconnected && !failure && !fault.address) {
        snprintf(text, sizeof text, "%s", name(status));
    } else {
        snprintf(text, sizeof text, "%s: %s, AUX %#x %#x", name(status), failure ? failure : "no step", fault.address, fault.interrupts);
    }
    OSObject *was = copyProperty("sm8750-dp");
    OSString *before = OSDynamicCast(OSString, was);
    const bool changed = !before || !before->isEqualTo(text);
    if (changed) IOLog("Sm8750Dp: %s\n", text);
    OSSafeReleaseNULL(was);
    // HPD rises identify a new connection even if the same sink comes back.
    // A display power change alone must not re-arm the session's reload.
    was = copyProperty("sm8750-dp-plugs");
    OSNumber *prior = OSDynamicCast(OSNumber, was);
    const bool attached = !prior || prior->unsigned32BitValue() != plugs;
    OSSafeReleaseNULL(was);
    if ((changed || attached) && (!attached || setProperty("sm8750-dp-plugs", plugs, 32)) && setProperty("sm8750-dp", text))
        messageClients(kIOMessageServicePropertyChange, const_cast<char *>("sm8750-dp"));
    constexpr const char *kSound[] = {"none", "silent", "ready", "on"};
    if (output->sound() == kSm8750DpSoundOn) {
        const auto word = [this](uint32_t offset) { return host.rd(DpBlock::Dp, kLink + offset); };
        snprintf(text, sizeof text, "on: config %x, status %x, clock %x, packets %x, levels %x", word(kLinkAudioConfig), word(kLinkAudioStatus),
                 word(kLinkAudioAcr), word(kLinkSdpConfig), word(kLinkLevels));
    }
    setProperty("sm8750-dp-sound", output->sound() == kSm8750DpSoundOn ? text : kSound[output->sound()]);
    setProperty("sm8750-dp-aux", output->source().auxTransfers, 32);
    setProperty("sm8750-dp-aux-errors", output->source().auxErrors, 32);
}

IOReturn Sm8750Dp::callPlatformFunction(const OSSymbol *function, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (!function || !function->isEqualTo(kSm8750DpDisplayFunction)) return IOService::callPlatformFunction(function, wait, p1, p2, p3, p4);
    const auto *r = static_cast<const Sm8750DpDisplayRequest *>(p1);
    if (!r || r->size != sizeof *r || r->version != kSm8750DpDisplayVersion) return kIOReturnBadArgument;
    if (!output) return kIOReturnUnsupported;
    IOReturn result = kIOReturnSuccess;
    IOLockLock(host.lock);
    switch (r->op) {
        case kSm8750DpAttach:
            host.client = *r->client;
            host.context = r->context;
            clientFresh = true;
            break;
        case kSm8750DpSelect: demand.mode = r->timing; break;
        case kSm8750DpPower: demand.on = r->on; break;
        case kSm8750DpAttachSound:
            host.soundClient = *r->soundClient;
            host.soundContext = r->context;
            soundClientFresh = true;
            break;
        case kSm8750DpSoundRun: __atomic_store_n(&host.soundOn, r->on, __ATOMIC_RELEASE); break;
        default: result = kIOReturnBadArgument;
    }
    IOLockUnlock(host.lock);
    if (result == kIOReturnSuccess) sm8750_port_kick();
    return result;
}

bool Sm8750Dp::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    mode = kExternalDisplay ? sm8750DpMode() : kSm8750DpOff;
    if (mode != kSm8750DpOff) {
        host.lock = IOLockAlloc();
        host.owner = this;
        host.withdrawn = withdrawn;
        if (!host.lock) return false;
        output = IONewZero(DpOutput<DpHost>, 1);
        if (!output) return false;
        new (output) DpOutput<DpHost>(host);
        if (mode == kSm8750DpTest1440p60) output->test = &kTest1440p60;
        if (mode == kSm8750DpTest2160p60) output->test = &kTest2160p60;
        retain();   // the port's passes have no end
        sm8750_port_display(pass, this);
        if (OSDictionary *dpu = serviceMatching("Sm8750Dpu")) {
            addMatchingNotification(gIOPublishNotification, dpu, dpuPublished, this);
            dpu->release();
        }
    }
    registerService();
    return true;
}
