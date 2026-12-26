// SPDX-License-Identifier: BSD-2-Clause-Patent
// The panel's refresh rate: DpuTiming.h's change from mode to mode against a model of what the hosts and the timing engines take when.
// The slices change none: their store guard refuses the timing words, and the old switch arguments start no slice.
#include "DpuSliceArgs.h"
#include "DpuSlices.h"
#include "DpuTiming.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <utility>
#include <vector>

using namespace sm8750dpu;
using namespace sm8750dpu::slices;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

constexpr double kPixelNs = 6e9 / 1362553947.0;   // the link's one clock, the stock device tree's
constexpr unsigned kCtl = 2;

// What a lit panel scans out of what was written: a timing word counts from the end of the frame, a host's once its double buffer is
// flushed, an engine's with the CTL's flush, which stays pending until the next frame's fetch starts.
struct Lit {
  std::map<uint64_t, uint32_t> regs, live;
  static constexpr double never = 1e300;
  double ns = 0, frame = 0, clears = never;
  uint32_t frames = 7, flush = 0;
  unsigned mixed = 0;       // frames whose words are not one mode's, and flushes on top of a pending one
  unsigned stores = 0;
  bool deaf = false, granted = true, lateOnce = false;
  bool deschedule = false, missed = false, stalled = false, early = false;
  unsigned waits = 0, frameAtClear = 0;
  double flushTime = 0, clearTime = 0;
  std::vector<std::pair<uint32_t, unsigned>> votes;   // and the stores before each

  static void words(std::map<uint64_t, uint32_t> &r, const Mode &m)
  {
    cold::Image im;
    CHECK(cold::image(m, &im));
    for (unsigned l = 0; l < 2; ++l) {
      const uint32_t dsi[][2] = {{kDsiActiveH, im.dsi.activeH}, {kDsiActiveV, im.dsi.activeV}, {kDsiTotal, im.dsi.total},
                                 {kDsiActiveHsync, im.dsi.activeHsync}, {kDsiVsyncVpos, im.dsi.vsyncVpos}};
      for (auto &w : dsi) r[dsiReg(l, w[0])] = w[1];
      const uint32_t intf[][2] = {{kIntfHsyncCtl, im.intf.hsyncCtl}, {kIntfVsyncPeriod, im.intf.vsyncPeriod}, {kIntfVsyncWidth, im.intf.vsyncWidth},
                                  {kIntfDispVStart, im.intf.dispVStart}, {kIntfDispVEnd, im.intf.dispVEnd}, {kIntfDispHctl, im.intf.dispHctl},
                                  {kIntfDataHctl, im.intf.dataHctl}};
      for (auto &w : intf) r[intfReg(l + 1, w[0])] = w[1];
    }
  }
  explicit Lit(double phase)
  {
    words(live, kModes[0]);
    for (unsigned i = 1; i <= 2; ++i) {   // the boot loader's, from the survey of this tablet
      live[intfReg(i, kIntfConfig2)] = 0x1111;
      live[intfReg(i, kIntfProgFetch)] = 0x1c9b09;
    }
    regs = live;
    pass(phase * period());
  }
  double period() { return live[intfReg(1, kIntfVsyncPeriod)] * kPixelNs; }
  uint32_t line() { return uint32_t((ns - frame) / kPixelNs / (live[intfReg(1, kIntfHsyncCtl)] >> 16)); }
  bool scans(const Mode &m)
  {
    auto want = live;
    words(want, m);
    return want == live;
  }
  void end()
  {
    frame += period();
    ++frames;
    for (unsigned l = 0; l < 2; ++l)
      if (regs[dsiReg(l, kDsiTimingDb)] && regs[dsiReg(l, kDsiTimingFlush)])
        for (auto &w : live)
          if (w.first >= kDsi[l] && w.first < kDsi[l] + kDsiBytes) w.second = regs[w.first];
    if ((flush & kFlushIntf) && !deaf) {
      for (unsigned i = 1; i <= 2; ++i)
        if (regs[ctlReg(kCtl, kCtlIntfFlush)] >> i & 1)
          for (auto &w : regs)
            if (w.first >= intfReg(i, 0) && w.first < intfReg(i, kIntfStride)) live[w.first] = w.second;
      clears = frame + live[intfReg(1, kIntfProgFetch)] * kPixelNs;
    }
    flush &= kFlushIntf;
    bool one = false;
    for (const Mode &m : kModes) one |= scans(m);
    mixed += !one;
  }
  void pass(double by)
  {
    if (stalled && flushTime) { ns += by; return; }
    for (ns += by;;)
      if (clears < frame + period() && clears <= ns) {
        flush = 0;
        clears = never;
      } else if (frame + period() <= ns) {
        end();
      } else {
        return;
      }
  }

