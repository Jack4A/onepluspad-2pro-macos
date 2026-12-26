// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Sm8750Dpu's B1b (DpuSmmu.h, DpuFlip.h) against models:
//   - RAM: the table buffer as the CPU writes it and as DRAM holds it; only cleaned 64-byte lines reach DRAM, and the SMMU walks DRAM;
//   - the SMMU: global pages, the DPU's bank 2 (SCTLR/TTBR0/TCR/TCR2/MAIR/FSR/RESUME, TLBIALL/TLBSYNC/TLBSTATUS), a TLB that only
//     TLBIALL empties, the walk of the bank's registers (SEP other than 7 faults every IOVA with bit 31 set, as on SM8550), faults
//     into FSR/FAR/FSYNR0; and a record of every write (the stream's group, S2CR, CBAR, CBA2R must never be written);
//   - the DPU: pipes with shadow and latched registers, CTL_FLUSH pending until the next frame start, TOP INTR EN/STATUS/CLEAR (the
//     status latches with its enable off), MDSS HW_INTR_STATUS, the INTF1 frame counter, and each frame's fetch of every rect's first
//     and last pixel through the SMMU (a fault is an underrun);
//   - time: a simulated clock with a frame every 8333 us; the vsync interrupt (when live) runs the SPI handler at a frame start.
// The tests: the table layout and its descriptors (stage 1 and 2), the window mapping and its guard, the bank plan for every route
// and bank kind, the in-place enable and its undo (readback refusals, a stuck TLB sync, a fault during the watch), the take-over of
// a bank the boot loader translates, the four ladder steps, the flip service (windows, LRU, TLB invalidation, refusals, the clean
// policy, the alpha bit, multirect), the safety reverts (missed latch, fault, underrun, the watch), the interrupt (service, misses),
// the rate-limited summary.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. dpu_flip_host.cpp -o /tmp/dpu_flip_host && /tmp/dpu_flip_host
#include "flip_rig.h"

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ----------------------------------------------------------------------------------------------------------------- tests
static void testTables()
{
  for (sm::Stage stage : {sm::Stage::s1, sm::Stage::s2}) {
    Ram ram;
    ram.alloc(size_t(sm::kTablePages) * 512);
    sm::Tables t;
    t.cpu = ram.cpu.data();
    t.pa = ram.pa;
    t.stage = stage;
    sm::buildTables(t, [&](const void *p, size_t n) { ram.clean(p, n); });
    CHECK(ram.coherent());
    Walk w = sm::lookup(t, uint32_t(kSplash) + 0x1234);
    CHECK(w.ok && w.pa == kSplash + 0x1234 && w.level == 1);
    CHECK(sm::lookup(t, 0x80000000u).ok && sm::lookup(t, 0x80000000u).pa == 0x80000000u);
    CHECK(sm::lookup(t, 0xffffffffu).ok && sm::lookup(t, 0xffffffffu).pa == 0xffffffffu);
    CHECK(!sm::lookup(t, 0x1000).ok);                     // nothing below the windows
    CHECK(!sm::lookup(t, sm::kSurfaces.base).ok);            // windows empty
    CHECK(!sm::lookup(t, 0x40000000).ok);                 // 1-2 GiB unmapped
    const uint64_t l1_3 = t.page(sm::kL1Page)[3];
    CHECK((l1_3 & sm::kAf) && sm::descWritable(stage, l1_3) && (l1_3 & 3u) == 1u && (l1_3 & sm::kXn));
    if (stage == sm::Stage::s1) CHECK(((l1_3 >> 2) & 7u) == 0 && ((l1_3 >> 6) & 3u) == 1);   // AttrIndx 0, AP 01
    else CHECK(((l1_3 >> 2) & 0xfu) == 5 && ((l1_3 >> 6) & 3u) == 3);                    // MemAttr NC, S2AP RW
    // A surface in slot 1: 16 KiB pages, not contiguous.
    FakeSurface a(0x8d0000000ull, 2400ull * 13568);
    const char *why = nullptr;
    CHECK(sm::mapSlot(t, sm::kSurfaces, 1, a.pages.data(), unsigned(a.pages.size()), 0x8c2000000ull, [&](const void *p, size_t n) { ram.clean(p, n); }, &why));
    CHECK(ram.coherent());
    bool all = true;
    for (size_t i = 0; i < a.pages.size(); i += 97) {
      const Walk p = sm::lookup(t, sm::kSurfaces.iova(1) + uint32_t(i) * 4096 + 8);
      all &= p.ok && p.pa == a.pages[i] + 8 && p.level == 3 && !sm::descWritable(stage, p.desc[2]);
    }
    CHECK(all);
    const uint32_t end = sm::kSurfaces.iova(1) + uint32_t(a.pages.size()) * 4096;
    CHECK(sm::lookup(t, end).ok && sm::lookup(t, end).pa == 0x8c2000000ull);                       // the guard
    CHECK(sm::lookup(t, end + 3 * 4096).ok && sm::lookup(t, end + 3 * 4096).pa == 0x8c2003000ull);
    CHECK(!sm::lookup(t, end + 4 * 4096).ok);
    CHECK(!sm::lookup(t, sm::kSurfaces.iova(0)).ok && !sm::lookup(t, sm::kSurfaces.iova(2)).ok);
    // A table write without a clean is not seen by the walker's memory.
    t.l3(sm::kSurfaces, 2)[0] = sm::pageDesc(stage, 0x8d0000000ull, false);
    CHECK(!ram.coherent());
    ram.clean(t.l3(sm::kSurfaces, 2), 8);
    sm::unmapSlot(t, sm::kSurfaces, 1, [&](const void *p, size_t n) { ram.clean(p, n); });
    sm::unmapSlot(t, sm::kSurfaces, 2, [&](const void *p, size_t n) { ram.clean(p, n); });
    CHECK(ram.coherent() && !sm::lookup(t, sm::kSurfaces.iova(1)).ok);
    // Refusals: outside XNU's RAM, unaligned, too many, a bad guard.
    uint64_t bad[2] = {0x80000000ull, 0x8d0000000ull};
    CHECK(!sm::mapSlot(t, sm::kSurfaces, 0, bad, 2, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    bad[0] = 0x8d0000800ull;
    CHECK(!sm::mapSlot(t, sm::kSurfaces, 0, bad, 2, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    std::vector<uint64_t> many(sm::kSurfaces.slotPages(), 0x8d0000000ull);
    CHECK(!sm::mapSlot(t, sm::kSurfaces, 0, many.data(), sm::kSurfaces.slotPages() - sm::kGuardPages + 1, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(!sm::mapSlot(t, sm::kSurfaces, 0, many.data(), UINT32_MAX, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(sm::mapSlot(t, sm::kSurfaces, 0, many.data(), sm::kSurfaces.slotPages() - sm::kGuardPages, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(!sm::mapSlot(t, sm::kSurfaces, 0, many.data(), 4, 0x8c2001000ull, [&](const void *, size_t) {}, &why));
    CHECK(!sm::mapSlot(t, sm::kSurfaces, sm::kSlots, many.data(), 4, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    // Verify the highest cursor slot (slot 15) translates both data and guard pages cleanly and out-of-range rejects.
    const uint64_t curPages[2] = {0x8e0000000ull, 0x8e0001000ull};
    CHECK(sm::mapSlot(t, sm::kCursors, sm::kCursorSlots - 1, curPages, 2, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    const Walk c0 = sm::lookup(t, sm::kCursors.iova(sm::kCursorSlots - 1));
    const Walk c1 = sm::lookup(t, sm::kCursors.iova(sm::kCursorSlots - 1) + 4096u);
    const Walk cg = sm::lookup(t, sm::kCursors.iova(sm::kCursorSlots - 1) + 8192u);
    CHECK(c0.ok && c0.pa == 0x8e0000000ull && c1.ok && c1.pa == 0x8e0001000ull && cg.ok && cg.pa == 0x8c2000000ull);
    CHECK(!sm::mapSlot(t, sm::kCursors, sm::kCursorSlots, curPages, 2, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
  }
  CHECK(sm::kTablePages == 146 && sm::kExternalTablePages == (sm::kExternalSurfaces.slots ? 176 : 0) && sm::kSurfaces.iova(3) == 0x1c000000u && sm::kSurfaces.slotPages() == 16384);
  CHECK(sm::kCursorSlots == 16 && sm::kCursors.iova(0) == 0x20000000u && sm::kCursors.iova(1) == 0x20200000u &&
        sm::kCursors.iova(15) == 0x21e00000u && sm::kCursors.slotPages() == 512);
  CHECK(sm::kTcrS1 == 0x00800020u && sm::tcr2S1(5) == 0x00038005u && sm::tcrS2(5) == 0x00050060u);
}

static void testSlotClockWrap()
{
  sm::Slots windows;
  int keys[sm::kSlots] = {};
  windows.clock = UINT64_MAX - 2;
  for (unsigned i = 0; i < sm::kSlots; ++i)
    windows.take(i, &keys[i], &keys[i], nullptr, 1);
  windows.shown = 3;
  windows.pending = 1;
  CHECK(windows.clock == 1 && windows.victim() == 0);
  CHECK(windows.find(&keys[0], &keys[0]) == 0 && windows.victim() == 2);
}

static void testPlan()
{
  {   // the expected case: bank off, stage 1, VA64
    SmmuModel smmu(0xe0);
    const SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    const sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false);
    CHECK(p.ok && p.route == Route::bankOff && p.stage == sm::Stage::s1 && p.bank == 2 && p.group == 5 && p.cb == (128 + 2) * 4096u);
    CHECK(p.pasize == 5);
    CHECK(!sm::planBank(m, smmu.rd(0x20), 0x00001005, false).ok);            // OAS 32 bits
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001015, false).pasize == 1);    // OAS 36 bits: XNU's RAM ends at 48 GiB
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001025, false).pasize == 2);    // OAS 40 bits
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001075, false).pasize == 5);    // above 48: 48
    CHECK(!sm::planBank(m, smmu.rd(0x20), 0x00000055, false).ok);            // no 4 KiB AArch64 tables
    CHECK(!sm::planBank(m, 0x2000007f, smmu.rd(0x28), false).ok);            // no stage 1
    const sm::BankRegs found{0xe0, 0, 0x12345000, 0x00030000, 0x80000000, 0xff44, 0};
    const sm::BankRegs w = sm::wantRegs(p, found, 0x8c1000000ull);
    CHECK(w.ttbr0lo == 0xc1000000u && w.ttbr0hi == 0x00030008u && w.tcr == 0x00800020u && w.tcr2 == 0x00038005u && w.mair0 == 0x44);
    CHECK(w.sctlr == 0x161);   // 0xe0 without CFCFG, with M, CFRE, CFIE, HUPCF
  }
  {   // translation on: only with the boot loader's tables verified
    SmmuModel smmu(0x1e5);
    const SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false).ok);
    const sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true);
    CHECK(p.ok && p.route == Route::bankOn);
    CHECK(sm::wantRegs(p, sm::BankRegs{0x1e5, 0, 0, 0, 0, 0, 0}, 0x8c1000000ull).sctlr == 0x165);   // CFCFG off, M CFRE CFIE on
  }
  {   // bypass, none, fault, level 1: refused
    SmmuModel smmu(0);
    smmu.regs[0xc00 + 4 * 5] = 0x00010000;
    SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    smmu.regs[0x800 + 4 * 5] = 0;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    SmmuModel s1(0xe0);
    m = surveySmmu(1, [&](uint32_t off) { return s1.rd(off); });
    CHECK(!sm::planBank(m, s1.rd(0x20), s1.rd(0x28), true).ok);
  }
  {   // stage 2 alone, off: ours, the stage 2 format; stage 2 on, nested, stage-2-fault and AArch32 banks: refused
    SmmuModel smmu(0);
    smmu.regs[0x1000 + 4 * 2] = 0x00000005;   // type 0, VMID 5
    SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false);
    CHECK(p.ok && p.stage == sm::Stage::s2 && route(m) == Route::other);
    CHECK(sm::wantRegs(p, sm::BankRegs{}, 0x8c1000000ull).tcr == 0x00050060u);
    smmu.regs[smmu.cb()] = 1;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    smmu.regs[smmu.cb()] = 0;
    for (uint32_t type : {2u, 3u}) {
      smmu.regs[0x1000 + 4 * 2] = type << 16;
      m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
      CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    }
    smmu.regs[0x1000 + 4 * 2] = 0x0001f000;
    smmu.regs[0x1800 + 4 * 2] = 0;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false).ok);
  }
}

struct Io {
  SmmuModel &m;
  HostHw *hw = nullptr;
  uint32_t rd(uint32_t off) { return m.rd(off); }
  void wr(uint32_t off, uint32_t v) { m.wr(off, v); }
  void delayUs(uint32_t us)
  {
    if (hw) hw->advance(us);
  }
};

static void testEnable()
{
  {   // the expected case, with the display fetching the splash through the new table every frame of the watch
    Rig r;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    uint64_t *cpu = nullptr, pa = 0;
    r.hw.allocTables(&cpu, &pa);
    sm::Tables t{cpu, pa, p.stage};
    sm::buildTables(t, [&](const void *q, size_t n) { r.ram.clean(q, n); });
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const unsigned before = r.smmu.translations;
    const sm::EnableResult e = sm::enableBank(p, found, pa, 50000, io);
    CHECK(e.ok && e.watchedUs == 50000 && e.fsr == 0);
    CHECK(r.smmu.translations > before + 20);              // 6 frames x 4 fetches, all identity
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == kSplash && !(r.dpu.status & (1u << 26)));
    CHECK(r.smmu.onlyBankWrites());                        // the route is never written
    // Order: TTBR0 first, SCTLR (M) last; the TLB synced before M.
    size_t ttbr = 99, sync = 99, sctlr = 99;
    for (size_t i = 0; i < r.smmu.writes.size(); ++i) {
      const uint32_t off = r.smmu.writes[i].first - p.cb;
      if (off == sm::kTtbr0Lo && ttbr == 99) ttbr = i;
      if (off == sm::kTlbSync) sync = i;
      if (off == sm::kSctlr) sctlr = i;
    }
    CHECK(ttbr < sync && sync < sctlr && sctlr == r.smmu.writes.size() - 1);
    for (auto &w : r.smmu.writes)   // the TLB operations' ignored values are never 0; MAIR1 is not written
      CHECK((w.second != 0 || (w.first - p.cb != sm::kTlbiAll && w.first - p.cb != sm::kTlbSync)) && w.first - p.cb != sm::kMair1);
    CHECK(r.smmu.rd(p.cb) == 0x161 && r.smmu.rd(p.cb + sm::kTcr2) == 0x38005 && r.smmu.rd(p.cb + sm::kMair0) == 0x44);
    // Back as found.
    CHECK(sm::restoreBank(p, found, io));
    const sm::BankRegs now = sm::readBank(io, p.cb);
    CHECK(now.sctlr == found.sctlr && now.ttbr0lo == found.ttbr0lo && now.ttbr0hi == found.ttbr0hi && now.tcr == found.tcr &&
          now.tcr2 == found.tcr2 && now.mair0 == found.mair0);
  }
  {   // the bank ignores TTBR0: refused, as found
    Rig r;
    r.smmu.ignoreTtbr = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && std::strstr(e.why, "ignores") && e.restored);
    CHECK(r.smmu.rd(p.cb) == 0xe0 && r.smmu.rd(p.cb + sm::kTcr) == found.tcr);
  }
  {   // a stuck TLB sync: refused before M, as found
    Rig r;
    r.smmu.syncStuck = true;
    Io io{r.smmu, nullptr};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && std::strstr(e.why, "TLB") && !(r.smmu.rd(p.cb) & 1u));
  }
  {   // M does not stick: refused, SCTLR exactly as found
    Rig r;
    r.smmu.ignoreSctlrM = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && e.restored && r.smmu.rd(p.cb) == 0xe0);
  }
  {   // the walk starts at level 0 (what SM8550 seemed to do with SEP 0): the splash faults, the watch catches it, undone
    Rig r;
    r.smmu.walkFromLevel0 = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    uint64_t *cpu = nullptr, pa = 0;
    r.hw.allocTables(&cpu, &pa);
    sm::Tables t{cpu, pa, p.stage};
    sm::buildTables(t, [&](const void *q, size_t n) { r.ram.clean(q, n); });
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, pa, 50000, io);
    CHECK(!e.ok && (e.fsr & 2u) && e.farLo == uint32_t(kSplash) && e.watchedUs < 10000 && e.restored);
    CHECK(r.smmu.rd(p.cb) == 0xe0 && !(r.smmu.rd(p.cb + sm::kFsr) & sm::kFsrFaults));
    r.dpu.status = 0;
    r.hw.advance(9000);
    CHECK(!(r.dpu.status & (1u << 26)) && r.dpu.lastFetch[0] == kSplash);   // the bank off again: the splash fetched as before
  }
}

