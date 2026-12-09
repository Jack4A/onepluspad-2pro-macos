// SPDX-License-Identifier: BSD-2-Clause-Patent
// Frame timeline ring shared by the GPU (PianoA830) and display (NativeGopDisplay) drivers and read by userland/bench.
//
// Off by default. While off, a trace point costs one relaxed load of the ring's `on` word and a predicted branch: no clock read,
// no store, no lock. Root turns a ring on with machdep.erhai_trace_<name>_on=1 (the first time allocates the entries, every time
// clears them) and off with 0; machdep.erhai_trace_<name> returns an ErhaiTraceHeader followed by the raw slots. Writers take a
// slots with one atomic add while holding nonblocking writer ownership. Contention drops samples and increments dropped.
// Stop/read/reset return EBUSY while a writer owns the ring; no IRQ waits, and no writer can survive into another capture.
// Times are mach_absolute_time() ticks, the clock userland reads with mach_absolute_time(); the header carries the timebase.
#pragma once
#include <stdint.h>

#define ERHAI_TRACE_MAGIC 0x31525445u  // "ETR1"
#define ERHAI_TRACE_VERSION 2u

// Event kinds. a/b/c meaning per kind; 0 when unused.
enum {
  // GPU ring (PianoA830)
  kErhaiTraceGpuSubmit = 1,   // a: fence handed out, b: submitting pid, c: queue
  kErhaiTraceGpuRetire = 2,   // a: newest completed fence seen by this pass, b: previous one, c: 1 when the pass came from a poll
  kErhaiTraceGpuFreq = 3,     // a: MHz, b: busy permille (0 on a vote), c: GMU level | bus level << 8 | (1 << 16 on a vote)
  kErhaiTraceGpuIrq = 4,          // a: RBBM_INT_0_STATUS, b: memptrs fence, c: bit0 IFPC, bit1 GX on, [31:16] keep-alive us (all 0: GX off)
  kErhaiTraceGpuRetireWork = 5,   // a: completed fence, b: interrupt-to-work us, c: work us
  kErhaiTraceGpuSubmitState = 6,  // a: fence, b: phase | IFPC << 4 | DCVS idle << 5 | woke << 6 | RPMh state << 8 | GX clk << 16 | level << 24,
                                  // c: acquire us [19:0] | wptr retries << 20
  kErhaiTraceGpuDeadline = 7,     // c[3:0] 0 armed (a: fence, b: us to the deadline, c: us to the trigger << 8),
                                  // 1 fired (a: fence, b: target MHz, c: old level << 8 | new level << 16 | bus << 24),
                                  // 2 expired (b: MHz handed back to, c: boost level << 8 | next level << 16)
  kErhaiTraceGpuIdleExit = 8,     // a: submit-to-vote us, b: idle window ms, c: old level | new level << 8 | bus << 16 | closed window << 24
  kErhaiTraceGpuDisplayHold = 9,  // a: op (1 take, 2 full, 3 end, 4 abandon, 5 sync), b: ticket or pid, c: count or seqno
  kErhaiTraceGpuVm = 10,       // contiguous groups; Adreno830VmDiagnostics.h defines the full-width payload
  // 11..15: free for GPU kinds
  // Display ring (NativeGopDisplay, 16..31)
  kErhaiTraceSwapSubmit = 16,   // a: swap id (IOMobileFramebuffer swap_submit, before the family's fence gate)
  kErhaiTraceSwapProgram = 17,  // a: swap id, b: GPU fence the frame waits for (0: none), c: content generation (low 32 bits)
  kErhaiTraceFenceDone = 18,    // a: content, b: fence, c: bit0 retired, bit1 GPU answered, bit2 fenced, bit3 refresh job
  kErhaiTraceFlipRequest = 19,  // a: content (PianoDpu flip call starts)
  kErhaiTraceFlipDone = 20,     // a: content, b: PianoDpu result | latched << 16, c: flush-to-latch us (the call returned)
  kErhaiTraceShown = 21,        // a: content, b: 1 flip latched, 0 copy completed, c: signed us delta (+264 cont time - latchAbs; 0x80000000 if 0)
  kErhaiTraceSwapStart = 22,    // a: swap id, b: return code, c: kLastCompletedSwap
  kErhaiTraceSwapWait = 23,     // a: swap id, b: (familyRet & 0xffff) | ((ourRet & 0xffff) << 16), c: packed kLastCompletedSwap & options
  kErhaiTraceVsync = 24,        // a: hw vsync seq, b: delta us since previous vsync, c: bit0 erhai_vsync_lock, bit1 hw active
  kErhaiTraceUnfinished = 25,   // a: content, b: fence, c: bit0 refresh | bit1 bootBack | bit2 preserved | (total << 8)
};