  uint32_t rd(uint64_t pa)
  {
    pass(200);
    if (pa == intfReg(1, kIntfLineCount)) return line();
    if (pa == intfReg(1, kIntfFrameCount) || pa == intfReg(2, kIntfFrameCount)) return frames;
    if (pa == ctlReg(kCtl, kCtlFlush)) return flush;
    return regs[pa];
  }
  void wr(uint64_t pa, uint32_t v)
  {
    pass(200);
    ++stores;
    if (pa == dsiReg(0, kDsiTimingDb) && !v) {
      frameAtClear = frames;
      clearTime = ns;
    }
    if (pa == ctlReg(kCtl, kCtlFlush)) {
      flushTime = ns;
      mixed += flush != 0;
      flush |= v;
      return;
    }
    regs[pa] = v;
    for (unsigned l = 0; l < 2; ++l)   // no double buffer: at once
      if (pa >= kDsi[l] && pa < kDsi[l] + kDsiBytes && live.count(pa) && !regs[dsiReg(l, kDsiTimingDb)]) {
        live[pa] = v;
        ++mixed;
      }
  }
  void delayUs(uint32_t us) { pass(us * 1e3); }
  void sleepMs(uint32_t ms) { pass(ms * 1e6); }
  uint64_t nowUs() { return uint64_t(ns / 1e3); }
  uintptr_t irqOff()
  {
    if (lateOnce) pass(frame + period() - ns - 2000);   // another thread had the CPU until 2 us before the frame's end
    lateOnce = false;
    return 0;
  }
  void irqRestore(uintptr_t)
  {
    if (deschedule && flushTime) {
      deschedule = false;
      pass(frame + period() - ns + 1000);
    }
  }
  void waitVsync(uint32_t us)
  {
    ++waits;
    CHECK(us && us <= kVsyncSliceUs);
    const double timeout = us * 1e3, edge = frame + period() - ns;
    if (early && waits == 1) pass(1000);
    else pass(stalled || missed || timeout < edge ? timeout : edge);
  }
  bool bandwidth(uint32_t kbps)
  {
    votes.push_back({kbps, stores});
    return granted;
  }
};

static void testModes()
{
  constexpr unsigned n = sizeof kModes / sizeof kModes[0];
  for (unsigned phase = 0; phase < 16; ++phase)
    for (unsigned a = 0; a < n; ++a)
      for (unsigned b = 0; b < n; ++b) {
        if (a == b) continue;
        Lit p(phase / 16.0);
        if (a) CHECK(!timing::change(p, kCtl, kModes[0], kModes[a]));
        p.votes.clear();
        p.stores = 0;
        p.lateOnce = phase & 1;
        p.flush |= p.flush ? 0 : 1u << 13;   // the pointer's
        CHECK(!timing::change(p, kCtl, kModes[a], kModes[b]));
        CHECK(!p.mixed && p.scans(kModes[b]) && !p.flush);
        CHECK(!p.regs[dsiReg(0, kDsiTimingDb)] && !p.regs[dsiReg(1, kDsiTimingDb)]);
        CHECK(kModes[b].hz != 120 || p.live[intfReg(2, kIntfProgFetch)] == 0x1c9b09);
        // The DRAM serves the faster mode before the first store of it and until the last of the change to a slower one.
        const bool faster = kModes[b].hz > kModes[a].hz;
        CHECK(p.votes.size() == 1 && p.votes[0].first == scanoutKbps(kModes[b]) && p.votes[0].second == (faster ? 0 : p.stores));
      }

  // Restoration can yield past the first edge. The DB must clear in that frame, after the DSI delay.
  for (unsigned scenario = 0; scenario < 4; ++scenario) {
    Lit p(0.25);
    p.deschedule = scenario == 0;
    p.early = scenario == 1;
    p.missed = scenario == 2;
    const unsigned before = p.frames;
    const double edge = p.frame + p.period();
    CHECK(!timing::change(p, kCtl, kModes[0], kModes[1]));
    CHECK(p.frameAtClear == before + 1 && p.clearTime >= edge + 2e6);
    CHECK(p.waits == (scenario == 0 ? 0u : p.early ? 2u : 1u));
    CHECK(!p.flush && p.scans(kModes[1]) && !p.mixed);
  }
  Lit stopped(0.25);
  stopped.stalled = true;
  CHECK(timing::change(stopped, kCtl, kModes[0], kModes[1]));
  CHECK(stopped.waits == (timing::kLatchUs + kVsyncSliceUs - 1) / kVsyncSliceUs);
  CHECK(!stopped.regs[dsiReg(0, kDsiTimingDb)] && !stopped.regs[dsiReg(1, kDsiTimingDb)]);

  Lit refused(0);
  refused.granted = false;
  CHECK(timing::change(refused, kCtl, kModes[0], kModes[1]) && !refused.stores);
  Lit deaf(0);
  deaf.deaf = true;
  CHECK(timing::change(deaf, kCtl, kModes[0], kModes[1]) && !deaf.regs[dsiReg(0, kDsiTimingDb)]);
}