static void testBankOn()
{
  // The boot loader's table at 0x9e000000: 1 GiB identity blocks for 2-4 GiB (SunUEFI's "translation on?" case).
  BootTables boot;
  boot.mem[0x9e000000 + 8 * 2] = 0x80000000ull | 0x401;
  boot.mem[0x9e000000 + 8 * 3] = 0xc0000000ull | 0x401;
  Rig r(0, 0x1e5);
  r.smmu.boot = &boot;
  r.smmu.regs[r.smmu.cb() + sm::kTcr] = 32;
  r.smmu.regs[r.smmu.cb() + sm::kTcr2] = 0x38005;
  r.smmu.regs[r.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
  r.smmu.regs[r.smmu.cb() + sm::kTtbr0Hi] = 0x00050000;
  r.m = surveySmmu(2, [&](uint32_t off) { return r.smmu.rd(off); });
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == kSplash);
  unsigned walks = 0;
  uint64_t bad = 0;
  CHECK(splashIdentity(r.m.found[0].bank, [&](uint64_t a) { return boot.load64(a); }, &walks, &bad) && walks == 23);
  BootTables shifted = boot;
  shifted.mem[0x9e000000 + 8 * 3] = 0x880000000ull | 0x401;   // the splash elsewhere: not identity
  CHECK(!splashIdentity(r.m.found[0].bank, [&](uint64_t a) { return shifted.load64(a); }, &walks, &bad) && bad == kSplash);
  CHECK(!r.ready(false) && r.hw.said("walk them first"));
  Rig q(0, 0x1e5);
  q.smmu.boot = &boot;
  q.smmu.regs[q.smmu.cb() + sm::kTcr] = 32;
  q.smmu.regs[q.smmu.cb() + sm::kTcr2] = 0x38005;
  q.smmu.regs[q.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
  q.smmu.regs[q.smmu.cb() + sm::kTtbr0Hi] = 0x00050000;
  q.m = surveySmmu(2, [&](uint32_t off) { return q.smmu.rd(off); });
  CHECK(q.ready(true));
  CHECK(q.smmu.writes.size() > 3 && q.smmu.writes[0].first == q.smmu.cb() && q.smmu.writes[0].second == (0x1e5u & ~1u));   // off first
  CHECK(q.smmu.rd(q.smmu.cb() + sm::kTtbr0Lo) == uint32_t(q.ram.pa) && (q.smmu.rd(q.smmu.cb() + sm::kTtbr0Hi) >> 16) == 5);   // ASID kept
  CHECK(q.f.smmuStop("test") && q.smmu.rd(q.smmu.cb()) == 0x1e5 && q.smmu.rd(q.smmu.cb() + sm::kTtbr0Lo) == 0x9e000000);
  q.hw.advance(9000);
  CHECK(q.dpu.lastFetch[0] == kSplash && q.smmu.onlyBankWrites());
}

static void testLadder()
{
  {   // step 1: three reflushes, interrupt
    Rig r;
    r.f.cfg.level = 1;
    CHECK(r.f.ladder(r.s, r.m, false));
    CHECK(r.hw.said("flip 1: reflush 3/3") && r.hw.said("B1b step 1 passed") && r.hw.handled >= 3 && r.hw.strays == 0);
    CHECK(r.f.state == State::off && r.dpu.flushWrites == 3 && r.smmu.writes.empty());
    // Only the pipes' address/stride/format, the CTL flush and the interrupt enable/clear were written, all pipe values as found.
    std::set<uint64_t> allowed = {DpuModel::kFlush, kMdp + kTopIntrEn, kMdp + kTopIntrClear};
    for (unsigned v = 0; v < 2; ++v)
      for (uint32_t off : {kSrc0Addr, kYStride0, kSrcFormat}) allowed.insert(kMdp + kPipes[v].base + off);
    bool ok = true;
    for (auto &w : r.dpu.writes) {
      ok &= allowed.count(w.first) != 0;
      if (w.first == kMdp + kPipes[0].base + kSrc0Addr || w.first == kMdp + kPipes[1].base + kSrc0Addr) ok &= w.second == uint32_t(kSplash);
      if (w.first == kMdp + kPipes[1].base + kYStride0) ok &= w.second == kSplashStride;
      if (w.first == kMdp + kPipes[1].base + kSrcFormat) ok &= w.second == 0x000237ffu;
      if (w.first == DpuModel::kFlush) ok &= w.second == 0x3;
    }
    CHECK(ok);
    CHECK(r.dpu.en == 0);   // the vsync enable only while a flush is pending
  }
  {   // polled
    Rig r;
    r.f.cfg.level = 1;
    r.f.cfg.irq = false;
    r.hw.irq = false;
    CHECK(r.f.ladder(r.s, r.m, false) && r.hw.handled == 0);
  }
  {   // a flush that never latches: failed, nothing more
    Rig r;
    r.f.cfg.level = 4;
    r.dpu.latchNever = true;
    CHECK(!r.f.ladder(r.s, r.m, false) && r.f.state == State::failed && r.hw.said("did NOT latch") && r.smmu.writes.empty());
  }
  {   // an underrun before any flip: stopped
    Rig r;
    r.f.cfg.level = 1;
    r.dpu.underrunNext = true;
    CHECK(!r.f.ladder(r.s, r.m, false) && r.hw.said("an underrun before any flip"));
    Rig q;
    q.f.cfg.level = 1;
    q.f.cfg.underrun = false;
    q.dpu.underrunNext = true;
    CHECK(q.f.ladder(q.s, q.m, false));
  }
  {   // another block holds the MDSS line: no interrupt wanted
    Rig r;
    r.dpu.mdssOther = 1u << 4;
    r.f.cfg.level = 1;
    CHECK(r.f.ladder(r.s, r.m, false) && !r.f.interruptWanted() && !r.hw.attached && r.hw.handled == 0);
    CHECK(r.hw.said("another block holds the line"));
  }
  {   // the status does not latch with its enable off: underruns enabled to latch
    Rig r;
    r.dpu.rawLatch = false;
    r.f.cfg.level = 1;
    r.hw.irq = false;
    r.f.cfg.irq = false;
    CHECK(r.f.setup(r.s) && !r.f.rawLatch && r.f.baseEn == kUnderrunBits && r.dpu.en == kUnderrunBits);
  }
  {   // step 2: 64 rows lower while held, then back; the addresses as found at the end
    Rig r;
    r.f.cfg.level = 2;
    r.f.cfg.holdMs = 100;
    CHECK(r.f.ladder(r.s, r.m, false) && r.hw.said("B1b step 2 passed"));
    CHECK(r.hw.said("address fc8d4000"));   // 0xfc800000 + 64 * 13568
    CHECK(r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash) && r.dpu.act(1, kSrc0Addr) == uint32_t(kSplash) && r.smmu.writes.empty());
  }
  {   // step 3: the test pattern through window 0, then the bank as found
    Rig r;
    r.f.cfg.level = 3;
    r.f.cfg.holdMs = 100;
    r.f.cfg.minuteMs = 2000;
    std::vector<uint64_t> shown;
    CHECK(r.f.ladder(r.s, r.m, false) && r.hw.said("B1b step 3 passed"));
    CHECK(r.hw.testBuf.refs == 0 && r.hw.liveCookies == 0);
    CHECK(r.smmu.rd(r.smmu.cb()) == 0xe0 && r.smmu.rd(r.smmu.cb() + sm::kTtbr0Lo) == 0x12345000 && r.smmu.onlyBankWrites());
    CHECK(r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash) && r.dpu.lastFetch[0] == kSplash);
  }
  {   // step 3, the pattern on the panel: what the DPU fetched is the buffer's pages
    Rig r;
    r.f.cfg.level = 3;
    CHECK(r.f.setup(r.s) && r.f.smmuStart(r.m, false));
    unsigned count = 0;
    void *cookie = nullptr;
    CHECK(r.hw.testBuffer(r.f.pages, sm::kSurfaces.slotPages(), &count, &cookie));
    const char *why = nullptr;
    CHECK(r.f.mapPages(sm::kSurfaces, 0, count, &why));
    CHECK(r.f.flushTo(Target{sm::kSurfaces.iova(0), kSplashStride, true}).ok);
    r.hw.advance(9000);
    const auto &tp = r.hw.testBuf.pages;
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == tp[0] && r.dpu.lastFetch[2] == tp[1] + 6784 % 4096);
    CHECK(r.dpu.lastFetch[3] == tp.back() + 4095 && !(r.smmu.rd(r.smmu.cb() + sm::kFsr) & sm::kFsrFaults));
    CHECK(r.dpu.act(0, kSrcFormat) == 0x000236ffu);   // alpha cleared on a surface
    CHECK(r.f.flushTo(Target{}).ok && r.dpu.act(0, kSrcFormat) == 0x000237ffu);
    r.hw.surfaceRelease(cookie);
  }
  {   // step 4 refused: tables not allocatable, bank changed since the survey
    Rig r;
    r.hw.allocFails = true;
    CHECK(!r.ready() && r.f.state == State::failed && r.hw.said("no memory for the tables"));
    BootTables boot;   // the bank turned on behind the survey's back, with an identity table (the display keeps fetching)
    boot.mem[0x9e000000 + 8 * 2] = 0x80000000ull | 0x401;
    boot.mem[0x9e000000 + 8 * 3] = 0xc0000000ull | 0x401;
    Rig q;
    q.smmu.boot = &boot;
    q.smmu.regs[q.smmu.cb() + sm::kTcr] = 32;
    q.smmu.regs[q.smmu.cb() + sm::kTcr2] = 0x38005;
    q.smmu.regs[q.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
    q.smmu.regs[q.smmu.cb()] = 0xe1;
    CHECK(!q.ready() && q.hw.said("changed since the survey"));
  }
}

