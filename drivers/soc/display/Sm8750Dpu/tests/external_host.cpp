// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the external output (DpuOutput.h, and DpuFlip.h on it) beside a panel that goes on, on one model of the DPU:
//   - CTL1, its mixers, MERGE_3D, INTF0 and the DMA pipes have shadow and latched registers; a block latches at a frame's start when its
//     flush bit is set; the timing engine starts and stops at a frame's end; CTL_SW_RESET takes a while;
//   - each frame is put together from the latched registers alone: which mixer has a column, which pipe is staged there, where that pipe
//     fetches it, through the SMMU. A hole, an idle pipe, sizes that do not add up and a fault are recorded;
//   - the surfaces are not contiguous: a pixel from the wrong place has another physical address.
#include "flip_rig.h"

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

struct Display : DpuModel {
  std::map<uint64_t, uint32_t> latched;
  uint32_t flush1 = 0, frames1 = 0;
  unsigned resetReads = 0;
  bool running = false, stuck = false, ignoreFlush = false, underrun1 = false;
  std::set<std::string> problems;
  std::map<std::pair<uint32_t, uint32_t>, uint64_t> shown, pointer;   // the base's and the cursor's pixels: physical addresses, 0 black
  static constexpr uint64_t kC = kMdp + kCtlBase + kCtlStride, kI = kMdp + kIntfBase;