static void testStill()
{
  for (const Mode &m : kModes) {
    Lit p(0.3);
    if (&m != kModes) CHECK(!timing::change(p, kCtl, kModes[0], m));
    p.live[intfReg(1, kIntfAvrVtotal)] = p.live[intfReg(2, kIntfAvrVtotal)] = 0;
    CHECK(timing::prepareStill(p, kCtl, m) && !p.flush);
    for (unsigned i = 1; i <= 2; ++i) CHECK(p.live[intfReg(i, kIntfAvrVtotal)] * kPixelNs * timing::kStillHz > 0.99e9 &&
                                            p.live[intfReg(i, kIntfAvrVtotal)] * kPixelNs * timing::kStillHz < 1.01e9);
    CHECK((p.regs[dsiReg(0, kDsiVidCfg0)] & p.regs[dsiReg(1, kDsiVidCfg0)]) == kDsiVidAvr);
  }
  Lit deaf(0);
  deaf.deaf = true;
  CHECK(!timing::prepareStill(deaf, kCtl, kModes[0]));
}

static void testGuard()
{
  // The INTF timing words a porch switch wrote: refused on both INTFs, with or without the panel slice's CTL.
  CHECK(!storeAllowed(intfReg(1, kIntfVsyncPeriod), 0x1000) && !storeAllowed(intfReg(1, kIntfVsyncPeriod), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(1, kIntfHsyncCtl), 0x1000) && !storeAllowed(intfReg(1, kIntfHsyncCtl), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(1, kIntfVsyncWidth), 0x1000) && !storeAllowed(intfReg(1, kIntfVsyncWidth), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(1, kIntfDispVStart), 0x1000) && !storeAllowed(intfReg(1, kIntfDispVStart), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(1, kIntfDispVEnd), 0x1000) && !storeAllowed(intfReg(1, kIntfDispVEnd), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(1, kIntfDispHctl), 0x1000) && !storeAllowed(intfReg(1, kIntfDispHctl), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(2, kIntfVsyncPeriod), 0x1000) && !storeAllowed(intfReg(2, kIntfVsyncPeriod), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(2, kIntfHsyncCtl), 0x1000) && !storeAllowed(intfReg(2, kIntfHsyncCtl), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(2, kIntfVsyncWidth), 0x1000) && !storeAllowed(intfReg(2, kIntfVsyncWidth), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(2, kIntfDispVStart), 0x1000) && !storeAllowed(intfReg(2, kIntfDispVStart), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(2, kIntfDispVEnd), 0x1000) && !storeAllowed(intfReg(2, kIntfDispVEnd), 0x1000, 0));
  CHECK(!storeAllowed(intfReg(2, kIntfDispHctl), 0x1000) && !storeAllowed(intfReg(2, kIntfDispHctl), 0x1000, 0));
  // The DSI video timing words: TOTAL and the first two shadow words refused; ACTIVE_H/V were never writable.
  CHECK(!storeAllowed(dsiReg(0, kDsiTotal), 1) && !storeAllowed(dsiReg(0, kDsiTotal), 1, 0));
  CHECK(!storeAllowed(dsiReg(0, kDsiShadow[0]), 1) && !storeAllowed(dsiReg(0, kDsiShadow[0]), 1, 0));
  CHECK(!storeAllowed(dsiReg(0, kDsiShadow[1]), 1) && !storeAllowed(dsiReg(0, kDsiShadow[1]), 1, 0));
  CHECK(!storeAllowed(dsiReg(0, kDsiActiveH), 1) && !storeAllowed(dsiReg(0, kDsiActiveH), 1, 0));
  CHECK(!storeAllowed(dsiReg(0, kDsiActiveV), 1) && !storeAllowed(dsiReg(0, kDsiActiveV), 1, 0));
  CHECK(!storeAllowed(dsiReg(1, kDsiTotal), 1) && !storeAllowed(dsiReg(1, kDsiTotal), 1, 0));
  CHECK(!storeAllowed(dsiReg(1, kDsiShadow[0]), 1) && !storeAllowed(dsiReg(1, kDsiShadow[0]), 1, 0));
  CHECK(!storeAllowed(dsiReg(1, kDsiShadow[1]), 1) && !storeAllowed(dsiReg(1, kDsiShadow[1]), 1, 0));
  CHECK(!storeAllowed(dsiReg(1, kDsiActiveH), 1) && !storeAllowed(dsiReg(1, kDsiActiveH), 1, 0));
  CHECK(!storeAllowed(dsiReg(1, kDsiActiveV), 1) && !storeAllowed(dsiReg(1, kDsiActiveV), 1, 0));
  // What the panel and colour slices still write.
  CHECK(storeAllowed(intfReg(1, kIntfEn), 1) && storeAllowed(intfReg(1, kIntfEn), 0) && !storeAllowed(intfReg(1, kIntfEn), 2));
  CHECK(storeAllowed(intfReg(1, kIntfConfig), 0x80800000) && storeAllowed(intfReg(1, kIntfProgFetch), 1));
  CHECK(storeAllowed(intfReg(1, kIntfCountEn), kCountersOn) && !storeAllowed(intfReg(1, kIntfCountEn), 0));
  CHECK(storeAllowed(intfReg(2, kIntfEn), 1) && storeAllowed(intfReg(2, kIntfEn), 0) && !storeAllowed(intfReg(2, kIntfEn), 2));
  CHECK(storeAllowed(intfReg(2, kIntfConfig), 0x80800000) && storeAllowed(intfReg(2, kIntfProgFetch), 1));
  CHECK(storeAllowed(intfReg(2, kIntfCountEn), kCountersOn) && !storeAllowed(intfReg(2, kIntfCountEn), 0));
  CHECK(storeAllowed(dsiReg(0, kDsiCtrl), 1));
  CHECK(storeAllowed(dsiReg(0, kDsiCmdDmaCtrl), 1));
  CHECK(storeAllowed(dsiReg(0, kDsiDmaLength), 1));
  CHECK(storeAllowed(dsiReg(0, kDsiTrigDma), 1));
  CHECK(storeAllowed(dsiReg(0, kDsiIntrCtrl), 1));
  CHECK(storeAllowed(dsiReg(0, kDsiTpgCtrl), 1));
  CHECK(storeAllowed(dsiReg(0, kDsiTpgFifo), 1));
  CHECK(storeAllowed(dsiReg(0, kDsiDmaCtrl1), 1));
  CHECK(storeAllowed(dsiReg(0, kDsiShadow[2]), 1));
  CHECK(storeAllowed(dsiReg(0, kDsiSwReset), 1, 0) && !storeAllowed(dsiReg(0, kDsiSwReset), 1));   // the panel CTL's only
  CHECK(storeAllowed(dsiReg(0, kDsiClkCtrl), 1, 0) && !storeAllowed(dsiReg(0, kDsiClkCtrl), 1));
  CHECK(storeAllowed(dsiReg(1, kDsiCtrl), 1));
  CHECK(storeAllowed(dsiReg(1, kDsiCmdDmaCtrl), 1));
  CHECK(storeAllowed(dsiReg(1, kDsiDmaLength), 1));
  CHECK(storeAllowed(dsiReg(1, kDsiTrigDma), 1));
  CHECK(storeAllowed(dsiReg(1, kDsiIntrCtrl), 1));
  CHECK(storeAllowed(dsiReg(1, kDsiTpgCtrl), 1));
  CHECK(storeAllowed(dsiReg(1, kDsiTpgFifo), 1));
  CHECK(storeAllowed(dsiReg(1, kDsiDmaCtrl1), 1));
  CHECK(storeAllowed(dsiReg(1, kDsiShadow[2]), 1));
  CHECK(storeAllowed(dsiReg(1, kDsiSwReset), 1, 0) && !storeAllowed(dsiReg(1, kDsiSwReset), 1));   // the panel CTL's only
  CHECK(storeAllowed(dsiReg(1, kDsiClkCtrl), 1, 0) && !storeAllowed(dsiReg(1, kDsiClkCtrl), 1));
  CHECK(storeAllowed(ctlReg(0, kCtlFlush), 1) && storeAllowed(ctlReg(0, kCtlIntfFlush), 1));
  CHECK(storeAllowed(ctlReg(0, kCtlDspp0Flush), 1) && !storeAllowed(ctlReg(0, kCtlTop), 1));
  CHECK(storeAllowed(ctlReg(1, kCtlFlush), 1) && storeAllowed(ctlReg(1, kCtlIntfFlush), 1));
  CHECK(storeAllowed(ctlReg(1, kCtlDspp0Flush), 1) && !storeAllowed(ctlReg(1, kCtlTop), 1));
  CHECK(storeAllowed(ctlReg(2, kCtlFlush), 1) && storeAllowed(ctlReg(2, kCtlIntfFlush), 1));
  CHECK(storeAllowed(ctlReg(2, kCtlDspp0Flush), 1) && !storeAllowed(ctlReg(2, kCtlTop), 1));
  CHECK(storeAllowed(ctlReg(3, kCtlFlush), 1) && storeAllowed(ctlReg(3, kCtlIntfFlush), 1));
  CHECK(storeAllowed(ctlReg(3, kCtlDspp0Flush), 1) && !storeAllowed(ctlReg(3, kCtlTop), 1));
  CHECK(storeAllowed(ctlReg(4, kCtlFlush), 1) && storeAllowed(ctlReg(4, kCtlIntfFlush), 1));
  CHECK(storeAllowed(ctlReg(4, kCtlDspp0Flush), 1) && !storeAllowed(ctlReg(4, kCtlTop), 1));
  CHECK(storeAllowed(ctlReg(5, kCtlFlush), 1) && storeAllowed(ctlReg(5, kCtlIntfFlush), 1));
  CHECK(storeAllowed(ctlReg(5, kCtlDspp0Flush), 1) && !storeAllowed(ctlReg(5, kCtlTop), 1));
  CHECK(storeAllowed(ctlReg(0, kCtlStart), 1, 0) && !storeAllowed(ctlReg(0, kCtlStart), 1));
  CHECK(storeAllowed(pccReg(0, 0), 1) && storeAllowed(pccReg(0, 0x10), 1) && storeAllowed(pccReg(0, 0x30), 1));
  CHECK(!storeAllowed(pccReg(0, 0x4), 1) && !storeAllowed(pccReg(0, 0x34), 1));
  CHECK(storeAllowed(pccReg(1, 0), 1) && storeAllowed(pccReg(1, 0x10), 1) && storeAllowed(pccReg(1, 0x30), 1));
  CHECK(!storeAllowed(pccReg(1, 0x4), 1) && !storeAllowed(pccReg(1, 0x34), 1));
  CHECK(storeAllowed(pccReg(2, 0), 1) && storeAllowed(pccReg(2, 0x10), 1) && storeAllowed(pccReg(2, 0x30), 1));
  CHECK(!storeAllowed(pccReg(2, 0x4), 1) && !storeAllowed(pccReg(2, 0x34), 1));
  CHECK(storeAllowed(pccReg(3, 0), 1) && storeAllowed(pccReg(3, 0x10), 1) && storeAllowed(pccReg(3, 0x30), 1));
  CHECK(!storeAllowed(pccReg(3, 0x4), 1) && !storeAllowed(pccReg(3, 0x34), 1));
  CHECK(storeAllowed(kMdp + kTopIntrClear, kUnderrunBits) && !storeAllowed(kMdp + kTopIntrClear, 1u << 27));
  CHECK(!storeAllowed(intfReg(1, kIntfEn) + 2, 1));   // unaligned
}