static void testService()
{
  Rig r;
  CHECK(r.ready() && r.hw.said("serving flips"));
  CHECK(r.smmu.rd(r.smmu.cb()) == 0x161);
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568), c(0x8f0000000ull, 2400ull * 13568),
      d(0x900000000ull + 0x4000000, 2400ull * 13568), e(0x910000000ull, 2400ull * 13568 + 16384);
  Sm8750DpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latchUs > 0 && q.latchUs < 8400);
  r.hw.advance(9000);
  CHECK(r.dpu.act(0, kSrc0Addr) == sm::kSurfaces.iova(0) && r.dpu.act(1, kSrc0Addr) == sm::kSurfaces.iova(0) && r.dpu.act(1, kSrcXy) == 1696);
  CHECK(r.dpu.lastFetch[0] == a.pages[0] && r.dpu.lastFetch[2] == a.pages[1] + 6784 % 4096 && r.dpu.lastFetch[3] == a.pages.back() + 4095);
  CHECK(a.refs == 1 && r.f.st.cleans == 1 && a.cleans == 0 && r.f.slots.shown == 0 && r.dpu.act(0, kSrcFormat) == 0x000236ffu);
  CHECK(r.hw.said("flip 1: 3392x2400 row 13568 -> window 0 iova 0x10000000 (mapped now)"));
  // B, then A again (its window kept), C, D: four windows.
  q = req(&b);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == 1 && a.refs == 1);
  q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == 0 && r.f.st.maps == 2);
  q = req(&c);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == 2);
  q = req(&d);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == 3 && r.f.slots.used() == 4);
  // E takes the least recently used window that is not on screen: B's (window 1). The TLB had B's translations of it.
  r.hw.advance(9000);
  q = req(&e);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == 1 && b.refs == 0 && e.refs == 1 && r.f.st.evictions == 1 && q.latched == 1);
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch[0] == e.pages[0] && r.dpu.lastFetch[3] == e.pages[(2399ull * 13568 + 13567) / 4096] + (2399ull * 13568 + 13567) % 4096);
  // E again: no flush, cleaned again (not verified write-combined: the whole backing through the aperture).
  const unsigned flushes = r.dpu.flushWrites;
  const uint64_t cleans = r.f.st.cleans;
  q = req(&e);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.dpu.flushWrites == flushes && r.f.st.cleans == cleans + 1 && r.f.st.reshows == 1 && q.latched == 0);
  // Refusals: nothing written to the pipes.
  const size_t writes = r.dpu.writes.size();
  q = req(&a, 13568, 0x52476841);   // 'RGhA'
  CHECK(r.f.request(q) == kSm8750DpuFlipFormat);
  q = req(&a, 12804);
  CHECK(r.f.request(q) == kSm8750DpuFlipStride);
  q = req(&a, 0x10000);
  CHECK(r.f.request(q) == kSm8750DpuFlipStride);
  q = req(&a, 12736);
  CHECK(r.f.request(q) == kSm8750DpuFlipStride);
  q = req(&a);
  q.width = 1696;
  CHECK(r.f.request(q) == kSm8750DpuFlipSize);
  q = req(&a);
  q.offset = 32;
  CHECK(r.f.request(q) == kSm8750DpuFlipAlign);
  q = req(&a);
  q.planes = 2;
  CHECK(r.f.request(q) == kSm8750DpuFlipPlanes);
  q = req(&a);
  q.version = kSm8750DpuFlipVersion + 1;
  CHECK(r.f.request(q) == kSm8750DpuFlipVersionMismatch);
  FakeSurface small(0x920000000ull, 2399ull * 13568);
  q = req(&small);
  CHECK(r.f.request(q) == kSm8750DpuFlipSize);
  FakeSurface huge(0x930000000ull, 65ull << 20);
  q = req(&huge);
  CHECK(r.f.request(q) == kSm8750DpuFlipSize && huge.refs == 0);
  FakeSurface broken(0x940000000ull, 2400ull * 13568);
  broken.mapFails = true;
  q = req(&broken);
  CHECK(r.f.request(q) == kSm8750DpuFlipMemory && broken.refs == 0);
  CHECK(r.dpu.writes.size() == writes && r.f.slots.shown == 1);
  // A wider row (13696) and a surface larger than the panel.
  FakeSurface wide(0x950000000ull, 2416ull * 13696);
  q = req(&wide, 13696);
  q.width = 3424;
  q.height = 2416;
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  r.hw.advance(9000);
  CHECK((r.dpu.act(0, kYStride0) & 0xffffu) == 13696 && r.dpu.lastFetch[3] == wide.pages[(2399ull * 13696 + 13567) / 4096] + (2399ull * 13696 + 13567) % 4096);
  // Back to the boot framebuffer.
  q = req(nullptr);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == -1 && r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash));
  CHECK((r.dpu.act(0, kYStride0) & 0xffffu) == kSplashStride && r.dpu.act(0, kSrcFormat) == 0x000237ffu);
  const unsigned again = r.dpu.flushWrites;
  q = req(nullptr);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.dpu.flushWrites == again);   // already there
  // All windows in use with one on screen and none free: the LRU one that is not shown goes.
  q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  CHECK(r.f.slots.victim() >= 0 && r.f.slots.victim() != r.f.slots.shown);
  // The summary after a minute.
  r.hw.advance(61000000);
  q = req(&c);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.hw.said("flips: ") && r.hw.said("copies avoided"));
  CHECK(r.smmu.onlyBankWrites() && r.hw.irqLive() && r.hw.strays == 0);
}

static void testClean()
{
  // One policy: a surface not verified write-combined is cleaned whole through the DRAM aperture at every flip, never through a
  // cacheable alias; a clean that fails refuses the frame and the panel keeps what it shows.
  Rig r;
  CHECK(r.ready());
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
  Sm8750DpuFlipRequest q = req(&a);
  CHECK(r.f.request(q, true) == kSm8750DpuFlipShown && r.f.st.cleans == 1 && r.f.st.cleanSkips == 0);
  q = req(&b);
  CHECK(r.f.request(q, true) == kSm8750DpuFlipShown && r.f.st.cleans == 2 && r.f.st.cleanSkips == 0);
  CHECK(a.cleans == 0 && b.cleans == 0);
  r.hw.failCleanBytes = UINT64_MAX;
  q = req(&a);
  CHECK(r.f.request(q, true) == kSm8750DpuFlipClean && r.f.slots.slot[r.f.slots.shown].key == &b && r.f.st.cleanFailures >= 1);
}