  uint32_t rd(uint64_t pa) override
  {
    if (pa == kC + kCtlFlush) return flush1;
    if (pa == kC + kCtlSwReset) return resetReads ? (--resetReads, 1u) : 0u;
    if (pa == kI + kIntfStatus) return running;
    if (pa == kI + kIntfFrameCount) return frames1;
    return DpuModel::rd(pa);
  }
  void wr(uint64_t pa, uint32_t v) override
  {
    if (pa == kC + kCtlFlush) flush1 |= v;
    else if (pa == kC + kCtlSwReset) {
      resetReads = 2;
      flush1 = 0;
    } else if (pa == kC + kCtlStart) {
      if (!running) latch();
    } else {
      DpuModel::wr(pa, v);
    }
  }
  uint32_t now(uint64_t pa) const
  {
    auto it = latched.find(pa);
    return it == latched.end() ? 0 : it->second;
  }
  void take(uint64_t from, uint64_t bytes)
  {
    for (auto it = regs.lower_bound(from); it != regs.end() && it->first < from + bytes; ++it) latched[it->first] = it->second;
  }
  void latch()
  {
    for (const Pipe &p : kPipes)
      if (flush1 >> p.flushBit & 1u) take(kMdp + p.base, p.vig ? 0x1000 : 0x344);
    for (unsigned m = 0; m < kLmCount; ++m)
      if (flush1 >> kLmFlushBit[m] & 1u) take(kMdp + kLmBase + kLmStride * m, 0x400);
    if (flush1 >> 17 & 1u) take(kC, 0x200);
    if (flush1 >> 23 & 1u)
      for (unsigned i = 0; i < 4; ++i)
        if (regs[kC + kCtlMerge3dFlush] >> i & 1u) take(kMdp + kMerge3dBase[i], 0x10);
    if (flush1 >> 31 & 1u && regs[kC + kCtlIntfFlush] & 1u) take(kI, 0x300);
    flush1 = 0;
  }
  void wrong(const char *what) { problems.insert(what); }
  uint64_t fetchAt(uint32_t iova)
  {
    uint64_t pa = 0;
    if (smmu->translate(iova, &pa)) return pa;
    wrong("a fetch faulted");
    status |= 1u << 24;
    return UINT64_MAX;
  }
  // The pixel a pipe has at column x (of the mixers it is staged in) and row y; false outside of it.
  bool pixel(unsigned id, uint32_t x, uint32_t y, uint64_t *pa)
  {
    const Pipe &p = kPipes[id >= 0x40 ? id - 0x40 : 4 + id];
    const uint64_t b = kMdp + p.base;
    const uint32_t size = now(b + kOutSize), at = now(b + kOutXy), source = now(b + kSrcXy);
    if (x - (at & 0xffffu) >= (size & 0xffffu) || y - (at >> 16) >= size >> 16) return false;
    if (!(now(kC + kCtlPipeActive) >> p.activeBit & now(kC + kCtlFetchActive) >> p.activeBit & 1u)) wrong("an idle pipe is staged");
    if (!p.vig && (now(b + kSrcSize) != size || now(b + cursor::kPixExt[0] + 8) != size)) wrong("a DMA pipe scales");
    *pa = 0;
    if (now(b + sm8750dpu::kSrcFormat) & output::kSolidFill) return true;
    const auto sample = [&](uint32_t pos, uint32_t step) { return p.vig ? uint32_t(uint64_t(pos) * step >> 21) : pos; };
    const uint32_t sx = sample(x - (at & 0xffffu), now(b + 0xa10)) + (source & 0xffffu);
    const uint32_t sy = sample(y - (at >> 16), now(b + 0xa14)) + (source >> 16), start = now(b + kSrc0Addr);
    if (p.vig && (!(now(b + 0xa04) & 1) || !now(b + 0xa10) || !now(b + 0xa14))) wrong("inactive scaler");
    if ((now(b + sm8750dpu::kSrcFormat) & ubwc::kFormatFrameMask) == ubwc::kFormatFrameUbwc) {
      for (const ubwc::Word &w : ubwc::kPipeWords)
        if (now(b + w.offset) != w.value || !(now(b + sm8750dpu::kOpMode) & ubwc::kOpModeDecompress)) wrong("compressed rows on a pipe set for plain ones");
      fetchAt(now(b + kSrc2Addr) + sy / 4 * now(b + kYStride1) + sx / 16);
      *pa = fetchAt(start + sy / 4 * 4 * (now(b + kYStride0) & 0xffffu) + sx / 16 * 256);
    } else {
      *pa = fetchAt(start + sy * (now(b + kYStride0) & 0xffffu) + sx * 4);
    }
    return true;
  }
  void scan()
  {
    const uint32_t across = now(kI + kIntfActHctl), htotal = now(kI + kIntfHsyncCtl) >> 16;
    const uint32_t width = (across >> 16) - (across & 0xffffu) + 1,
                   height = (now(kI + kIntfActVEnd) - now(kI + kIntfActVStart) + 1) / htotal;
    if (now(kC + kCtlIntfActive) != 1 || now(kC + kCtlTop) != 0xf0000000u) wrong("CTL1 does not drive INTF0 in video mode");
    std::vector<unsigned> mixers;
    for (unsigned m = 0; m < kLmCount; ++m)
      if (now(kC + kCtlLayerActive) >> m & 1u) mixers.push_back(m);
    if (mixers.empty() || mixers.size() > 2 || (now(kI + kIntfMux) & 0xfu) != mixers[0]) return wrong("INTF0 has no mixer");
    const unsigned pair = mixers[0] / 2;
    const bool two = mixers.size() == 2;
    if (two && mixers[1] != mixers[0] + 1) wrong("the mixers are no pair");
    if (now(kMdp + kMerge3dBase[pair] + kMerge3dMode) != (two ? 3u : 0u) || now(kC + kCtlMerge3dActive) != (two ? 1u << pair : 0u))
      wrong("MERGE_3D does not fit the mixers");
    const uint32_t part = width / unsigned(mixers.size());
    shown.clear();
    pointer.clear();
    for (unsigned i = 0; i < mixers.size(); ++i) {
      const uint64_t lm = kMdp + kLmBase + kLmStride * mixers[i];
      if (now(lm + kLmOutSize) != (height << 16 | part) || now(lm + kLmOpMode) != (i ? 1u << 31 : 0u)) wrong("a mixer's part of the picture");
      std::set<uint32_t> xs{i * part, i * part + part - 1, i * part + part / 2}, ys{0, height - 1, height / 2};
      const uint64_t arrow = kMdp + kPipes[output::kCursorPipe].base;
      if (now(arrow + kOutSize))
        for (uint32_t edge : {0u, (now(arrow + kOutSize) & 0xffffu) - 1})
          if (const uint32_t x = (now(arrow + kOutXy) & 0xffffu) + edge; x / part == i) {
            xs.insert(x);
            ys.insert(now(arrow + kOutXy) >> 16);
          }
      for (uint32_t x : xs)
        for (uint32_t y : ys)
          for (unsigned stage = 0; stage < kLmStages; ++stage) {
            const uint32_t sources = now(lm + lmStage(stage) + kLmFgSrcSel);
            for (uint32_t s : {sources & 0xffu, sources >> 8 & 0xffu}) {
              if (s == 0xc0) continue;
              if (s > 5 && s != 0x41 && s != 0x43) { wrong("unexpected pipe"); continue; }
              uint64_t pa;
              if (!pixel(s, x, y, &pa)) continue;
              auto &into = stage ? pointer : shown;
              if (into.count({x, y})) wrong("two pipes on one pixel");
              into[{x, y}] = pa;
            }
          }
      for (uint32_t x : xs)
        for (uint32_t y : ys)
          if (!shown.count({x, y})) wrong("a hole in the picture");
    }
  }
  void frame1()   // INTF0's frame start
  {
    const bool on = regs[kI + kIntfEn] & 1u;
    if (running && !on && !stuck) running = false;
    if (!running && !on) return;
    running = true;
    ++frames1;
    if (!ignoreFlush) latch();
    status |= 1u << 25;
    if (underrun1) status |= 1u << 24;
    underrun1 = false;
    scan();
  }
};