static void testArgs()
{
  const auto args = [](std::initializer_list<std::pair<const char *, const char *>> set) {
    return readStartupArgs(
        [&](const char *name, void *out, int) {
          for (auto &kv : set)
            if (!std::strcmp(kv.first, name)) {
              *static_cast<uint32_t *>(out) = uint32_t(std::atoi(kv.second));
              return true;
            }
          return false;
        },
        [&](const char *name, char *out, int size) {
          for (auto &kv : set)
            if (!std::strcmp(kv.first, name)) {
              std::snprintf(out, size_t(size), "%s", kv.second);
              return true;
            }
          return false;
        });
  };
  CHECK(!args({{"sm8750-dpu", "2"}, {"sm8750-dpu-refresh", "auto"}, {"sm8750-dpu-modes", "144"}}).wanted());
  CHECK(args({{"sm8750-dpu", "2"}, {"sm8750-dpu-pcc", "1"}}).wanted());
  CHECK(args({{"sm8750-dpu", "2"}, {"sm8750-dpu-modes", "144"}}).ahbVote == 0);   // no slice that writes: no vote
}

int main()
{
  testModes();
  testStill();
  testGuard();
  testArgs();
  std::printf(failures ? "Sm8750Dpu refresh host tests: %d failures\n" : "Sm8750Dpu refresh host tests: all passed\n", failures);
  return failures ? 1 : 0;
}