static void testConditionalClean()
{
  constexpr uint64_t pixels = 2400ull * 13568;
  constexpr uint64_t allocation = pixels + 8192;
  FakeSurface a(0x8d0000000ull, allocation), b(0x8e0000000ull, allocation), c(0x8f0000000ull, allocation);
  FakeSurface d(0x900000000ull, allocation), e(0x910000000ull, allocation);
  for (auto *surface : {&a, &b, &c, &d, &e}) surface->cacheMode = kSurfaceWriteCombined;
  Rig r;
  CHECK(r.ready());
  const auto show = [&](FakeSurface &surface, bool complete = true) {
    auto q = req(&surface);
    return r.f.request(q, complete);
  };

  r.hw.traceClean = true;
  for (int i = 0; i < 5; ++i) {
    for (auto *surface : {&a, &b, &c}) {
      r.hw.cleanEvents.clear();
      r.hw.cleanEvents.emplace_back(i % 2 ? "CPU published" : "GPU retired");
      CHECK(show(*surface) == kSm8750DpuFlipShown);
      const auto &events = r.hw.cleanEvents;
      const auto checks = std::count(events.begin(), events.end(), "check");
      const auto check = std::find(events.begin(), events.end(), "check");
      const auto clean = std::find(events.begin(), events.end(), "clean");
      const auto flush = std::find(events.begin(), events.end(), "flush");
      CHECK(flush != events.end());
      if (i == 0) {
        // Initial bind performs pre-clean verify() + one-time post-clean TOCTOU verify() (2 walks, down from 3).
        CHECK(checks == 2 && check < clean && clean < flush);
        CHECK(std::find(check, flush, "barrier") != flush);
      } else {
        // Retained, pinned, initialized swapchain slots skip per-flip page-attribute walks and cache cleans.
        CHECK(checks == 0 && clean == events.end());
        CHECK(std::find(events.begin(), flush, "barrier") != flush);
      }
    }
  }
  CHECK(r.f.st.maps == 3 && r.f.st.cleanInits == 3 && r.f.st.cleans == 3 && r.f.st.cleanSkips == 12);
  CHECK(r.f.st.cleanUs == 300 && r.f.st.cleanCheckUs == 60);
  CHECK(r.ram.cleans >= 3 && r.smmu.onlyBankWrites());

  r.hw.cleanEvents.clear();
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanSkips == 13);
  CHECK((r.hw.cleanEvents == std::vector<std::string>{"barrier"}));
  auto q = req(&c);
  q.offset = 4096;
  CHECK(r.f.request(q, true) == kSm8750DpuFlipShown && r.f.current.base % sm::kSurfaces.slotBytes == 4096);
  CHECK(r.f.st.cleanInits == 3 && r.f.st.cleanSkips == 14);
  q.offset = UINT64_MAX - 63;
  CHECK(r.f.request(q, true) == kSm8750DpuFlipSize && r.f.st.cleanSkips == 14);

  // While initialized, steady-state flips skip the full page walk; invalidating or rebinding triggers a full
  // page-attribute re-verification covering the entire backing (including the last page outside the pixel span).
  r.hw.nonWcPage = c.pages.back();
  r.hw.cleanEvents.clear();
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanSkips == 15);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "check") == 0 &&
        std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "clean") == 0);
  r.f.invalidateCleanEpochs();
  r.hw.cleanEvents.clear();
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::attributes)] == 1);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "check") == 1);
  r.hw.nonWcPage = 0;
  r.hw.cleanEvents.clear();
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanInits == 4);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "check") == 2);
  c.cacheMode = 0x700;
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::mode)] == 1);
  c.cacheMode = kSurfaceWriteCombined;
  CHECK(show(c, false) == kSm8750DpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::handoff)] == 1);
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanInits == 5);

  r.f.cfg.forceFullClean = true;
  r.hw.cleanEvents.clear();
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::forced)] == 1);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "clean") == 1);
  CHECK(r.f.st.cleanSkips == 15 && !r.f.cleanEpochs[r.f.slots.shown].initialized);
  r.f.cfg.forceFullClean = false;
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanInits == 6);
  r.hw.failCleanBytes = allocation;   // the required initial clean fails; the scanout-only fallback works
  CHECK(show(d) == kSm8750DpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::initialClean)] == 1);
  CHECK(r.f.st.cleanFailures == 1 && r.f.st.cleanInits == 6 && r.f.st.cleanFull == 5);
  r.hw.failCleanBytes = UINT64_MAX;
  CHECK(show(e) == kSm8750DpuFlipClean && r.f.st.cleanFailures == 3 && r.f.st.cleanInits == 6);
  CHECK(r.f.slots.slot[r.f.slots.shown].key == &d && r.f.st.cleanSkips == 15);
  CHECK(a.refs == 0 && r.f.st.evictions == 1);
  r.hw.failCleanBytes = 0;
  CHECK(show(e) == kSm8750DpuFlipShown && r.f.st.cleanInits == 7);
  r.hw.cleanEvents.clear();
  CHECK(show(a) == kSm8750DpuFlipShown && r.f.st.cleanInits == 8 && a.refs == 1);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "check") == 2);
  q = req(&a);
  q.memory = &q;   // new descriptor for the same surface identity -> rebind triggers re-verification
  r.hw.cleanEvents.clear();
  CHECK(r.f.request(q, true) == kSm8750DpuFlipShown && r.f.st.cleanInits == 9 && a.refs == 2);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "check") == 2);
  CHECK(show(a) == kSm8750DpuFlipShown && r.f.st.cleanInits == 10);

  e.mapFails = true;
  q = req(&e);
  q.memory = &q;
  CHECK(r.f.request(q, true) == kSm8750DpuFlipMemory && r.f.st.cleanInits == 10);
  // The failed replacement invalidated e's old epoch. Initialize it again before testing a failed skip.
  CHECK(show(e) == kSm8750DpuFlipShown && r.f.st.cleanInits == 11);
  r.dpu.latchNever = true;
  // A successful acquisition clean preceding a failed latch is a pass, but never a shown initialization.
  c.cacheMode = kSurfaceWriteCombined;
  CHECK(show(c) == kSm8750DpuFlipLatch && r.f.st.cleanInits == 11 && r.f.st.cleanSkips == 15 && r.f.st.cleanFull == 5);
  CHECK(r.f.st.flips + r.f.st.reshows == r.f.st.cleanInits + r.f.st.cleanSkips + r.f.st.cleanFull);
}

static void testVariants()
{
  {   // VIG1 by its address (+6784), SRC_XY 0
    Rig r(1);
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13696);
    Sm8750DpuFlipRequest q = req(&a, 13696);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    CHECK(r.dpu.act(1, kSrc0Addr) == sm::kSurfaces.iova(0) + 6784 && r.dpu.act(0, kSrc0Addr) == sm::kSurfaces.iova(0));
    q = req(nullptr);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.dpu.act(1, kSrc0Addr) == uint32_t(kSplash) + 6784);
  }
  {   // one DMA pipe, multirect: SRC0 and SRC1, both stride halves, the DMA0 flush bit
    Rig r(2);
    CHECK(r.ready() && r.f.path.count == 1 && r.f.path.rects == 2 && r.f.path.flushMask == (1u << 11) && !r.f.path.clear);
    FakeSurface a(0x8d0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    CHECK(r.dpu.act(4, kSrc0Addr) == sm::kSurfaces.iova(0) && r.dpu.act(4, kSrc1Addr) == sm::kSurfaces.iova(0) + 6784);
    CHECK(r.dpu.act(4, kYStride0) == (13568u << 16 | 13568u));
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[2] == a.pages[1] + 6784 % 4096);
    q = req(nullptr);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.dpu.act(4, kSrc1Addr) == uint32_t(kSplash) + 6784);
  }
  {   // the flush override
    Rig r;
    r.f.cfg.flush = 0x20003;
    r.f.cfg.level = 1;
    CHECK(r.f.ladder(r.s, r.m, false) && r.f.path.flushMask == 0x20003);
  }
  {   // not flippable: command mode, no splash pipe, an RGBA format
    Rig r;
    r.dpu.regs[kMdp + kCtlBase + kCtlTop] |= 1u << 17;
    survey(r.s, [&](uint64_t pa) { return r.dpu.rd(pa); });
    CHECK(!flipPath(r.s, 0).ok);
    Rig q;
    q.dpu.regs[kMdp + kPipes[0].base + kUnpack] = 0x03010002;
    survey(q.s, [&](uint64_t pa) { return q.dpu.rd(pa); });
    CHECK(!flipPath(q.s, 0).ok);
    Rig z;
    z.dpu.regs[kMdp + kPipes[0].base + kSrc0Addr] = 0x10000000;
    z.dpu.regs[kMdp + kPipes[1].base + kSrc0Addr] = 0x10000000;
    survey(z.s, [&](uint64_t pa) { return z.dpu.rd(pa); });
    CHECK(!flipPath(z.s, 0).ok);
  }
  CHECK(rectAddress(6784, Target{0x10000000, 13696, true}) == 0x10000000 + 6784);
  CHECK(rectAddress(10 * 13568 + 6784, Target{0x10000000, 13696, true}) == 0x10000000 + 10 * 13696 + 6784);
}