// The external output's hardware object beside the panel's, on the panel's clock.
struct ExternalHw : HostHw {
  HostHw &panel;
  uint64_t period = 16667, next = 5000;
  ExternalHw(Display &d, HostHw &p) : HostHw(d, p.smmu, p.ram), panel(p) { attached = true; }
  Display &display() { return static_cast<Display &>(dpu); }
  void tick()
  {
    next += period;
    display().frame1();
    if (!panel.irqLive() || !(dpu.rd(kMdss + kMdssIntrStatus) & kMdssIntrMdp)) return;
    const uint32_t bits = serviceIrq([&](uint64_t pa) { return dpu.rd(pa); }, [&](uint64_t pa, uint32_t v) { dpu.wr(pa, v); });
    CHECK(!(bits & ~(ExternalOutput::kVsync | ExternalOutput::kUnderrun)));
    sticky |= bits;
    ++gen;
    if (!(bits & ExternalOutput::kVsync)) return;
    ++vsyncSeq;
    vsyncAbs = panel.now * 24;
    if (onVsyncIrq) onVsyncIrq();
  }
  void advance(uint64_t us)
  {
    const uint64_t target = panel.now + us;
    while (std::min(panel.nextFrame, next) <= target) {
      if (panel.nextFrame <= next) panel.tick();
      else {
        panel.now = std::max(panel.now, next);
        tick();
      }
    }
    panel.now = target;
  }
  uint64_t nowUs() { return panel.now; }
  void delayUs(uint32_t us) { advance(us); }
  void sleepMs(uint32_t ms) { advance(uint64_t(ms) * 1000); }
  bool waitVsync(uint32_t us)
  {
    for (uint32_t i = 0; i < us; i += 100) {
      advance(100);
      if (gen == armed) continue;
      armed = gen;
      return true;
    }
    return false;
  }
};

struct Pair {
  Ram ram, tables;
  SmmuModel smmu;
  Display dpu;
  HostHw hw{dpu, smmu, ram};
  ExternalHw ext{dpu, hw};
  flip::Shared shared;
  Flipper<HostHw> panel{hw, shared};
  Flipper<ExternalHw, ExternalOutput> out{ext, shared};
  std::vector<uint64_t> list = std::vector<uint64_t>(sm::kSurfaces.slotPages()), list1 = std::vector<uint64_t>(sm::kExternalSurfaces.slotPages());
  explicit Pair(bool ready = true, bool external = true)
  {
    smmu.ram = &ram;
    dpu.smmu = &smmu;
    bootState(dpu, 3);
    Survey s;
    survey(s, [&](uint64_t pa) { return dpu.rd(pa); });
    const SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    panel.pages = list.data();
    out.pages = list1.data();
    panel.cfg.level = 4;
    out.cfg.summaryS = panel.cfg.summaryS = 0;
    ext.onVsyncIrq = [this] {
      if (!out.vblank.onVsyncIrq()) return false;
      out.irqEnable(out.intrEn &= ~ExternalOutput::kVsync);
      return true;
    };
    if (ready) CHECK(panel.ladder(s, m, false) && panel.state == State::ready);
    if (ready && external) {
      tables.pa = 0x8c3000000ull;
      tables.alloc(size_t(sm::kExternalTablePages) * 512);
      ram.external = &tables;
      sm::addExternal(shared.tables, tables.cpu.data(), tables.pa, [this](const void *p, size_t n) { ram.clean(p, n); });
      CHECK(ram.coherent() && tables.coherent());
    }
  }
  bool empty() const   // nothing of the external output is mapped
  {
    for (const sm::Pool &p : {sm::kExternalSurfaces, sm::kExternalCursors})
      for (unsigned i = 0; i < p.slots * p.slotPages(); ++i)
        if (tables.dram[size_t(p.firstL3 - sm::kTablePages) * 512 + i]) return false;
    return true;
  }
  void run(unsigned frames) { ext.advance(frames * ext.period); }
  bool black()
  {
    run(1);
    return !dpu.shown.empty() && std::all_of(dpu.shown.begin(), dpu.shown.end(), [](auto &p) { return !p.second; });
  }
  // Every sampled pixel is s's own at that place.
  bool shows(const FakeSurface &s, uint32_t stride)
  {
    run(1);
    if (dpu.shown.empty()) return false;
    for (auto &[at, pa] : dpu.shown) {
      const uint64_t off = uint64_t(at.second) * stride + at.first * 4;
      if (pa != s.pages[off / 4096] + off % 4096) return false;
    }
    return true;
  }
};

