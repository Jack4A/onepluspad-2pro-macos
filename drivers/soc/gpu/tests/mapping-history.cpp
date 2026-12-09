// SPDX-License-Identifier: BSD-2-Clause-Patent
// Issue #161: real VM/SMMU producers, backing-derived leaf and publish consumer.
#include "XnuMemoryFixture.h"
#include "A830SmmuModel.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoSmmuContext.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <barrier>
#include <fstream>
#include <functional>
#include "NativeAdrenoStatus.h"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) { CHECK(out); *out = {}; return kIOReturnSuccess; }
IOReturn NativeAdrenoMaintainOwnedPages(void *, size_t bytes, NativeAdrenoCacheOperation op) {
    ++fixture.cache_calls; fixture.cache_operations.push_back(unsigned(op)); (void)bytes; return kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t, size_t bytes, NativeAdrenoCacheOperation) {
    ++fixture.physical_calls; fixture.physical_bytes += bytes; return kIOReturnSuccess;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *s, size_t c, bool) { return s && c ? kIOReturnSuccess : kIOReturnBadArgument; }
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *s, size_t c, uint32_t *r) { if (r) *r = 0; return s && c ? kIOReturnSuccess : kIOReturnBadArgument; }

namespace {
constexpr uint64_t PG = 4096;
constexpr uint64_t MiB = 1024ULL * 1024ULL;
constexpr uint64_t GiB = 1024ULL * MiB;

A830SmmuModel gModel;
ArmSmmu4KIo gTableIo;
NativeAdrenoSmmuProgrammer gProg;
const ArmSmmu4KStream gRoutes[2] = {{0, 0}, {3, 1}};

IOReturn pVerify(void *, unsigned, const ArmSmmu4KStream *, size_t) { return kIOReturnSuccess; }
IOReturn pFault(void *, unsigned, const ArmSmmu4KStream *, size_t) { return kIOReturnSuccess; }
IOReturn pUnused(void *, unsigned, const ArmSmmu4KStream *) { CHECK(0); return kIOReturnUnsupported; }
IOReturn pUnusedProg(void *, unsigned, const ArmSmmu4KContextImage *, uint64_t, NativeAdrenoSmmuProgramReport *) { CHECK(0); return 1; }
IOReturn pUnusedDis(void *, unsigned) { CHECK(0); return kIOReturnUnsupported; }

struct PagedVmHarness {
    NativeAdrenoVm vm;
    NativeAdrenoSmmuContext smmu;
    uint64_t root = 0;
    std::vector<uint32_t> scratch = std::vector<uint32_t>(size_t(1) << 16);