static void testSafety()
{
  {   // a flip that never latches: that frame refused, nothing reverted; the boot framebuffer and the next flip work
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    r.dpu.latchNever = true;
    CHECK(r.f.request(q) == kSm8750DpuFlipLatch && q.latched == 0 && r.f.state == State::ready);
    CHECK(r.f.st.latchTimeouts == 1 && r.f.shared.smmuOn && a.refs == 1 && r.f.slots.pending == 0 && r.f.slots.shown < 0);
    CHECK(!r.hw.said("revert"));
    q = req(nullptr);   // the caller's copy: not latched either, not reported as shown
    CHECK(r.f.request(q) == kSm8750DpuFlipLatch && q.latched == 0 && r.f.st.latchTimeouts == 2);
    r.dpu.latchNever = false;
    q = req(nullptr);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.slots.pending < 0);
    q = req(&a);   // the next frame flips zero-copy again
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.dpu.act(0, kSrc0Addr) == sm::kSurfaces.iova(0));
  }
  {   // a flip that latches after its timeout: the next request reads it back before it picks a window
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568), c(0x8f0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    const int shownA = r.f.slots.shown;
    r.f.cfg.latchMs = 5;   // shorter than a frame: this flip "misses"
    q = req(&b);
    CHECK(r.f.request(q) == kSm8750DpuFlipLatch && r.f.state == State::ready && r.f.slots.shown == shownA);
    const int pendingB = r.f.slots.pending;
    r.hw.advance(9000);   // the frame start comes: b latches
    r.f.cfg.latchMs = kLatchTimeoutMs;
    q = req(&c);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.st.lateLatches == 1 && r.f.slots.shown != pendingB);
    CHECK(r.f.state == State::ready && r.f.st.latchTimeouts == 1);
  }
  {   // an SMMU fault at a flip: told and cleared, the frame stays and the next ones flip, a compressed one too
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568), tiles(0x900000000ull, 33128448);
    const auto clean = [&] { return !(r.smmu.rd(r.smmu.cb() + sm::kFsr) & sm::kFsrFaults); };
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    r.smmu.faultAfter = 1;
    q = req(&b);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.smmuFaults() == 1 && r.hw.said("SMMU fault at a flip"));
    CHECK(r.f.state == State::ready && clean() && r.f.slots.slot[r.f.slots.shown].key == &b && !r.hw.said("revert"));
    r.smmu.faultAfter = 1;
    q = req(&tiles);
    q.flagsBytes = 0x26000;
    q.flagsRowBytes = 256;
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.smmuFaults() == 2 && r.f.st.compressedFlips == 1 && clean());
    q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.smmuFaults() == 2);
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == a.pages[0] && r.smmu.onlyBankWrites());
  }
  {   // a page that keeps faulting costs only itself: the frame's other fetches go on, the flips too, the log does not grow with them
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    r.smmu.badPage = sm::kSurfaces.iova(unsigned(r.f.slots.shown)) >> 12;
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch.size() == 3);
    for (unsigned i = 0; i < 40; ++i) {
      q = req(i & 1 ? &a : &b);
      CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
    }
    CHECK(r.f.state == State::ready && r.f.smmuFaults() >= 20 && r.hw.count("SMMU fault") == 8);
  }
  {   // an underrun at a flip: counted, the frame stays on the panel, the next one flips
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
    r.dpu.underrunNext = true;
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.state == State::ready && r.f.st.underruns == 1);
    CHECK(a.refs == 1 && r.f.shared.smmuOn && r.hw.said("underrun"));
    q = req(&b);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.st.underruns == 1);
  }
  {   // the watch: a fault while a surface is shown
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.watching());
    r.f.watch();
    CHECK(r.f.state == State::ready);
    r.smmu.faultAfter = 1;
    r.hw.advance(9000);
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch.size() == 4);   // a still picture, whole again before anybody looked
    r.f.watch();
    CHECK(r.f.state == State::ready && r.f.watching() && a.refs == 1 && r.f.smmuFaults() == 1);
    CHECK(r.hw.said("SMMU fault while a surface was shown") && !(r.smmu.rd(r.smmu.cb() + sm::kFsr) & sm::kFsrFaults));
  }
  {   // the watch: an underrun the handler cleared (sticky bits): counted, the surface stays
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    r.hw.sticky |= 1u << 28;
    r.f.watch();
    CHECK(r.f.state == State::ready && r.f.watching() && r.f.st.underruns == 1 && r.f.st.cleanUnderruns == 1);
  }
}

static void testIrq()
{
  DpuModel d;
  auto rd = [&](uint64_t pa) { return d.rd(pa); };
  auto wr = [&](uint64_t pa, uint32_t v) { d.wr(pa, v); };
  CHECK(serviceIrq(rd, wr) == 0);                         // nothing pending: a stray
  d.status = kVsyncIntf1 | 1u << 29;
  CHECK(serviceIrq(rd, wr) == 0);                         // pending but not enabled: the line is low, a stray
  d.en = kVsyncIntf1;
  CHECK(serviceIrq(rd, wr) == kVsyncIntf1 && d.status == 1u << 29);   // ours cleared, the rest kept
  d.mdssOther = 1u << 4;
  CHECK(serviceIrq(rd, wr) == 0);                         // DSI0's: not the DPU's
  // Interrupts that never come: three misses, then polled; the flips still latch.
  Rig r;
  CHECK(r.ready());
  r.hw.deliver = false;
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
  Sm8750DpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latchUs < 11000);
  for (int i = 0; i < 4 && r.hw.irqLive(); ++i) {
    q = req(i & 1 ? &a : &b);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  }
  CHECK(!r.hw.irqLive());
  q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  // No frame start for 60 ms (a stalled timing engine, or a slower mode): no vsync is pending, so no interrupt was lost.
  Rig t;
  CHECK(t.ready());
  t.hw.nextFrame = t.hw.now + 60000;
  q = req(&a);
  CHECK(t.f.request(q) == kSm8750DpuFlipShown && q.latchUs > 50000 && t.hw.misses == 0 && t.hw.irqLive());
}

// 2026-11-15 (zcflip1, zcflip-nc1): WindowServer's three frames got windows 0/1/2 at the first flips and kept them (a window is kept
// for the next flip of its surface, also once the boot framebuffer is back). Prepared kIODirectionOut, each was "prepared read only"
// for as long, and NativeGopDisplay's copy of it (a prepare with the memory's own direction) was refused: every copied frame black.
// Now a window prepares with the memory's own direction and only falls back to read-only, so a copy of any flipped surface prepares.
static void testSharedPrepare()
{
  {   // the model: the tablet's failure, and the rule's way out of it
    PrepareModel m;
    CHECK(m.prepare(true) && m.readOnly);           // the old window prepare: read-only first
    CHECK(!m.prepare(false) && m.refusals == 1);    // the copy: refused ("prepared read only")
    CHECK(m.prepareShared() == sm8750PrepareReadOnly && m.wired == 2);   // the rule: read-only as a fallback
    m.complete();
    m.complete();
    CHECK(m.wired == 0 && !m.readOnly && m.prepare(false) && !m.readOnly);   // the last complete clears the mark
    m.complete();
    PrepareModel locked;
    locked.writable = false;
    CHECK(locked.prepareShared() == sm8750PrepareReadOnly && locked.readOnly);   // cannot be written: read-only is all there is
    PrepareModel broken;
    broken.broken = true;
    CHECK(broken.prepareShared() == sm8750PrepareNone && broken.wired == 0);   // refused both ways: nothing to complete
  }
  Rig r;
  CHECK(r.ready());
  CHECK(r.hw.said("prepared with its own direction"));
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568), c(0x8f0000000ull, 2400ull * 13568);
  for (FakeSurface *s : {&a, &b, &c, &a, &b, &c}) {   // the boot's first frames: each takes a window once, then is shown again
    Sm8750DpuFlipRequest q = req(s);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    r.hw.advance(9000);
  }
  CHECK(r.f.st.maps == 3 && a.md.wired == 1 && b.md.wired == 1 && c.md.wired == 1);
  CHECK(!a.md.readOnly && !b.md.readOnly && !c.md.readOnly && r.hw.readOnlyPrepares == 0);
  Sm8750DpuFlipRequest back = req(nullptr);   // a cursor shows: the frame is copied into the boot framebuffer, that goes back on the panel
  CHECK(r.f.request(back) == kSm8750DpuFlipShown && r.f.slots.shown == -1);
  CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1);   // the windows keep their surfaces (and their prepares) for the next flips
  for (FakeSurface *s : {&a, &b, &c}) {   // the copy thread's map of each: prepared with the memory's own direction, no refusal
    CHECK(s->md.prepareShared() == sm8750PrepareShared && s->md.refusals == 0);
    s->md.complete();
  }
  // The copy had a surface first (its kept map), then the flip: both shared, the copy's map stays good.
  FakeSurface d(0x900000000ull + 0x4000000, 2400ull * 13568);
  CHECK(d.md.prepareShared() == sm8750PrepareShared);
  Sm8750DpuFlipRequest q = req(&d);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && d.md.wired == 2 && !d.md.readOnly && r.hw.readOnlyPrepares == 0);
  d.md.complete();
  // Someone else prepared a surface read-only first: the window falls back to read-only (counted), the flip is shown.
  FakeSurface e(0x910000000ull, 2400ull * 13568);
  CHECK(e.md.prepare(true));
  q = req(&e);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.hw.readOnlyPrepares == 1 && e.md.wired == 2 && e.md.refusals == 1);
  // A surface whose memory cannot be prepared at all: refused as memory, nothing held.
  FakeSurface g(0x920000000ull, 2400ull * 13568);
  g.md.broken = true;
  q = req(&g);
  CHECK(r.f.request(q) == kSm8750DpuFlipMemory && g.refs == 0 && g.md.wired == 0 && r.hw.said("not mapped: prepare failed"));
  // An evicted window completed its prepare: each surface is held once per window it has (e also by its other holder).
  CHECK(r.f.st.evictions >= 1);
  for (FakeSurface *s : {&a, &b, &c, &d}) CHECK(s->md.wired == unsigned(s->refs));
  CHECK(e.md.wired == unsigned(e.refs) + 1 && e.refs == 1);
}

static void testCheckSurface()
{
  Sm8750DpuFlipRequest q = req(nullptr);
  CHECK(checkSurface(q).result == kSm8750DpuFlipShown && checkSurface(q).bytes == 2399ull * 13568 + 13568);
  q.rowBytes = 13952;   // the widest row whose 2400 rows still fit a 32 MiB window with the guard
  CHECK(checkSurface(q).result == kSm8750DpuFlipShown);
  q.rowBytes = 0xffc0;
  CHECK(checkSurface(q).result == kSm8750DpuFlipSize);
  // A 5760x3240 tiled allocation plus metadata and the guard fits only the external pool.
  q = req(nullptr, 5760 * 4);
  q.width = 5760;
  q.height = 3240;
  q.flagsRowBytes = 384;
  q.flagsBytes = 0x4d000;
  CHECK(checkSurface(q, 5760, 3240).result == kSm8750DpuFlipSize);
  CHECK(checkSurface(q, 5760, 3240, sm::kExternalSurfaces.slotBytes).result == kSm8750DpuFlipShown);
  q.width = 6400;
  q.height = 3600;
  q.rowBytes = 6400 * 4;
  q.flagsRowBytes = 448;
  q.flagsBytes = 0x64000;
  CHECK(checkSurface(q, 6400, 3600, sm::kExternalSurfaces.slotBytes).result == kSm8750DpuFlipSize);
  // a raw '&BGA' request (its producer did not normalize it) is still refused by format, so it is copied
  q = req(nullptr);
  q.format = 0x26424741u;
  CHECK(checkSurface(q).result == kSm8750DpuFlipFormat);
  // the normalized one ('BGRA' at plane 0's rows, one plane) passes exactly as a plain 'BGRA' frame
  q.format = kFourccBgra;
  q.planes = 1;
  q.rowBytes = 13568;
  CHECK(checkSurface(q).result == kSm8750DpuFlipShown);
  q.rowBytes = 3392;   // the top-level row flip4 logged for '&BGA': not a pixel pitch, refused as a stride
  CHECK(checkSurface(q).result == kSm8750DpuFlipStride);
  q = req(nullptr);
  q.size = 8;
  CHECK(checkSurface(q).result == kSm8750DpuFlipVersionMismatch);
  CHECK(std::strcmp(sm8750DpuFlipResultName(kSm8750DpuFlipPaused), "paused") == 0 && std::strcmp(sm8750DpuFlipResultName(99), "?") == 0);
}


