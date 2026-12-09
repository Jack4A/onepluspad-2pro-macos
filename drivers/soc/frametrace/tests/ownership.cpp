// SPDX-License-Identifier: BSD-2-Clause-Patent
// Authored sysctl/allocation doubles; execute the real kernel FrameTrace writer/control/read functions.
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <vector>
#include <atomic>
#include <thread>
struct sysctl_req {void *newptr=nullptr;int value=0;std::vector<uint8_t> output;};
struct sysctl_oid {
    void *oid_parent=nullptr;int oid_number=0,oid_kind=0;
    const char *oid_name=nullptr;
    int (*oid_handler)(sysctl_oid *,void *,int,sysctl_req *)=nullptr;
    const char *oid_fmt=nullptr,*oid_descr=nullptr;int oid_version=0;
};
static int sysctl__machdep_children;
enum {OID_AUTO=1,CTLTYPE_INT=2,CTLFLAG_RW=4,CTLFLAG_LOCKED=8,CTLFLAG_OID2=16,CTLTYPE_OPAQUE=32,CTLFLAG_RD=64,SYSCTL_OID_VERSION=1};
static int sysctl_handle_int(sysctl_oid *,int *v,int,sysctl_req *r) {if(r->newptr)*v=r->value;return 0;}
static void sysctl_register_oid(sysctl_oid *) {}
static int out(sysctl_req *r,const void *p,size_t n) {auto *b=static_cast<const uint8_t *>(p);r->output.insert(r->output.end(),b,b+n);return 0;}
#define SYSCTL_OUT(r,p,n) out(r,p,n)
static void *IOMallocZeroData(size_t n) {return std::calloc(1,n);}
static void IOFreeData(void *p,size_t) {std::free(p);}
struct mach_timebase_info_data_t {uint32_t numer,denom;};
static void clock_timebase_info(mach_timebase_info_data_t *p) {*p={1,1};}
static uint64_t mach_absolute_time() {return 100;}
static bool root=true;
static int kauth_cred_get() {return 0;}
static bool kauth_cred_issuser(int) {return root;}
// Pause the actual failed producer exactly before its dropped increment, using an authored atomic wrapper.
static std::atomic<bool> pauseLoss{false},atLoss{false},resumeLoss{false};
static const volatile void *lossAddress=nullptr;
template<class T,class V> static auto fetchAdd(T *p,V n,int order) {
    if (p==lossAddress && pauseLoss.exchange(false)) {atLoss=true;while(!resumeLoss.load())std::this_thread::yield();}
    return __atomic_fetch_add(p,n,order);
}
#define __atomic_fetch_add(p,n,o) fetchAdd(p,n,o)
#define KERNEL 1
#include "../FrameTrace.h"
int main() {
    ErhaiTraceRing r{0,32,0,nullptr};sysctl_oid oid;
    int write=1;sysctl_req enable{&write,1,{}},disable{&write,0,{}},read;
    assert(!erhaiTraceControl(&r,&oid,&enable));
    const auto epoch=r.epoch;
    assert(erhaiTraceBegin(&r));
    for(unsigned i=0;i<64;++i)erhaiTraceSlow(&r,kErhaiTraceGpuSubmit,1,2,3);
    assert(r.next==0 && r.dropped==64); // a stalled writer cannot be overtaken, even after a full capacity of attempts
    assert(erhaiTraceControl(&r,&oid,&disable)==EBUSY);
    assert(erhaiTraceControl(&r,&oid,&enable)==EBUSY && r.epoch==epoch);
    assert(erhaiTraceRead(&r,&read)==EBUSY && read.output.empty());
    r.entries[0]={100,kErhaiTraceGpuSubmit,1,2,3};r.next=1;
    erhaiTraceEnd(&r);
    assert(!erhaiTraceRead(&r,&read));
    ErhaiTraceHeader h{};std::memcpy(&h,read.output.data(),sizeof h);
    assert(h.version==2 && h.dropped==64 && h.reserved==epoch && h.next==1);
    assert(!erhaiTraceControl(&r,&oid,&enable) && r.epoch==epoch+1 && !r.next && !r.dropped && !r.entries[0].kind);
    read.output.clear();assert(erhaiTraceRead(&r,&read)==EBUSY && read.output.empty());
    erhaiTraceSlow(&r,kErhaiTraceGpuSubmit,4,5,6);
    assert(r.next==1 && r.entries[0].a==4);
    assert(!erhaiTraceControl(&r,&oid,&disable));
    assert(!erhaiTraceRead(&r,&read));
    root=false;read.output.clear();assert(erhaiTraceRead(&r,&read)==EPERM && read.output.empty());root=true;
    assert(!erhaiTraceControl(&r,&oid,&enable));
    assert(erhaiTraceBegin(&r));lossAddress=&r.dropped;pauseLoss=true;
    std::thread contender([&] {erhaiTraceSlow(&r,kErhaiTraceGpuSubmit,0,0,0);});
    while(!atLoss.load())std::this_thread::yield();
    erhaiTraceEnd(&r); // first owner finished, but the failed producer has not published dropped yet
    assert(erhaiTraceControl(&r,&oid,&disable)==EBUSY);
    read.output.clear();assert(erhaiTraceRead(&r,&read)==EBUSY && read.output.empty());
    assert(erhaiTraceControl(&r,&oid,&enable)==EBUSY);
    resumeLoss=true;contender.join();assert(r.dropped==1 && !r.producers);
    assert(!erhaiTraceRead(&r,&read));std::memcpy(&h,read.output.data(),sizeof h);assert(h.dropped==1);
    IOFreeData(r.entries,sizeof(ErhaiTraceEntry)*r.capacity);
}
