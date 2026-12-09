// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../frametrace/FrameTrace.h"
#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#include <string.h>
#endif

enum Adreno830VmEvent : uint64_t {
    Adreno830VmMapBegin=1, Adreno830VmMapCommit, Adreno830VmUnmap, Adreno830VmTlbDone,
    Adreno830VmImport, Adreno830VmBoMap, Adreno830VmBoFree, Adreno830VmFault, Adreno830VmCurrent, Adreno830VmFaultBegin
};
enum Adreno830VmLeafState : uint32_t {
    Adreno830VmDetached, Adreno830VmNonPaged, Adreno830VmPoisoned, Adreno830VmLookupError,
    Adreno830VmLiveCorrect, Adreno830VmLiveMissing, Adreno830VmLiveWrong, Adreno830VmEmpty, Adreno830VmStray
};
struct Adreno830VmToken { uint64_t sequence=0; uint32_t epoch=0; };
struct Adreno830VmEventData {
    uint64_t op=0, vm=0, memory=0, bo=0, handle=0, cpu=0, iova=0, bytes=0, jobs=0, last_use=0;
    uint64_t completed=0, issued=0, status=0, expected=0, descriptor=0, related=0, related_epoch=0;
};
static constexpr size_t Adreno830VmEventWords=sizeof(Adreno830VmEventData)/sizeof(uint64_t);
static_assert(Adreno830VmEventWords==17);
// One GPU address space. Configured before publication; existing host consumers leave the sink null.
// VM mutations hold VM ownership; publish finishes Ring calls before locate, then only tries g.lock after copying.
// Ring tracing owns no VM/publish locks and never waits. Capture epoch + reservation identifies a producer across delivery.
// The 17 words occupy consecutive slots; word index is in kind[31:8], reservation low32 in a. Raw readers preserve slot order.
inline ErhaiTraceRing *adreno830VmTraceRing=nullptr;
inline uint64_t (*adreno830VmTraceClock)()=nullptr;
inline uint32_t (*adreno830VmTraceIssued)()=nullptr; // atomic getter only; never takes the Ring lock
inline bool adreno830VmTracing()
{
    ErhaiTraceRing *r=__atomic_load_n(&adreno830VmTraceRing,__ATOMIC_ACQUIRE);
    return r && __atomic_load_n(&r->on,__ATOMIC_RELAXED);
}
inline Adreno830VmToken adreno830VmTrace(const Adreno830VmEventData &data)
{
    ErhaiTraceRing *r=__atomic_load_n(&adreno830VmTraceRing,__ATOMIC_ACQUIRE);
    if(!r || !erhaiTraceBegin(r))return {};
    const uint64_t first=__atomic_fetch_add(&r->next,uint64_t(Adreno830VmEventWords),__ATOMIC_RELAXED);
    const uint64_t now=adreno830VmTraceClock?adreno830VmTraceClock():0;
    uint64_t words[Adreno830VmEventWords];memcpy(words,&data,sizeof data);
    for(size_t n=0;n<Adreno830VmEventWords;++n) {
        ErhaiTraceEntry &e=r->entries[(first+n)&(r->capacity-1)];
        e={now,kErhaiTraceGpuVm|uint32_t(n)<<8,uint32_t(first),uint32_t(words[n]),uint32_t(words[n]>>32)};
    }
    const Adreno830VmToken token{first+1,r->epoch}; // zero means not captured
    erhaiTraceEnd(r);
    return token;
}
// Actual publish consumer: all values were copied by locate under one VM lock. Never imply a historical SMMU/TLB read.
template<class Place> inline int adreno830VmCurrentLine(char *out,size_t size,uint64_t address,const Place &p,
                                                       Adreno830VmToken fault)
{
    static const char *const states[]={"detached","non-paged","poisoned","lookup-error","live-correct","live-missing",
                                      "live-wrong","no-record/no-leaf","no-record/leaf"};
    using U=unsigned long long;
    return snprintf(out,size,"current-state FAR %#llx fault %u:%llu sample %u:%llu handle %llu %s expected %#llx leaf %#llx",
        U(address),fault.epoch,U(fault.sequence),p.trace.epoch,U(p.trace.sequence),U(p.handle),
        states[p.leaf_state<=Adreno830VmStray?p.leaf_state:Adreno830VmLookupError],U(p.expected),U(p.descriptor));
}