// sm8750-dpu-cadence and sm8750-dpu-clean-threads' portable parts (DpuCadence.h), then the flipper's cadence on the 120 Hz model.
// A frame of the panel's size as SurfacePixels.h lays it out: the pipes decode it, take a plain one again after it with the boot's
// words, scale it, and get everything back after a sleep.
static void testCompressed()
{
  Rig r(3);
  CHECK(r.ready() && r.f.ubwcReady);
  const uint64_t pipe = kMdp + kPipes[0].base;
  r.dpu.regs[pipe + kCreqLut0] = 0x11223344;
  r.f.plainRows[0].capture(r.hw, pipe);
  const std::map<uint64_t, uint32_t> boot = r.dpu.regs;
  FakeSurface tiles(0x900000000ull, 33128448), rows(0x910000000ull, 2400ull * 13568);
  const auto compressed = [&] {
    Sm8750DpuFlipRequest q = req(&tiles);
    q.flagsBytes = 0x26000;
    q.flagsRowBytes = 256;
    return q;
  };
  Sm8750DpuFlipRequest q = compressed();
  CHECK(checkSurface(q).result == kSm8750DpuFlipShown && checkSurface(q).bytes == 32718848);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched);
  const uint32_t slot = smmu::kSurfaces.iova(unsigned(r.f.slots.shown));
  for (unsigned i = 0; i < 4; ++i) {
    const uint64_t b = kMdp + kPipes[i].base;
    const auto is = [&](uint32_t off, uint32_t v) { return r.dpu.rd(b + off) == v; };
    CHECK(is(kSrc0Addr, slot + 0x26000) && is(kSrc2Addr, slot) && is(kYStride0, 13568) && is(kYStride1, 256));
    CHECK(is(kSrcFormat, 0x800236ffu) && is(kUnpack, 0x03010002) && (r.dpu.rd(b + kOpMode) & 7) == 1 && is(kUbwcStatic, 0xc0000000u));
    CHECK(is(kFetchConfig, 0x000c0087) && is(kCdpCntl, 0xf) && is(kCreqLut0, 0x44556677) && is(kCreqLut1, 0x00112233));
    CHECK(is(kSrcXy, i * (kPanelWidth / 4)));
  }
  CHECK(r.dpu.rd(kMdss + 0x144) == 0x103e && r.dpu.rd(kMdss + 0x150) == 4 && r.dpu.rd(kMdss + 0x154) == 1);
  // A plain frame, then the boot framebuffer.
  q = req(&rows);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  const auto plain = [&](unsigned i) {
    for (const uint32_t off : {kUnpack, kOpMode, kUbwcStatic, kFetchConfig, kCdpCntl, kCreqLut0, kCreqLut1, kSrc2Addr, kYStride1}) {
      const uint64_t at = kMdp + kPipes[i].base + off;
      const auto was = boot.find(at);
      if (r.dpu.rd(at) != (was == boot.end() ? 0 : was->second)) return false;
    }
    return true;
  };
  for (unsigned i = 0; i < 4; ++i) CHECK(plain(i) && r.dpu.rd(kMdp + kPipes[i].base + kSrcFormat) == 0x000236ffu);
  q = compressed();
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  q = req(nullptr);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && plain(0) && r.dpu.rd(pipe + kSrcFormat) == 0x000237ffu);
  // Scaled: the scaler's pixel extension and the decoder in one word.
  FakeSurface large(0x920000000ull, 33000000);
  q = req(&large);
  q.width = q.sourceWidth = 3200;
  q.height = q.sourceHeight = 2264;
  q.rowBytes = 12800;
  q.flagsRowBytes = 256;
  q.flagsBytes = 147456;
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  CHECK((r.dpu.rd(pipe + kOpMode) & (scale::kPixelExtension | 7)) == (scale::kPixelExtension | 1));
  q = compressed();
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && (r.dpu.rd(pipe + kOpMode) & (scale::kPixelExtension | 7)) == 1);
  // After a sleep that lost every word.
  r.dpu.regs = boot;
  r.f.invalidateCleanEpochs();
  q = compressed();
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.dpu.rd(pipe + kUnpack) == 0x03010002 && r.dpu.rd(kMdss + 0x144) == 0x103e);
  // The decoder complains: counted, cleared, the frame stays.
  r.dpu.regs[pipe + kUbwcError] = 0x21;
  r.f.watch();
  CHECK(r.f.st.decodeErrors == 1 && r.dpu.rd(pipe + kUbwcError) == ubwc::kErrorClear && r.f.state == State::ready);
  // Flags that cannot be this frame's, and a path that fetches by address.
  q = compressed();
  q.flagsRowBytes = 192;
  CHECK(r.f.request(q) == kSm8750DpuFlipStride);
  q = compressed();
  q.flagsBytes = 0x25000;
  CHECK(r.f.request(q) == kSm8750DpuFlipAlign);
  Rig split(1);
  CHECK(split.ready() && !split.f.ubwcReady);
  q = compressed();
  CHECK(split.f.request(q) == kSm8750DpuFlipFormat);
}