constexpr Sm8750DpuTiming k1440p60{2560, 48, 32, 80, 1440, 3, 5, 33, 241500, false, true};      // CVT-RB
constexpr Sm8750DpuTiming k2160p60{3840, 48, 32, 80, 2160, 3, 5, 54, 533250, false, true};      // CVT-RB
constexpr Sm8750DpuTiming k1440p144{2560, 8, 32, 40, 1440, 89, 8, 6, 586586, false, true};      // CVT-RB2
constexpr Sm8750DpuTiming k1080p60{1920, 88, 44, 148, 1080, 4, 5, 36, 148500, false, false};    // CTA-861
static_assert(sm8750DpuMixers(k1440p60) == 1 && sm8750DpuMixers(k1080p60) == 1);
static_assert(sm8750DpuMixers(k2160p60) == 2 && sm8750DpuMixers(k1440p144) == 2);   // too wide for one; too fast for one
static_assert(sm8750DpuMixers({5120, 48, 32, 80, 2880, 3, 5, 80, 939000, false, true}) == 2);
static_assert(sm8750DpuMixers({7680, 48, 32, 80, 4320, 3, 5, 80, 2000000, false, true}) == 0);
static_assert(output::Layout{k2160p60, 4, 2}.mixerFlush() == (1u << 10 | 1u << 20) && output::Layout{k1440p60, 2, 1}.mixerFlush() == 1u << 8);

static Sm8750DpuFlipRequest outReq(FakeSurface *s, const Sm8750DpuTiming &t, uint32_t row = 0)
{
  Sm8750DpuFlipRequest r = req(s, row ? row : t.width * 4);
  r.outputWidth = r.width = t.width;
  r.outputHeight = r.height = t.height;
  return r;
}