typedef struct ErhaiTraceEntry {
  uint64_t t;
  uint32_t kind, a, b, c;
} ErhaiTraceEntry;

typedef struct ErhaiTraceHeader {
  uint32_t magic, version, entryBytes, capacity;
  uint32_t on, numer, denom, reserved; // reserved: capture epoch
  uint64_t next;  // slots written since the last clear; slot i lives at index i % capacity
  uint64_t now;   // mach_absolute_time() when the header was read
  uint64_t dropped; // writer contention; absence of events cannot establish history in this capture
} ErhaiTraceHeader;

#ifdef __cplusplus
struct ErhaiTraceRing {
  volatile uint32_t on;
  uint32_t capacity;  // a power of two
  volatile uint64_t next;
  ErhaiTraceEntry *volatile entries;
  volatile uint32_t writing = 0, epoch = 0;
  volatile uint64_t dropped = 0, producers = 0;
};

// Nonblocking ownership: an IRQ preempting a writer drops its sample, never waits for that writer.
static inline bool erhaiTraceClaim(ErhaiTraceRing *ring)
{
  uint32_t expected = 0;
  return __atomic_compare_exchange_n(&ring->writing, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static inline void erhaiTraceRelease(ErhaiTraceRing *ring) { __atomic_store_n(&ring->writing, 0u, __ATOMIC_RELEASE); }
static inline bool erhaiTraceOwn(ErhaiTraceRing *ring)
{
  if (!erhaiTraceClaim(ring)) return false;
  // A failed producer may be preempted before publishing its loss. Stop/read/reset must exclude that interval too.
  if (!__atomic_load_n(&ring->producers, __ATOMIC_SEQ_CST)) return true;
  erhaiTraceRelease(ring);
  return false;
}
static inline void erhaiTraceEnd(ErhaiTraceRing *ring)
{
  __atomic_fetch_sub(&ring->producers, 1ull, __ATOMIC_RELEASE);
  erhaiTraceRelease(ring);
}
static inline bool erhaiTraceBegin(ErhaiTraceRing *ring)
{
  if (!__atomic_load_n(&ring->on, __ATOMIC_RELAXED)) return false;
  __atomic_fetch_add(&ring->producers, 1ull, __ATOMIC_SEQ_CST);
  // SC entry/on recheck pairs with control's SC off/count check: both sides cannot miss the other on ARM.
  if (!__atomic_load_n(&ring->on, __ATOMIC_SEQ_CST)) {
    __atomic_fetch_sub(&ring->producers, 1ull, __ATOMIC_RELEASE);
    return false;
  }
  if (!erhaiTraceClaim(ring)) {
    __atomic_fetch_add(&ring->dropped, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&ring->producers, 1ull, __ATOMIC_RELEASE);
    return false;
  }
  if (__atomic_load_n(&ring->on, __ATOMIC_RELAXED) && ring->entries) return true;
  erhaiTraceEnd(ring);
  return false;
}
#endif

#if defined(KERNEL) && defined(__cplusplus)

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>

static inline __attribute__((always_inline)) bool erhaiTraceOn(const ErhaiTraceRing *ring)
{
  return __builtin_expect(__atomic_load_n(&ring->on, __ATOMIC_RELAXED) != 0, 0);
}

static __attribute__((noinline, cold)) void erhaiTraceSlow(ErhaiTraceRing *ring, uint32_t kind, uint32_t a, uint32_t b, uint32_t c)
{
  if (!erhaiTraceBegin(ring)) return;
  ErhaiTraceEntry *entries = __atomic_load_n(&ring->entries, __ATOMIC_ACQUIRE);
  const uint64_t index = __atomic_fetch_add(&ring->next, 1, __ATOMIC_RELAXED);
  ErhaiTraceEntry &e = entries[index & (ring->capacity - 1)];
  e.t = mach_absolute_time();
  e.kind = kind;
  e.a = a;
  e.b = b;
  e.c = c;
  erhaiTraceEnd(ring);
}

static inline __attribute__((always_inline)) void erhaiTrace(ErhaiTraceRing *ring, uint32_t kind, uint32_t a, uint32_t b = 0, uint32_t c = 0)
{
  if (!erhaiTraceOn(ring)) return;
  erhaiTraceSlow(ring, kind, a, b, c);
}

// Guard argument evaluation (e.g. proc_selfpid()) behind the relaxed `on` check so the disabled hot path executes no calls.
#define ERHAI_TRACE(ring, kind, a, b, c)                                       \
  do {                                                                         \
    ErhaiTraceRing *_erhai_r = (ring);                                         \
    if (erhaiTraceOn(_erhai_r)) erhaiTraceSlow(_erhai_r, (kind), (a), (b), (c)); \
  } while (0)

// machdep.erhai_trace_<name>_on: read 0/1; write 1 clears and starts, 0 stops. Root only (the sysctl layer checks writes).
static inline int erhaiTraceControl(ErhaiTraceRing *ring, struct sysctl_oid *oid, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&ring->on, __ATOMIC_RELAXED));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_store_n(&ring->on, 0u, __ATOMIC_SEQ_CST);
  // Ownership, rather than a guessed drain delay, excludes a preempted writer across wrap or capture reset.
  if (!erhaiTraceOwn(ring)) return EBUSY;
  if (!value) { erhaiTraceRelease(ring); return 0; }
  ErhaiTraceEntry *entries = __atomic_load_n(&ring->entries, __ATOMIC_ACQUIRE);
  if (!entries) {
    entries = static_cast<ErhaiTraceEntry *>(IOMallocZeroData(sizeof(ErhaiTraceEntry) * ring->capacity));
    if (!entries) { erhaiTraceRelease(ring); return ENOMEM; }
    ErhaiTraceEntry *expected = nullptr;
    if (!__atomic_compare_exchange_n(&ring->entries, &expected, entries, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      IOFreeData(entries, sizeof(ErhaiTraceEntry) * ring->capacity);
      entries = expected;
      bzero(entries, sizeof(ErhaiTraceEntry) * ring->capacity);
    }
  } else {
    bzero(entries, sizeof(ErhaiTraceEntry) * ring->capacity);
  }
  __atomic_store_n(&ring->next, 0ull, __ATOMIC_RELAXED);
  __atomic_fetch_add(&ring->epoch, 1u, __ATOMIC_RELAXED);
  __atomic_store_n(&ring->dropped, 0ull, __ATOMIC_RELAXED);
  __atomic_store_n(&ring->on, 1u, __ATOMIC_SEQ_CST);
  erhaiTraceRelease(ring);
  return 0;
}

// machdep.erhai_trace_<name>: the header, then all capacity slots (unwritten ones are zero before the first wrap).
static inline int erhaiTraceRead(ErhaiTraceRing *ring, struct sysctl_req *req)
{
  if (req->newptr || !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (!erhaiTraceOwn(ring)) return EBUSY;
  if (__atomic_load_n(&ring->on, __ATOMIC_RELAXED)) { erhaiTraceRelease(ring); return EBUSY; }
  ErhaiTraceHeader h{};
  mach_timebase_info_data_t tb{};
  clock_timebase_info(&tb);
  h.magic = ERHAI_TRACE_MAGIC;
  h.version = ERHAI_TRACE_VERSION;
  h.entryBytes = sizeof(ErhaiTraceEntry);
  h.capacity = ring->capacity;
  h.on = __atomic_load_n(&ring->on, __ATOMIC_RELAXED);
  h.numer = tb.numer;
  h.denom = tb.denom;
  h.reserved = ring->epoch;
  h.dropped = __atomic_load_n(&ring->dropped, __ATOMIC_RELAXED);
  h.next = __atomic_load_n(&ring->next, __ATOMIC_ACQUIRE);
  h.now = mach_absolute_time();
  ErhaiTraceEntry *entries = __atomic_load_n(&ring->entries, __ATOMIC_ACQUIRE);
  if (!entries) h.capacity = 0;
  int error = SYSCTL_OUT(req, &h, sizeof(h));
  if (!error && entries) error = SYSCTL_OUT(req, entries, sizeof(ErhaiTraceEntry) * ring->capacity);
  erhaiTraceRelease(ring);
  return error;
}

// Registers machdep.erhai_trace_<name>_on and machdep.erhai_trace_<name>. The two oids and their names live as long as the driver.
static inline void erhaiTraceRegister(struct sysctl_oid *oids, const char *control, const char *data, int (*controlHandler)(struct sysctl_oid *, void *, int, struct sysctl_req *),
                                      int (*dataHandler)(struct sysctl_oid *, void *, int, struct sysctl_req *))
{
  oids[0].oid_parent = &sysctl__machdep_children;
  oids[0].oid_number = OID_AUTO;
  oids[0].oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oids[0].oid_name = control;
  oids[0].oid_handler = controlHandler;
  oids[0].oid_fmt = "I";
  oids[0].oid_descr = "frame timeline ring (0/1; 1 clears and starts)";
  oids[0].oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oids[0]);
  oids[1].oid_parent = &sysctl__machdep_children;
  oids[1].oid_number = OID_AUTO;
  oids[1].oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oids[1].oid_name = data;
  oids[1].oid_handler = dataHandler;
  oids[1].oid_fmt = "S,ErhaiTraceHeader";
  oids[1].oid_descr = "frame timeline ring: header and slots";
  oids[1].oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oids[1]);
}
#endif