static void testCadence()
{
  Hist h;
  CHECK(h.pct(500) == 0 && h.n == 0);
  for (int i = 0; i < 90; ++i) h.add(8333);
  for (int i = 0; i < 9; ++i) h.add(16666);
  h.add(70000);   // overflow bucket
  CHECK(h.n == 100 && h.maxUs == 70000);
  CHECK(h.pct(500) == 8500 && h.pct(900) == 8500 && h.pct(950) == 16750 && h.pct(990) == 16750 && h.pct(1000) == 70000);
  uint64_t band[6];
  h.bands(band);
  CHECK(band[0] == 90 && band[1] == 0 && band[2] == 9 && band[3] == 0 && band[4] == 0 && band[5] == 1);
  CHECK(h.atMost(9500) == 90 && h.atMost(8250) == 0 && h.atMost(8333) == 90);
  Hist edges;
  for (uint64_t us : {0, 250, 251, 9500, 9501, 50000, 50001}) edges.add(us);
  edges.bands(band);
  CHECK(edges.atMost(250) == 2 && edges.atMost(50000) == 6 && edges.atMost(50001) == 7);
  CHECK(edges.pct(1000) == 50001 && band[0] == 4 && band[1] == 1 && band[5] == 2);
  Hist full;
  full.b[0] = UINT32_MAX;
  full.n = UINT32_MAX;
  full.add(1);
  full.add(UINT64_MAX);
  full.add(251);
  CHECK(full.atMost(250) == UINT32_MAX && full.n == uint64_t(UINT32_MAX) + 2 && full.sumUs == UINT64_MAX);
  CHECK(full.pct(1000) == UINT64_MAX);
  Hist one;
  one.add(12);
  CHECK(one.pct(500) == 250 && one.pct(999) == 250);
  // cleanBand: n bands of whole lines cover [0, bytes) exactly once, in order
  for (uint64_t bytes : {uint64_t(2400) * 13568, uint64_t(64), uint64_t(65), uint64_t(1) << 20, uint64_t(1000003)})
    for (unsigned n = 1; n <= 8; ++n) {
      uint64_t at = 0;
      bool ok = true;
      for (unsigned i = 0; i < n; ++i) {
        const Band b = cleanBand(bytes, i, n, 64);
        ok = ok && b.begin == at && b.end >= b.begin && (b.begin % 64) == 0 && (i + 1 == n || b.end % 64 == 0);
        at = b.end;
      }
      CHECK(ok && at == bytes);
    }
  CHECK(cleanBand(100, 3, 2, 64).end == 0 && cleanBand(100, 0, 0, 64).end == 0);
  const Band large = cleanBand(UINT64_MAX, UINT32_MAX - 1, UINT32_MAX, 1);
  CHECK(large.begin == UINT64_MAX - (uint64_t(UINT32_MAX) + 2) && large.end == UINT64_MAX);
  const Band partial = cleanBand(UINT64_MAX, 7, 8, 64);
  CHECK(partial.begin == (UINT64_MAX / 8 + 1) * 7 && partial.end == UINT64_MAX);
  // the flipper: two surfaces in turn, one flip per frame (8333 us), then one flip every 10 ms (each lands a frame later)
  Rig r;
  CHECK(r.ready());
  r.f.cfg.cadenceS = 1;
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
  for (int i = 0; i < 120; ++i) {
    Sm8750DpuFlipRequest q = req(i & 1 ? &b : &a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  }
  CHECK(r.f.cad.flips + r.f.cad.lines > 0);
  r.f.cadenceReport(true);
  CHECK(r.hw.said("cadence 1:") || r.hw.said("cadence 2:"));
  CHECK(r.hw.said("p50 8500 "));
  CHECK(r.hw.said(" cpu: clean p50 ") && r.hw.said("; arrive p50 "));
  // each line well under the console's 256-byte line ("Sm8750Dpu: " + the note), the run of gpu-hz120-1 lost the tail of a longer one
  for (const std::string &n : r.hw.notes)
    if (n.find("cadence ") != std::string::npos) CHECK(n.size() + 10 < 240);
  for (int i = 0; i < 60; ++i) {
    r.hw.advance(10000);
    Sm8750DpuFlipRequest q = req(i & 1 ? &b : &a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  }
  r.f.cadenceReport(true);
  CHECK(r.hw.said("p50 16750 "));
  // the same surface again is not a new frame: counted as shown again
  const uint64_t flips = r.f.cad.flips;
  Sm8750DpuFlipRequest q = req(r.f.slots.shown == 0 ? &a : &b);
  r.f.request(q);
  CHECK(r.f.cad.flips == flips);
  // off: nothing counted, no line
  Rig off;
  CHECK(off.ready());
  Sm8750DpuFlipRequest q2 = req(&a);
  off.f.request(q2);
  CHECK(off.f.cad.flips == 0 && !off.hw.said("cadence "));
}

static void testHiDPIValidation()
{
  Rig r;
  CHECK(r.ready());
  FakeSurface surface(0x8d0000000ull, 2400ull * 13568);
  auto q = req(&surface);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  const auto before = r.f.current;
  const uint64_t length = surface.length;
  q.size = 16;  // legacy/short ABI: result lies outside the caller's advertised buffer
  q.result = 0xdecaf;
  CHECK(r.f.request(q) == kSm8750DpuFlipVersionMismatch && q.result == 0xdecaf);
  q.size = offsetof(Sm8750DpuFlipRequest, result) + sizeof(q.result);
  CHECK(r.f.request(q) == kSm8750DpuFlipVersionMismatch && q.result == kSm8750DpuFlipVersionMismatch);
  q = req(&surface);
  surface.length -= 4096;  // cached backing changed, even with the legacy clean policy
  CHECK(r.f.request(q) == kSm8750DpuFlipSize && sameTarget(before, r.f.current));
  surface.length = length;
  q.offset = 4096;  // same buffer and geometry; rows no longer fit its backing
  CHECK(r.f.request(q) == kSm8750DpuFlipSize && sameTarget(before, r.f.current));
  // 150% HiDPI canvas (4522x3200, stride 18112 = 57,958,400 bytes): refused on 2-pipe, shown on Erhai 4-pipe QSEED4.
  FakeSurface hidpi150(0x960000000ull, 3200ull * 18112);
  q = req(&hidpi150, 18112);
  q.width = q.sourceWidth = 4522;
  q.height = q.sourceHeight = 3200;
  CHECK(r.f.request(q) == kSm8750DpuFlipSize);
  CHECK(r.f.toBoot(q) == kSm8750DpuFlipShown);
  r.letGo();
  CHECK(r.hw.liveCookies == 0);

  Rig r4(3);
  CHECK(r4.ready() && r4.f.scaleReady);
  q = req(&hidpi150, 18112);
  q.width = q.sourceWidth = 4522;
  q.height = q.sourceHeight = 3200;
  CHECK(r4.f.request(q) == kSm8750DpuFlipShown && r4.f.current.sourceWidth == 4522 && r4.f.current.sourceHeight == 3200);
  r4.hw.advance(9000);
  CHECK(r4.f.fsr() == 0 && r4.f.underruns() == 0);
  q = req(nullptr);
  CHECK(r4.f.toBoot(q) == kSm8750DpuFlipShown);
  r4.letGo();
  CHECK(r4.hw.liveCookies == 0);
}

static void testVblankOffDelay()
{
  // Pure VblankGate state machine.
  VblankGate g;
  CHECK(!g.wanted() && !g.enabled);
  CHECK(g.beginFlip(0) && g.enabled && g.wanted());
  CHECK(g.endFlip() && !g.enabled && !g.wanted());

  // With keep-alive frames: stays enabled after endFlip, turns off after N idle IRQs.
  CHECK(g.beginFlip(3) && g.enabled && g.idleLeft == 3);
  CHECK(!g.endFlip() && g.enabled && g.idleLeft == 3);
  CHECK(!g.onVsyncIrq() && g.enabled && g.idleLeft == 2);
  CHECK(!g.onVsyncIrq() && g.enabled && g.idleLeft == 1);
  CHECK(g.onVsyncIrq() && !g.enabled && g.idleLeft == 0);
  CHECK(!g.onVsyncIrq() && !g.enabled);

  // Activity extends idle window and re-arms if off.
  CHECK(g.activity(2) && g.enabled && g.idleLeft == 2);
  CHECK(!g.activity(1) && g.idleLeft == 2);
  CHECK(g.beginFlip(4) == false && g.enabled && g.idleLeft == 4);  // already enabled: no re-arm needed
  CHECK(!g.onVsyncIrq() && g.enabled && g.idleLeft == 4);         // flipBusy freezes idle countdown
  CHECK(!g.endFlip() && g.enabled);
  CHECK(g.disable() && !g.enabled && g.idleLeft == 0);

  // Full Flipper integration: INTF1 stays enabled across active flips and turns off after idle delay.
  Rig r;
  CHECK(r.ready());
  r.hw.onVsyncIrq = [&] { return r.f.frameStarted(); };
  r.f.vblankKeepFrames = 4;
  const uint64_t avr1 = kMdp + kIntfBase + kIntfStride + kIntfAvrControl, avr2 = avr1 + kIntfStride;
  r.f.still(true);
  CHECK(!r.dpu.regs.count(avr1));   // the engines are not ready for it
  r.f.stretches = true;
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
  Sm8750DpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(q.latchTimeAbs == r.hw.vsyncAbs && q.latchTimeAbs != 0 && q.latchSeq == r.hw.vsyncSeq);
  CHECK((r.dpu.en & kVsyncIntf1) != 0);   // kept on after flip completion

  // Second flip does not clear pending vsync IRQ while already enabled and records a strictly newer seq/time.
  const uint64_t seq1 = q.latchSeq, ts1 = q.latchTimeAbs;
  q = req(&b);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(q.latchSeq > seq1 && q.latchTimeAbs > ts1);
  CHECK((r.dpu.en & kVsyncIntf1) != 0);

  // Advance 5 frames idle: vsync IRQ turns itself off after 4 idle vsyncs.
  r.hw.advance(5 * 8333);
  CHECK((r.dpu.en & kVsyncIntf1) == 0 && !r.f.vblank.enabled);
  CHECK(r.dpu.regs[avr1] == 1 && r.dpu.regs[avr2] == 1);

  // A long frame ends where the next one starts, never before; a picture still again by then keeps it.
  r.f.still(false);
  CHECK(r.dpu.regs[avr1] == 1 && r.f.leaving);
  r.f.still(true);
  CHECK(!r.f.leaving && !r.f.frameStarted() && r.dpu.regs[avr1] == 1);
  r.f.hold();
  CHECK(!r.dpu.regs[avr1] && !r.dpu.regs[avr2] && !r.f.stretched && r.f.vblank.enabled);
  r.f.steady = true;   // the pen is in hand
  r.f.vsyncOff();
  r.hw.advance(6 * 8333);
  CHECK(!r.f.vblank.enabled && !r.dpu.regs[avr1]);
  r.f.steady = false;
  r.f.still(true);
  CHECK(r.dpu.regs[avr1] == 1 && r.dpu.regs[avr2] == 1);

  // The next flip is flushed before the still frame ends.
  r.dpu.writes.clear();
  q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && !r.dpu.regs[avr1] && !r.dpu.regs[avr2]);
  size_t flushed = 0, ended = 0;
  for (size_t i = 0; i < r.dpu.writes.size(); ++i) {
    if (r.dpu.writes[i].first == DpuModel::kFlush) flushed = i;
    if (r.dpu.writes[i].first == avr1) ended = i;
  }
  CHECK(flushed && flushed < ended);
}

// No CPU can copy a compressed frame: it is shown without a cursor the pipe does not take. A plain one is refused and copied.
static void testCompressedOddCursor()
{
  Rig r(3);
  r.hw.attachIrq();
  CHECK(r.ready() && r.f.cursorReady && r.f.ubwcReady);
  FakeSurface tiles(0x900000000ull, 33128448), rows(0x910000000ull, 2400ull * 13568);
  FakeSurface small(0x8e0000000ull, 64ull * 256), large(0x8e0100000ull, 1024ull * 4096);
  Sm8750DpuFlipRequest q = req(&tiles);
  q.flagsBytes = 0x26000;
  q.flagsRowBytes = 256;
  q.cursor = curReq(&small, 200, 300);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown >= 0);
  q.cursor = curReq(&large, 200, 300, 1024, 1024);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown < 0 && !r.f.cursorCurrent.visible());
  q.cursor = curReq(&small, 200, 300);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown >= 0);
  q = req(&rows);
  q.cursor = curReq(&large, 200, 300, 1024, 1024);
  CHECK(r.f.request(q) == kSm8750DpuFlipSize);
}