static void testMode(const Sm8750DpuTiming &t, unsigned mixers)
{
  Pair p;
  p.ext.period = uint64_t(t.htotal()) * t.vtotal() * 1000 / t.pixelKhz;
  const uint32_t stride = (t.width * 4 + 63) & ~63u;
  FakeSurface a(0x910000000ull, uint64_t(stride) * t.height), b(0x918000000ull, uint64_t(stride) * t.height), arrow(0x920000000ull, 64 * 256);
  Sm8750DpuFlipRequest q = outReq(&a, t, stride);
  CHECK(p.out.request(q) == kSm8750DpuFlipOff);   // no output yet
  CHECK(p.out.start(t, kExternalMixer) && p.out.layout.mixers == mixers);
  CHECK(p.black() && p.dpu.frames1 && p.empty());
  CHECK(!p.out.start(t, kExternalMixer));
  // INTF0's timing is the sink's.
  const auto intf = [&](uint32_t off) { return p.dpu.now(Display::kI + off); };
  CHECK(intf(kIntfHsyncCtl) == (t.htotal() << 16 | t.hsync) && intf(kIntfVsyncPeriod) == t.vtotal() * t.htotal());
  CHECK(intf(kIntfVsyncWidth) == t.vsync * t.htotal() && intf(kIntfPolarity) == (t.vsyncLow ? 2u : 0u));
  CHECK((intf(kIntfActHctl) & 0xffffu) == t.hsync + t.hbp && intf(kIntfActVStart) == (t.vsync + t.vbp) * t.htotal() + t.hsync + t.hbp);
  const uint32_t early = t.vsync + t.vbp < 24 ? 24 - t.vsync - t.vbp : 0;   // lines of the front porch, 24 before the picture in all
  CHECK((intf(kIntfConfig) >> 31) == (early != 0) && (!early || intf(kIntfProgFetch) == (t.vtotal() - early) * t.htotal() + 1));

  CHECK(p.out.request(q) == kSm8750DpuFlipShown && q.latched && q.latchSeq);
  CHECK(p.shows(a, stride));
  q = outReq(&b, t, stride);
  q.cursor = curReq(&arrow, int32_t(t.width) / 2 - 20, 100);   // across the seam of two mixers
  CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.shows(b, stride));
  CHECK((p.dpu.pointer[{t.width / 2 - 20, 100}] == arrow.pages[0] && p.dpu.pointer[{t.width / 2 + 43, 100}] == arrow.pages[0] + 63 * 4));
  // The pointer alone, off the right edge, then away.
  Sm8750DpuFlipRequest c{};
  c.size = sizeof c;
  c.version = kSm8750DpuFlipVersion;
  c.keepBase = 1;
  c.cursor = curReq(&arrow, int32_t(t.width) - 10, int32_t(t.height) - 10);
  CHECK(p.out.request(c) == kSm8750DpuFlipShown && p.shows(b, stride));
  CHECK((p.dpu.pointer[{t.width - 1, t.height - 1}] == arrow.pages[0] + 9 * 256 + 9 * 4));
  c.cursor = curReq(nullptr, 0, 0);
  CHECK(p.out.request(c) == kSm8750DpuFlipShown && p.shows(b, stride) && p.dpu.pointer.empty());
  // A pointer larger than the pipe takes: the picture is shown without, for there is no copy to draw it into.
  q = outReq(&a, t, stride);
  q.cursor = curReq(&arrow, 100, 100);
  q.cursor.width = cursor::kMaxDim + 1;
  CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.shows(a, stride) && p.dpu.pointer.empty());
  q = outReq(&b, t, stride);
  CHECK(p.out.request(q) == kSm8750DpuFlipShown);
  // A picture of another size is refused; the one shown stays.
  FakeSurface other(0x928000000ull, uint64_t(3000) * 4 * 1000);
  q = req(&other, 3008 * 4);
  q.width = 3000;
  q.height = 900;
  CHECK(p.out.request(q) == kSm8750DpuFlipSize && p.shows(b, stride));
  // Compressed, then plain rows again.
  FakeSurface tiles(0x930000000ull, 0x40000 + uint64_t((stride + 255) & ~255u) * ((t.height + 15) & ~15u));
  const auto compressed = [&] {
    q = outReq(&tiles, t, (stride + 255) & ~255u);
    q.flagsBytes = 0x40000;
    q.flagsRowBytes = 256;
    CHECK(p.out.request(q) == kSm8750DpuFlipShown);
    p.run(2);
    CHECK((p.dpu.shown[{0, 0}] == tiles.pages[0x40]));
  };
  compressed();
  q = outReq(&a, t, stride);
  CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.shows(a, stride));
  q.surface = q.memory = nullptr;   // nothing to show: black
  CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.black());
  q = outReq(&a, t, stride);
  CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.shows(a, stride));
  CHECK(p.out.st.underruns == 0 && p.out.smmuFaults() == 0 && p.out.st.latchTimeouts == 0);

  compressed();
  CHECK(p.out.stop() && p.out.start(t, kExternalMixer) && p.black());
  compressed();   // the path is new: nothing of it is taken for granted

  // Unplugged with a picture on it: nothing is fetched from a window that is gone.
  CHECK(!p.empty() && p.out.stop() && p.empty() && p.ext.liveCookies == 0);
  const uint32_t frames = p.dpu.frames1;
  p.run(3);
  CHECK(p.dpu.frames1 == frames && !p.dpu.running && !(p.dpu.en & (ExternalOutput::kVsync | ExternalOutput::kUnderrun)));
  CHECK(p.out.request(q) == kSm8750DpuFlipOff && p.out.stop());
  // Back in another mode.
  const Sm8750DpuTiming &next = mixers == 2 ? k1080p60 : k2160p60;
  FakeSurface d(0x938000000ull, uint64_t(next.width) * 4 * next.height);
  CHECK(p.out.start(next, kExternalMixer) && p.black());
  q = outReq(&d, next);
  CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.shows(d, next.width * 4));
  CHECK(p.out.stop() && p.empty());
  for (const std::string &w : p.dpu.problems) std::printf("FAIL %ux%u: %s\n", t.width, t.height, w.c_str());
  failures += int(p.dpu.problems.size());
}