    void up(uint64_t cap = 4ULL * GiB) {
        gModel.boot(91);
        gTableIo = gModel.io;
        gProg = {nullptr, &gTableIo, 0x4C017E18, 0x40000015, 0x5511, pUnused, pUnusedProg, pUnused, pVerify, pFault, pUnusedDis, false};
        NativeAdrenoVmPagedConfig c;
        c.input_bits = 36;
        c.output_bits = 36;
        c.aperture = 64ULL * GiB;
        c.cap_bytes = cap;
        c.reserve_bytes = 256ULL * MiB;
        c.alias_scratch = scratch.data();
        c.alias_scratch_entries = scratch.size();
        CHECK(vm.preparePaged(c, &root) == kIOReturnSuccess);
        CHECK(smmu.preparePaged(root, c.aperture, size_t(c.aperture / PG), 0, 1, 4000, c.output_bits, c.input_bits) == kIOReturnSuccess);
        NativeAdrenoSmmuBinding b{&gProg, smmu.configHandle(), 0, A830SmmuModel::cb(0), gRoutes, 2};
        CHECK(vm.attachPaged(b, 1000) == kIOReturnSuccess);
        CHECK(vm.reserveWindow(0, 0x100000) == kIOReturnSuccess);
    }
    void down() {
        CHECK(vm.detach() == kIOReturnSuccess);
        CHECK(vm.releasePaged() == kIOReturnSuccess);
    }
};

void resetFixture(uint64_t basePa = 0x800000000ULL) {
    fixture = MemoryFixture{};
    fixture.next_physical = basePa;
    fixture.mode = ScatterUnlessContiguous;
}

void importAt(NativeAdrenoMemory &mem, uint64_t basePa, size_t pages) {
    const uint64_t saved = fixture.next_physical;
    fixture.next_physical = basePa;
    CHECK(mem.importTask(reinterpret_cast<void *>(0x2), 0x100000000ULL, pages * PG, 36, pages * PG) == kIOReturnSuccess);
    if (fixture.next_physical < saved) fixture.next_physical = saved;
}

constexpr uint64_t Base=0xa68eb000, Far=Base+0xf100;
ErhaiTraceEntry traceSlots[32768]{};
ErhaiTraceRing traceRing{0,32768,0,traceSlots};
uint64_t clockTicks=1;
uint64_t traceClock() {return clockTicks++;}
void startTrace() {
    CHECK(erhaiTraceOwn(&traceRing));
    traceRing.on=0;traceRing.next=0;traceRing.dropped=0;__atomic_fetch_add(&traceRing.epoch,1u,__ATOMIC_RELAXED);
    std::memset(traceSlots,0,sizeof traceSlots);
    adreno830VmTraceClock=traceClock;adreno830VmTraceRing=&traceRing;
    traceRing.on=1;erhaiTraceRelease(&traceRing);
}
void capture(const std::string &path) {
    traceRing.on=0;CHECK(erhaiTraceOwn(&traceRing));
    ErhaiTraceHeader h{ERHAI_TRACE_MAGIC,ERHAI_TRACE_VERSION,sizeof(ErhaiTraceEntry),32768,0,1,1,traceRing.epoch,
                      traceRing.next,clockTicks,traceRing.dropped};
    std::ofstream f(path,std::ios::binary);
    f.write(reinterpret_cast<const char *>(&h),sizeof h);
    f.write(reinterpret_cast<const char *>(traceSlots),sizeof traceSlots);
    CHECK(f.good());erhaiTraceRelease(&traceRing);
}
uint64_t *tableCpu(uint64_t physical) {
    for(auto *d:fixture.live)if(d->contiguous && physical>=d->physical_base && physical-d->physical_base<d->bytes)
        return reinterpret_cast<uint64_t *>(static_cast<char *>(d->raw)+physical-d->physical_base);
    CHECK(false);return nullptr;
}
uint64_t &leaf(PagedVmHarness &h,uint64_t address) {
    uint64_t *table=tableCpu(h.root);
    for(unsigned shift: {30u,21u})table=tableCpu(table[(address>>shift)&511]&UINT64_C(0x0000fffffffff000));
    return table[(address>>12)&511];
}
uint64_t mapImport(PagedVmHarness &h,NativeAdrenoMemory &m,size_t bytes,uint64_t pa) {
    importAt(m,pa,bytes/PG);
    uint64_t handle=0;
    h.vm.traceBo(Adreno830VmImport,99,m,0,0x100000000ULL);
    CHECK(!h.vm.mapClient(&m,Base,3,0,2,&handle));
    h.vm.traceBo(Adreno830VmBoMap,99,m,handle);
    return handle;
}
NativeAdrenoVmPlace snapshot(PagedVmHarness &h,uint64_t address,Adreno830VmToken token={}) {
    NativeAdrenoVmPlace p{},b{};CHECK(!h.vm.locate(address,&p,&b,token));
    char line[256];CHECK(adreno830VmCurrentLine(line,sizeof line,address,p,token)>0);
    CHECK(std::strstr(line,"current-state FAR") && std::strstr(line,"handle "));
    char identities[128];
    std::snprintf(identities,sizeof identities,"fault %u:%llu sample %u:%llu handle %llu",token.epoch,
        (unsigned long long)token.sequence,p.trace.epoch,(unsigned long long)p.trace.sequence,(unsigned long long)p.handle);
    CHECK(std::strstr(line,identities));
    return p;
}
std::function<void()> duringFar;
int faultRead32(void *c,size_t at,uint32_t *v) {
    if(at==A830SmmuModel::cb(0)+0x60 && duringFar) {auto callback=std::move(duringFar);callback();}
    return A830SmmuModel::read32(c,at,v);
}
struct FaultHarness {
    A830SmmuModel model;
    A830SmmuHostPlatform host;
    Adreno830Status status{};
    A830Smmu smmu;
    explicit FaultHarness(PagedVmHarness &h) {
        model.boot(91);model.io.read32=faultRead32;host.fenced=true;host.completed=698448;host.issued=698451;
        CHECK(!smmu.init(A830SmmuBoardConfig(model,host,&status)) && !smmu.survey(nullptr));
        CHECK(!smmu.resetBank(0) && !smmu.resetBank(2));smmu.attachIrqs();
        ArmSmmu4KContextImage image{};
        auto cfg=*h.smmu.configuration();cfg.id0=0x4C017E18;cfg.id2=0x5511;
        CHECK(!ArmSmmu4KEncodeContext(&cfg,&image));
        CHECK(!smmu.programContext(0,image,0x303,0,nullptr));
    }
    void raise(bool contend=false) {
        if(contend)CHECK(erhaiTraceOwn(&traceRing));
        model.fault(0,8,Far,0);
        if(adreno830_annibale())smmu.poll();else CHECK(host.fire(710)==1);
        if(contend)erhaiTraceRelease(&traceRing);
    }
    Adreno830VmToken drain(bool contend=false) {
        std::vector<A830SmmuFault> seen;
        CHECK(smmu.drainFaults([](void *p,const A830SmmuFault &f) {
            static_cast<std::vector<A830SmmuFault> *>(p)->push_back(f);},&seen)==1);
        CHECK(seen.size()==1 && seen[0].far==Far);
        CHECK(seen[0].completed==(adreno830_annibale()?0u:698448u) && seen[0].issued==(adreno830_annibale()?0u:698451u));
        CHECK(seen[0].sampled==!adreno830_annibale() && seen[0].polled==bool(adreno830_annibale()));
        CHECK(bool(seen[0].trace.sequence)!=contend);
        return seen[0].trace;
    }
    ~FaultHarness() {CHECK(!smmu.disableBank(0));}
};
Adreno830VmToken observe(PagedVmHarness &h,bool contend=false) {
    FaultHarness f(h);f.raise(contend);return f.drain(contend);
}
void generations(const std::string &out,bool premature) {
    resetFixture();PagedVmHarness h;h.up();h.vm.traceWindow(Base,116*1024);
    volatile uint32_t done=698448;h.vm.setFenceSource(&done);
    startTrace();NativeAdrenoMemory old,fresh;
    const uint64_t n=mapImport(h,old,108*1024,0x900000000ULL);
    CHECK(!h.vm.holdJob(n) && !h.vm.noteUse(n,698451));
    FaultHarness delayed(h);delayed.raise();
    h.vm.traceBo(Adreno830VmBoFree,99,old,n);
    if(!premature) {
        const unsigned syncs=gModel.tlbsync;
        CHECK(h.vm.unmap(n)==kIOReturnBusy && gModel.tlbsync==syncs);
        CHECK(!h.vm.retireJobAfterCompletion(n));
        CHECK(h.vm.unmap(n)==kIOReturnBusy);
        done=698451;
    }
    const unsigned before=gModel.tlbsync;
    CHECK(!h.vm.unmap(n) && gModel.tlbsync>before);
    if(!premature)CHECK(!old.release());
    const uint64_t next=mapImport(h,fresh,116*1024,0xa00000000ULL);
    CHECK(next>n);
    const auto fault=delayed.drain(); // the real SMMU queue is consumed only after same-IOVA replacement
    const auto p=snapshot(h,Far,fault);
    CHECK(p.handle==next && p.leaf_state==Adreno830VmLiveCorrect);
    // Independent golden PFNs for scattered imports; no pagedLeaf/encoder self-comparison.
    for(uint64_t offset: {0ULL,4096ULL,0xf100ULL,116ULL*1024-1}) {
        const auto at=snapshot(h,Base+offset);
        const uint64_t pa=fresh.spans()[offset/PG].physical;
        CHECK(at.expected==(pa|UINT64_C(0x0060000000000e43)) && at.descriptor==at.expected);
    }
    capture(out+(premature?"/premature.bin":"/generations.bin"));
    CHECK(!h.vm.unmap(next) && !fresh.release());
    if(premature)CHECK(!old.retireAfterQuiescence() && !old.release());
    h.down();
}
void corruptions(const std::string &out) {
    resetFixture();PagedVmHarness h;h.up();h.vm.traceWindow(Base,116*1024);
    startTrace();NativeAdrenoMemory m;const uint64_t n=mapImport(h,m,116*1024,0x900000000ULL);
    const auto fault=observe(h);
    auto &entry=leaf(h,Far);const uint64_t correct=entry;
    for(uint64_t broken: {0ULL,correct^PG,correct^(1ULL<<7)}) {
        entry=broken;auto p=snapshot(h,Far,fault);
        CHECK(p.handle==n && p.expected==correct && p.descriptor==broken);
        CHECK(p.leaf_state==(broken?Adreno830VmLiveWrong:Adreno830VmLiveMissing));
        char line[256];adreno830VmCurrentLine(line,sizeof line,Far,p,fault);
        CHECK(std::strstr(line,broken?"live-wrong":"live-missing"));
    }
    entry=correct;
    CHECK(snapshot(h,Base+116*1024).leaf_state==Adreno830VmEmpty);
    // A stray leaf beyond the last mapping uses existing table pages but has no live record.
    auto &stray=leaf(h,Base+116*1024);stray=correct;
    CHECK(snapshot(h,Base+116*1024).leaf_state==Adreno830VmStray);stray=0;
    auto *root=tableCpu(h.root);const auto saved=root[Base>>30];root[Base>>30]=3;
    CHECK(snapshot(h,Far).leaf_state==Adreno830VmLookupError);root[Base>>30]=saved;
    capture(out+"/corruptions.bin");CHECK(!h.vm.unmap(n) && !m.release());h.down();
    NativeAdrenoVm detached;NativeAdrenoVmPlace p{};
    CHECK(detached.locate(Far,&p,nullptr)==kIOReturnNotReady && p.leaf_state==Adreno830VmDetached);
}
void faultReadRace(const std::string &out) {
    resetFixture();PagedVmHarness h;h.up();h.vm.traceWindow(Base,116*1024);
    startTrace();NativeAdrenoMemory old,fresh;
    const auto n=mapImport(h,old,108*1024,0x900000000ULL);
    FaultHarness f(h);uint64_t next=0;
    duringFar=[&] {CHECK(!h.vm.unmap(n));next=mapImport(h,fresh,116*1024,0xa00000000ULL);};
    f.raise();CHECK(!duringFar && next>n);
    const auto token=f.drain();CHECK(snapshot(h,Far,token).handle==next);
    capture(out+"/read-race.bin");
    CHECK(!h.vm.unmap(next) && !old.release() && !fresh.release());h.down();
}
void concurrency() {
    resetFixture();PagedVmHarness h;h.up();h.vm.traceWindow(Base,116*1024);
    NativeAdrenoMemory a,b;importAt(a,0x900000000ULL,27);importAt(b,0xa00000000ULL,29);
    uint64_t handle=0;CHECK(!h.vm.mapClient(&a,Base,3,0,2,&handle));
    // Hold ring ownership from another thread, so locate must finish copying a single generation even when the writer overlaps.
    std::barrier gate(2);std::atomic<unsigned> observed{0};
    std::thread reader([&] {
        for(unsigned i=0;i<200;++i) {
            gate.arrive_and_wait();
            const auto p=snapshot(h,Far);
            if(p.handle) {
                const uint64_t pa=p.bytes==108*1024?a.spans()[15].physical:b.spans()[15].physical;
                CHECK(p.expected==(pa|UINT64_C(0x0060000000000e43)) && p.descriptor==p.expected);
                CHECK(p.memory==uint64_t(p.bytes==108*1024?&a:&b));
            } else CHECK(p.leaf_state==Adreno830VmEmpty);
            ++observed;gate.arrive_and_wait();
        }
    });
    for(unsigned i=0;i<200;++i) {
        gate.arrive_and_wait();CHECK(!h.vm.unmap(handle));
        CHECK(!h.vm.mapClient(i%2?&a:&b,Base,3,0,2,&handle));gate.arrive_and_wait();
    }
    reader.join();CHECK(observed==200);
    CHECK(!h.vm.unmap(handle) && !a.release() && !b.release());h.down();
    std::puts("concurrent remap/snapshot: 200 observations, no mixed generations");
}
void losses(const std::string &out) {
    resetFixture();PagedVmHarness h;h.up();h.vm.traceWindow(Base,116*1024);
    startTrace();NativeAdrenoMemory m;const uint64_t n=mapImport(h,m,116*1024,0x900000000ULL);
    CHECK(erhaiTraceOwn(&traceRing)); // stalled writer; IRQ and VM must return without waiting
    CHECK(!erhaiTraceOwn(&traceRing));
    h.vm.traceBo(Adreno830VmBoMap,99,m,n);
    CHECK(h.vm.unmap(n)==kIOReturnSuccess); // unmap-decision and tlb-done dropped
    CHECK(traceRing.dropped==3);erhaiTraceRelease(&traceRing);
    CHECK(!m.release());
    const auto missing=observe(h,true);CHECK(!missing.sequence && traceRing.dropped==5);
    snapshot(h,Far,missing);capture(out+"/loss.bin");
    startTrace();const auto prior=observe(h);startTrace();snapshot(h,Far,prior);
    capture(out+"/reset.bin");
    startTrace();adreno830_profile_value=A830ProfileAnnibale;
    const auto polled=observe(h);snapshot(h,Far,polled);capture(out+"/polled.bin");
    adreno830_profile_value=A830ProfileDesign;h.down();
}
} // namespace
int main(int argc,char **argv) {
    CHECK(argc>=2);adreno830_profile_value=A830ProfileDesign;
    if(argc==3) {generations(argv[1],true);return 0;}
    generations(argv[1],false);corruptions(argv[1]);faultReadRace(argv[1]);concurrency();losses(argv[1]);
    adreno830VmTraceRing=nullptr;
    std::puts("mapping history: PASS");
}