static void testCursorPlane()
{
  // 2-LM topology is not eligible for the 4-LM DMA4+DMA5 cursor plane.
  {
    Rig r2(0);
    CHECK(r2.ready() && !r2.f.cursorReady);
    FakeSurface desk(0x8d0000000ull, 2400ull * 13568);
    FakeSurface cur(0x8e0000000ull, 64ull * 256);
    Sm8750DpuFlipRequest q = req(&desk);
    q.cursor = curReq(&cur, 200, 300);
    CHECK(r2.f.request(q) == kSm8750DpuFlipOff);
  }

  // 4-LM Erhai topology: DMA4 on LM0+LM1 (left 0..1695), DMA5 on LM2+LM3 (right 1696..3391), stage 6.
  Rig r(3);
  r.hw.attachIrq();
  CHECK(r.ready() && r.f.cursorReady);
  const uint64_t ctl = kMdp + kCtlBase;
  const uint64_t dma4 = kMdp + kPipes[8].base, dma5 = kMdp + kPipes[9].base;
  auto lm6Src = [&](unsigned m) { return r.dpu.rd(kMdp + kLmBase + kLmStride * m + lmStage(cursor::kStage) + kLmFgSrcSel); };
  auto lm6Op = [&](unsigned m) { return r.dpu.rd(kMdp + kLmBase + kLmStride * m + lmStage(cursor::kStage) + kLmBlendOp); };
  auto lm6Alpha = [&](unsigned m) { return r.dpu.rd(kMdp + kLmBase + kLmStride * m + lmStage(cursor::kStage) + kLmConstAlpha); };

  FakeSurface d0(0x8d0000000ull, 2400ull * 13568), d1(0x8d4000000ull, 2400ull * 13568);
  FakeSurface c0(0x8e0000000ull, 64ull * 256), c1(0x8e0100000ull, 64ull * 256), c2(0x8e0200000ull, 64ull * 256);

  // 1. Combined desktop + left-only cursor flip (x=200, y=300): DMA4 staged on LM0+LM1, DMA5 idle.
  //    Verify exact SSPP format/unpack/opmode registers (guarding against offset shadowing) and linear QoS/CDP defaults.
  r.dpu.writes.clear();
  Sm8750DpuFlipRequest q = req(&d0);
  q.cursor = curReq(&c0, 200, 300);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(r.dpu.refusedStores == 0);
  CHECK(r.f.slots.shown == 0 && r.f.cursorSlots.shown == 0);
  CHECK(lm6Src(0) == cursor::kPanelPlane.side[0].source() && lm6Src(1) == cursor::kPanelPlane.side[0].source());
  CHECK(lm6Op(0) == cursor::kBlendOpValue && lm6Alpha(0) == cursor::kConstAlphaValue);
  CHECK(lm6Src(2) == cursor::kNoSource && lm6Src(3) == cursor::kNoSource);
  CHECK((r.dpu.rd(ctl + kCtlPipeActive) & (cursor::kPanelPlane.side[0].fetchBit() | cursor::kPanelPlane.side[1].fetchBit())) == cursor::kPanelPlane.side[0].fetchBit());
  CHECK(r.dpu.rd(dma4 + kSrc0Addr) == sm::kCursors.iova(0));
  CHECK(r.dpu.rd(dma4 + kSrcSize) == ((64u << 16) | 64u) && r.dpu.rd(dma4 + kOutXy) == ((300u << 16) | 200u));
  CHECK(r.dpu.rd(dma4 + sm8750dpu::kSrcFormat) == cursor::kFormatValue &&
        r.dpu.rd(dma4 + sm8750dpu::kUnpack) == cursor::kUnpackValue &&
        r.dpu.rd(dma4 + sm8750dpu::kOpMode) == cursor::kOpModeValue);
  CHECK(r.dpu.rd(dma4 + kFetchConfig) == 0x87u && r.dpu.rd(dma4 + kQosCtrl) == 1u);
  CHECK(r.dpu.rd(dma4 + kDangerLut) == 0x0003ffffu && r.dpu.rd(dma4 + kSafeLut) == 0x0000fe00u);
  CHECK(r.dpu.rd(dma4 + kCreqLut0) == 0x22335777u && r.dpu.rd(dma4 + kCreqLut1) == 0x00112222u);
  CHECK(r.dpu.rd(dma4 + kCdpCntl) == 0x00000009u);
  CHECK(r.dpu.rd(dma4 + kConstColor) == 0u && r.dpu.rd(dma4 + kUbwcError) == (1u << 31));
  for (auto &w : r.dpu.writes) CHECK(w.first != dma4 + kUbwcStatic && w.first != dma5 + kUbwcStatic);
  CHECK(r.f.fsr() == 0 && r.f.st.underruns == 0 && r.f.st.cursorFlips == 1 && r.f.st.cursorCleans == 1);

  // 2. Cursor-only flip across the center seam x=1696 (x=1660, w=64 -> left 36 px on DMA4, right 28 px on DMA5).
  r.dpu.writes.clear();
  q = {};
  q.size = sizeof q;
  q.version = kSm8750DpuFlipVersion;
  q.keepBase = 1;
  q.cursor = curReq(&c0, 1660, 400);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(r.f.st.cursorOnlyFlips == 1 && r.f.st.cursorFlips == 2 && r.f.st.cursorMaps == 1);
  CHECK(lm6Src(0) == cursor::kPanelPlane.side[0].source() && lm6Src(1) == cursor::kPanelPlane.side[0].source());
  CHECK(lm6Src(2) == cursor::kPanelPlane.side[1].source() && lm6Src(3) == cursor::kPanelPlane.side[1].source());
  CHECK((r.dpu.rd(ctl + kCtlPipeActive) & (cursor::kPanelPlane.side[0].fetchBit() | cursor::kPanelPlane.side[1].fetchBit())) ==
        (cursor::kPanelPlane.side[0].fetchBit() | cursor::kPanelPlane.side[1].fetchBit()));
  CHECK(r.dpu.rd(dma4 + kSrcSize) == ((64u << 16) | 36u) && r.dpu.rd(dma4 + kSrcXy) == 0u &&
        r.dpu.rd(dma4 + kOutXy) == ((400u << 16) | 1660u));
  CHECK(r.dpu.rd(dma5 + kSrcSize) == ((64u << 16) | 28u) && r.dpu.rd(dma5 + kSrcXy) == 36u &&
        r.dpu.rd(dma5 + kOutXy) == ((400u << 16) | 0u));
  // Cursor-only flip must not write VIG0..3 registers (0x04000..0x0bfff).
  for (auto &w : r.dpu.writes)
    CHECK(w.first < kMdp + kPipes[0].base || w.first >= kMdp + kPipes[3].base + 0x2000u);

  // 3. Move cursor purely to right half (x=2600 -> outX=904 on DMA5): DMA4 unstaged, DMA5 active.
  q.cursor = curReq(&c0, 2600, 1200);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(lm6Src(0) == cursor::kNoSource && lm6Src(1) == cursor::kNoSource);
  CHECK(lm6Src(2) == cursor::kPanelPlane.side[1].source() && lm6Src(3) == cursor::kPanelPlane.side[1].source());
  CHECK((r.dpu.rd(ctl + kCtlPipeActive) & (cursor::kPanelPlane.side[0].fetchBit() | cursor::kPanelPlane.side[1].fetchBit())) == cursor::kPanelPlane.side[1].fetchBit());
  CHECK(r.dpu.rd(dma5 + kSrcSize) == ((64u << 16) | 64u) && r.dpu.rd(dma5 + kOutXy) == ((1200u << 16) | 904u));

  // 4. Edge clipping (-20, -10) and off-screen hide (4000, 100).
  q.cursor = curReq(&c0, -20, -10);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(r.dpu.rd(dma4 + kSrcSize) == ((54u << 16) | 44u) && r.dpu.rd(dma4 + kSrcXy) == ((10u << 16) | 20u) &&
        r.dpu.rd(dma4 + kOutXy) == 0u);
  q.cursor = curReq(&c0, 4000, 100);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(lm6Src(0) == cursor::kNoSource && lm6Src(2) == cursor::kNoSource && r.f.cursorSlots.shown == -1);

  // 5. Cursor SMMU pool (16 slots): rotating a WindowServer-sized pool (6 cursors) causes zero TLBIALL after initial map;
  //    overflowing past 16 slots cleanly LRU-evicts slot 0 without evicting desktop slots.
  const uint64_t deskEvictionsBefore = r.f.st.evictions;
  std::vector<FakeSurface> extraCursors;
  extraCursors.reserve(sm::kCursorSlots + 1);
  for (unsigned i = 0; i < sm::kCursorSlots + 1; ++i)
    extraCursors.emplace_back(0x8e0100000ull + uint64_t(i) * 0x100000ull, 64ull * 256);
  auto countTlbiAll = [&] {
    unsigned n = 0;
    for (auto &w : r.smmu.writes)
      if (w.first == r.smmu.cb() + sm::kTlbiAll) ++n;
    return n;
  };
  q = req(&d1);
  q.cursor = curReq(&c1, 100, 100);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown == 1);
  q = {};
  q.size = sizeof q;
  q.version = kSm8750DpuFlipVersion;
  q.keepBase = 1;
  q.cursor = curReq(&c2, 120, 120);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown == 2 && r.f.st.cursorMaps == 3);
  for (unsigned i = 0; i < 3; ++i) {
    q.cursor = curReq(&extraCursors[i], 130 + int32_t(i) * 4, 120);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown == int(3 + i));
  }
  const unsigned tlbiAfterWarmup = countTlbiAll();
  const uint64_t mapsAfterWarmup = r.f.st.cursorMaps;
  FakeSurface *ring[6] = {&c0, &c1, &c2, &extraCursors[0], &extraCursors[1], &extraCursors[2]};
  for (unsigned round = 0; round < 12; ++round) {
    q.cursor = curReq(ring[round % 6], 140, 140);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  }
  CHECK(countTlbiAll() == tlbiAfterWarmup && r.f.st.cursorMaps == mapsAfterWarmup);
  for (unsigned i = 3; i < sm::kCursorSlots - 3; ++i) {
    q.cursor = curReq(&extraCursors[i], 150, 150);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown == int(3 + i));
  }
  const unsigned tlbiBeforeEvict = countTlbiAll();
  q.cursor = curReq(&extraCursors[sm::kCursorSlots - 3], 160, 160);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown == 0 &&
        r.f.st.cursorMaps == sm::kCursorSlots + 1 && countTlbiAll() == tlbiBeforeEvict + 2);
  CHECK(r.f.st.evictions == deskEvictionsBefore && r.f.slots.find(&d0, &d0.length) == 0 && r.f.slots.find(&d1, &d1.length) == 1);

  // 6. Panel wake invalidation followed by explicit hide cleanly re-unstages both cursor halves.
  r.f.invalidateCleanEpochs();
  CHECK(!r.f.cursorProgrammedValid);
  q = req(&d1);
  q.cursor = curReq(nullptr, 0, 0);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.cursorProgrammedValid);
  CHECK(lm6Src(0) == cursor::kNoSource && lm6Src(2) == cursor::kNoSource);

  // 7. toBoot() atomically hides active cursor and restores splash; every window let go frees its cookie.
  q = req(&d0);
  q.cursor = curReq(&c2, 1660, 200);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown >= 0);
  q = req(nullptr);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(r.f.slots.shown == -1 && r.f.cursorSlots.shown == -1);
  CHECK(lm6Src(0) == cursor::kNoSource && lm6Src(2) == cursor::kNoSource);
  CHECK((r.dpu.rd(ctl + kCtlPipeActive) & (cursor::kPanelPlane.side[0].fetchBit() | cursor::kPanelPlane.side[1].fetchBit())) == 0);
  r.letGo();
  CHECK(r.dpu.refusedStores == 0);
  CHECK(r.hw.liveCookies == 0 && c0.refs == 0 && c1.refs == 0 && c2.refs == 0);
  for (auto &ec : extraCursors) CHECK(ec.refs == 0);
}

// A cursor-only request is one commit like any other: it programs the pipe, flushes and latches in the next frame (the display
// driver merges the swaps that arrive meanwhile into the following commit).
static void testCursorOnlyMoves()
{
  auto curOnly = [](FakeSurface *s, int32_t x, int32_t y) {
    Sm8750DpuFlipRequest q{};
    q.size = sizeof q;
    q.version = kSm8750DpuFlipVersion;
    q.keepBase = 1;
    q.cursor = curReq(s, x, y);
    return q;
  };

  Rig r(3);
  r.hw.attachIrq();
  CHECK(r.ready() && r.f.cursorReady);
  FakeSurface d0(0x8d0000000ull, 2400ull * 13568), d1(0x8d4000000ull, 2400ull * 13568);
  FakeSurface c0(0x8e0000000ull, 64ull * 256);

  Sm8750DpuFlipRequest q = req(&d0);
  q.cursor = curReq(&c0, 200, 300);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.st.cursorFlips == 1);

  for (int32_t x : {260, 1660, 2300}) {   // in DMA4, across the seam, in DMA5
    const uint32_t frames = r.dpu.frameCount;
    q = curOnly(&c0, x, 340);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && q.latchTimeAbs != 0);
    CHECK(r.dpu.frameCount == frames + 1 && r.f.cursorSlots.pending == -1);
    CHECK(r.f.cursorCurrent.sameGeometry(r.f.cursorProgrammed));
  }
  CHECK(r.f.st.cursorOnlyFlips == 3 && r.f.st.lateLatches == 0);

  const uint32_t frames = r.dpu.frameCount;
  q = req(&d1);   // a new frame and the cursor in one commit
  q.cursor = curReq(&c0, 2200, 360);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.dpu.frameCount == frames + 1);
  CHECK(r.f.cursorCurrent.sameGeometry(r.f.cursorProgrammed) && r.f.st.cursorOnlyFlips == 3);

  q = req(nullptr);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.slots.shown == -1 && r.f.cursorSlots.shown == -1);
  r.letGo();
  CHECK(r.dpu.refusedStores == 0);
  CHECK(r.hw.liveCookies == 0 && d0.refs == 0 && d1.refs == 0 && c0.refs == 0);
}

int main(int argc, char **argv)
{
  if (argc > 1) {   // dpu_flip_host N: step N against the model, its log lines as the kernel prints them (docs/drivers/dpu.md §8)
    Rig r;
    r.hw.verbose = true;
    r.hw.attachIrq();
    r.f.cfg.level = unsigned(argv[1][0] - '0');
    r.f.cfg.holdMs = 2000;
    r.f.cfg.minuteMs = 60000;
    r.f.ladder(r.s, r.m, false);
    if (r.f.cfg.level == 4) {
      FakeSurface a(0x8d0000000ull, 2400ull * 13568);
      Sm8750DpuFlipRequest q = req(&a);
      r.f.request(q);
      r.hw.advance(61000000);
      q = req(nullptr);
      r.f.request(q);
      q = req(&a, 13568, 0x52476841);
      r.f.request(q);
    }
    return 0;
  }
  testTables();
  testSlotClockWrap();
  testPlan();
  testEnable();
  testBankOn();
  testLadder();
  testService();
  testClean();
  testConditionalClean();
  testVariants();
  testSafety();
  testIrq();
  testSharedPrepare();
  testCheckSurface();
  testHiDPIValidation();
  testCompressed();
  testCompressedOddCursor();
  testCadence();
  testVblankOffDelay();
  testCursorPlane();
  testCursorOnlyMoves();
  if (failures) {
    std::printf("%d failures\n", failures);
    return 1;
  }
  std::printf("Sm8750Dpu B1b host tests: all passed\n");
  return 0;
}