static void testTrouble()
{
  const Sm8750DpuTiming &t = k1440p60;
  Pair p;
  FakeSurface a(0x910000000ull, uint64_t(t.width) * 4 * t.height), b(0x918000000ull, uint64_t(t.width) * 4 * t.height);
  CHECK(p.out.start(t, kExternalMixer));
  Sm8750DpuFlipRequest q = outReq(&a, t);
  CHECK(p.out.request(q) == kSm8750DpuFlipShown);
  // An underrun is this output's: counted once, the picture stays, the panel's count does not move.
  p.dpu.underrun1 = true;
  p.run(1);
  p.out.watch();
  CHECK(p.out.st.underruns == 1 && p.panel.st.underruns == 0 && p.shows(a, t.width * 4));
  // A fault.
  p.smmu.tlb.clear();
  p.smmu.badPage = sm::kExternalSurfaces.iova(0) >> 12;
  p.run(1);
  p.out.watch();
  CHECK(p.out.smmuFaults() == 1 && p.dpu.problems.count("a fetch faulted"));
  // The panel's watch may be the one to find it: whose it was is in the address.
  p.run(1);
  p.panel.noteSmmuFault("at a flip");
  CHECK(p.out.smmuFaults() == 2 && p.panel.smmuFaults() == 0 && p.hw.said("in the other output's window"));
  p.smmu.fault(sm::kSurfaces.iova(1), 3, 1u << 1);
  p.out.watch();
  CHECK(p.out.smmuFaults() == 2 && p.panel.smmuFaults() == 1);
  p.smmu.badPage = 0;
  p.run(1);
  p.dpu.problems.clear();
  // A flush that does not latch refuses that frame; its window is not reused.
  p.dpu.ignoreFlush = true;
  q = outReq(&b, t);
  CHECK(p.out.request(q) == kSm8750DpuFlipLatch && p.out.st.latchTimeouts == 1);
  p.dpu.ignoreFlush = false;
  p.run(1);
  CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.shows(b, t.width * 4) && p.out.st.lateLatches == 1);
  // Retain the windows until stop and reset are both confirmed.
  p.dpu.stuck = true;
  CHECK(!p.out.stop() && !p.empty() && p.ext.liveCookies != 0);
  p.dpu.stuck = false;
  CHECK(p.out.stop() && p.empty());
  // Without the panel's translation, or tables of its own, there is no output.
  Pair none(false), bare(true, false);
  CHECK(!none.out.start(t, kExternalMixer) && none.dpu.frames1 == 0);
  CHECK(!bare.out.start(t, kExternalMixer) && bare.dpu.frames1 == 0);
}

// The client keeps the vsync interrupt on for as long as it draws, on every plug.
static void testVsync()
{
  Pair p;
  const auto activity = [&p] {   // DpuFlip.cpp vsyncRequest
    if (p.out.vblank.activity(6)) p.out.irqEnable(p.out.intrEn |= ExternalOutput::kVsync);
  };
  const auto vsyncs = [&] {
    const uint64_t since = p.ext.vsyncSeq;
    for (unsigned i = 0; i < 20; ++i) {
      activity();
      p.run(1);
    }
    return p.ext.vsyncSeq - since;
  };
  CHECK(p.out.start(k1440p60, kExternalMixer) && vsyncs() >= 20);
  CHECK(p.out.stop());
  activity();   // one that came late
  CHECK(p.out.start(k1440p60, kExternalMixer) && vsyncs() >= 20);
}

// The panel takes the same stores in the same order whether the output is on, off or on its way.
static void testPanel()
{
  std::vector<Store> alone, beside;
  for (const bool external : {false, true}) {
    Pair p;
    p.hw.stores = external ? &beside : &alone;
    FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8d4000000ull, 2400ull * 13568), arrow(0x8e0000000ull, 64ull * 256);
    FakeSurface e(0x910000000ull, uint64_t(k2160p60.width) * 4 * k2160p60.height);
    const auto flip = [&](FakeSurface *s, int32_t x) {
      Sm8750DpuFlipRequest q = req(s);
      q.cursor = curReq(&arrow, x, 50);
      CHECK(p.panel.request(q) == kSm8750DpuFlipShown);
    };
    flip(&a, 10);
    if (external) CHECK(p.out.start(k2160p60, kExternalMixer));
    flip(&b, 1690);
    Sm8750DpuFlipRequest q = outReq(&e, k2160p60);
    if (external) CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.shows(e, k2160p60.width * 4));
    flip(&a, 3000);
    CHECK(!external == !(p.dpu.en & ExternalOutput::kUnderrun));
    if (external) CHECK(p.out.stop());
    flip(&b, 200);
    CHECK(p.panel.st.underruns == 0 && p.panel.smmuFaults() == 0 && p.panel.st.latchTimeouts == 0);
  }
  const auto plain = [](std::vector<Store> v) {
    for (Store &s : v) {
      s.us = 0;
      if (s.pa == kMdp + kTopIntrEn) s.value &= ~(ExternalOutput::kVsync | ExternalOutput::kUnderrun);
    }
    return v;
  };
  CHECK(!alone.empty() && plain(alone) == plain(beside));
}

static void testLoan()
{
  constexpr Sm8750DpuTiming k2880p60{5120, 24, 96, 240, 2880, 48, 8, 6, 967330, false, true};
  Pair p;
  CHECK(p.out.start(k2880p60, kExternalMixer) && p.black());
  CHECK(!p.panel.share(true));   // this model starts with independent selectors
  constexpr auto stage = lmStage(5) + kLmFgSrcSel;
  for (unsigned i = 0; i < 4; ++i) {
    p.dpu.wr(output::mixer(i, lmStage(0) + kLmFgSrcSel), cursor::kNoSource);
    p.dpu.wr(output::mixer(i, stage), i < 2 ? 0x4140 : 0x4342);
    p.dpu.wr(kMdp + kPipes[i].base + kOutXy, (i % 2) * 848);
  }
  FakeSurface inner(0x910000000ull, 44u << 20), source(0x920000000ull, 76u << 20), dma(0x930000000ull, 58u << 20), arrow(0x940000000ull, 16384);
  auto native = outReq(&dma, k2880p60);
  const uint64_t xy = kMdp + kPipes[3].base + kOutXy;
  p.dpu.wr(xy, 0);
  CHECK(!p.panel.share(true) && !p.panel.compact);
  p.dpu.wr(xy, 848);
  p.dpu.latchNever = true;
  CHECK(!p.panel.share(true) && p.panel.unlatched && !p.panel.share(true));
  p.dpu.latchNever = false;
  p.dpu.frame();
  CHECK(p.panel.share(true) && !p.panel.unlatched);
  CHECK(p.panel.share(false));
  unsigned both = 0;
  for (unsigned m : {0u, 1u, 2u}) {
    p.panel.mode = m;
    for (unsigned w : {2120u, 2544u, 2968u, 3392u, 3816u}) {
      auto r = req(&inner, (w * 4 + 63) & ~63u);
      r.width = r.sourceWidth = w;
      r.height = r.sourceHeight = w * 75 / 106;
      CHECK(p.panel.request(r) == kSm8750DpuFlipShown);
      for (unsigned sw : {3200u, 4096u, 5120u, 5760u, 6400u}) {
        auto q = outReq(&source, k2880p60, sw * 4);
        q.width = q.sourceWidth = sw;
        q.height = q.sourceHeight = sw * 9 / 16;
        const bool fit = sw != 5120 && sw != 6400 && (m == 2 || (m == 0 && w <= 3392));
        p.out.scaleReady = sw != 5120 && p.out.canScale(sw, q.height) && p.panel.share(true);
        CHECK(p.out.scaleReady == fit);
        if (!fit) {
          if (sw != 5120) CHECK(p.out.request(q) == kSm8750DpuFlipSize);
          CHECK(p.out.request(native) == kSm8750DpuFlipShown && p.shows(dma, 5120 * 4));
          continue;
        }
        ++both;
        CHECK(p.dpu.act(2, kOutSize) == (2400u << 16 | 1696u) && !p.dpu.act(2, kOutXy));
        CHECK((p.dpu.act(2, kSrcXy) & 0xffffu) == w / 2);
        q.outputWidth = 3840;
        CHECK(p.out.request(q) == kSm8750DpuFlipSize);
        q.outputWidth = 5120;
        q.cursor = curReq(&arrow, 2540, 100);
        CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.out.usingVig());
        p.run(1);
        CHECK(!p.dpu.pointer.empty() && p.dpu.problems.empty());
        CHECK(!(p.dpu.rd(p.panel.path.ctlPa() + kCtlPipeActive) & p.dpu.now(Display::kC + kCtlPipeActive)));
        // Recover the global Q21 starting coordinate independently from the fetch,
        // preload and initial phase of each half. Both sides use one phase progression.
        for (unsigned side : {0u, 1u}) {
          const auto reg = [&](unsigned off) { return p.dpu.now(kMdp + kPipes[1 + 2 * side].base + off); };
          const int64_t step = (int64_t(sw) << 21) / 5120;
          const int64_t begin = reg(kSrcXy) & 0xffffu, pre = reg(0xa20) & 0xffu, left = reg(0x100) >> 8 & 0xffu;
          const int64_t first = (begin - left + pre - 7) * scale::kUnitStep + reg(0xa90);
          CHECK(reg(0xa10) == step && first == ((step - scale::kUnitStep) >> 1) + scale::kInitPhaseRound + 2560 * side * step);
        }
        CHECK((p.dpu.shown[{2560, 0}] == source.pages[sw * 2 / 4096] + sw * 2 % 4096));
        CHECK(p.panel.request(r) == kSm8750DpuFlipShown);
        CHECK(p.out.request(q) == kSm8750DpuFlipShown);
        q.keepBase = 1;
        q.cursor = curReq(&arrow, 2000, 80);
        CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.out.usingVig());
        p.dpu.ignoreFlush = true;
        CHECK(p.out.request(native) == kSm8750DpuFlipLatch && p.out.unlatched);
        p.dpu.ignoreFlush = false;
        p.run(1);
        p.out.settle();
        CHECK(!p.out.unlatched && !p.out.usingVig() && p.shows(dma, 5120 * 4));
        p.out.scaleReady = false;
        CHECK(p.panel.share(false));
        CHECK(p.dpu.act(3, kOutXy) == 848 && p.dpu.act(3, kOutSize) == (2400u << 16 | 848u));
        CHECK(p.dpu.rd(output::mixer(3, stage)) == 0x4342);
      }
    }
  }
  CHECK(both == 27 && p.dpu.problems.empty() && p.panel.share(true));
  p.out.scaleReady = true;
  auto q = outReq(&source, k2880p60, 3200 * 4);
  q.width = q.sourceWidth = 3200;
  q.height = q.sourceHeight = 1800;
  CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.out.usingVig());
  p.dpu.stuck = true;
  CHECK(!p.out.stop() && !p.out.scaleReady && !p.out.usingVig() && !p.empty());
  CHECK(p.panel.share(false) && !p.out.start(k2880p60, kExternalMixer));
  p.dpu.stuck = false;
  CHECK(p.out.stop() && p.empty());
  CHECK(p.out.start(k1080p60, kExternalMixer) && p.black() && p.panel.share(true));
  p.out.scaleReady = true;
  q = outReq(&source, k1080p60, 1280 * 4);
  q.width = q.sourceWidth = 1280;
  q.height = q.sourceHeight = 720;
  CHECK(p.out.request(q) == kSm8750DpuFlipShown && p.out.usingVig());
  CHECK(p.dpu.now(Display::kC + kCtlPipeActive) == 1u << kPipes[1].activeBit);
  CHECK(p.out.stop() && p.panel.share(false) && p.empty() && p.dpu.problems.empty());
}

int main()
{
  testMode(k1440p60, 1);
  testMode(k2160p60, 2);
  testMode(k1440p144, 2);
  testTrouble();
  testVsync();
  testPanel();
  testLoan();
  if (!failures) std::printf("Sm8750Dpu external output host tests: all passed\n");
  return failures != 0;
}
