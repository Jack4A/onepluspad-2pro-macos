// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared host fixtures: EDID blocks, and a register model of the PHY, the clocks and the controller with a display on the wire.
#pragma once
#include "DpOutput.h"
#include "ComboPhy.h"
#include "PortNotification.h"
#include "UsbSleep.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace sm8750dp::test {
using Aux = DpAuxStatus;
using Pattern = DpTrainingPattern;
using Hotplug = DpHotplugStatus;
using sm8750usbhost::kComMode, sm8750usbhost::kComTypec, sm8750usbhost::kComResetOverride, sm8750usbhost::kModeDp, sm8750usbhost::kModeUsb3;
using sm8750usbhost::kPhyDisplay, sm8750usbhost::kPhyUsb3;

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } } while (0)

using Block = std::array<uint8_t, kEdidBlockBytes>;
using Descriptor = std::array<uint8_t, 18>;
constexpr Descriptor kUhd60{0x08, 0xe8, 0x00, 0x30, 0xf2, 0x70, 0x5a, 0x80, 176, 88, 0x8a, 0, 0, 0, 0, 0, 0, 0x1e};
constexpr Descriptor kHd60{0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 88, 44, 0x45, 0, 0, 0, 0, 0, 0, 0x1e};

inline void checksum(Block &block, size_t first, size_t end)
{
  unsigned sum = 0;
  for (size_t i = first; i < end; ++i) sum += block[i];
  block[end] = uint8_t(0u - sum);
}

inline std::vector<uint8_t> makeEdid(const Descriptor &preferred, std::initializer_list<Block> extensions = {})
{
  Block base{0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0x52, 0x74}; // synthetic TST manufacturer
  base[18] = 1;
  base[19] = 4;
  base[20] = 0xa5; // digital DP, 8 bpc
  base[24] = 2;    // preferred detailed timing
  std::copy(preferred.begin(), preferred.end(), base.begin() + 54);
  for (size_t offset = 72; offset <= 108; offset += 18) base[offset + 3] = 0x10; // dummy descriptors
  base[126] = uint8_t(extensions.size());
  checksum(base, 0, 127);
  std::vector<uint8_t> bytes(base.begin(), base.end());
  for (Block block : extensions) {
    checksum(block, 0, 127);
    bytes.insert(bytes.end(), block.begin(), block.end());
  }
  return bytes;
}

// CTA SVDs deliberately advertise 1080p60 and UHD24 before UHD30 and UHD60.
constexpr Block kCta{2, 3, 9, 0, 0x44, 16, 93, 95, 97};

inline Block displayId(unsigned columns = 0)
{
  // DisplayID 2.0 Type VII, 2560x1440@60 with a 241.5 MHz clock.
  Block block{0x70, 0x20, 23, 3, 0, 0x22, 2, 20, 0x5b, 0xaf, 3, 0,
              0xff, 9, 159, 0, 47, 0x80, 31, 0, 0x9f, 5, 40, 0, 2, 0, 4, 0};
  if (columns) {
    block[2] += 25;
    const uint8_t tile[]{0x28, 0, 22, 0x80, uint8_t((columns - 1) << 4), 0, 0, 0xff, 9, 0x9f, 5};
    std::copy(std::begin(tile), std::end(tile), block.begin() + 28);
  }
  checksum(block, 1, 5 + block[2]);
  return block;
}

using Log = std::vector<std::string>;

// 3840x2160@60 as CVT-RB (the monitor's own), 2560x1440@60, a name and a 1080p60 VIC.
constexpr Descriptor kUhd60Rb{0x4d, 0xd0, 0x00, 160, 0xf0, 0x70, 62, 0x80, 48, 32, 0x35, 0, 0, 0, 0, 0, 0, 0x1a};
constexpr Descriptor kQhd60{0x56, 0x5e, 0x00, 160, 0xa0, 0xa0, 41, 0x50, 48, 32, 0x35, 0, 0, 0, 0, 0, 0, 0x1a};
constexpr Descriptor kName{0, 0, 0, 0xfc, 0, 'U', 'H', 'D', ' ', '6', '0', '\n', ' ', ' ', ' ', ' ', ' ', ' '};

inline std::vector<uint8_t> uhdMonitor(uint8_t serial = 7)
{
  auto edid = makeEdid(kUhd60Rb, {Block{2, 3, 6, 0, 0x41, 16}});
  std::copy(kQhd60.begin(), kQhd60.end(), edid.begin() + 72);
  std::copy(kName.begin(), kName.end(), edid.begin() + 90);
  edid[12] = serial;
  edid[21] = 60;
  edid[22] = 34;
  edid[127] = 0;
  unsigned sum = 0;
  for (unsigned i = 0; i < 127; ++i) sum += edid[i];
  edid[127] = uint8_t(0u - sum);
  return edid;
}

struct Model {
  // ---- the display
  std::vector<uint8_t> edid = uhdMonitor();
  std::array<uint8_t, 16> caps{0x14, 0x1e, 0x84, 1, 0, 0, 1};
  uint32_t goodRate = kDpHbr3Khz;   // the most the cable carries
  unsigned goodLanes = 4;
  uint8_t sinks = 1;
  bool linkLost = false, silent = false;
  bool portChanged = false;
  bool losePulse = false;   // one bad status before relock
  bool slipped = false;       // out of lock until the next training
  uint8_t pullAt = 0;         // the training pattern under which the plug is pulled
  uint8_t sinkPower = 2;
  std::array<uint8_t, 2> sinkLink{};
  uint8_t sinkPattern = 0;
  bool trained = false;
  uint8_t edidOffset = 0, edidSegment = 0;

  // ---- the board
  std::map<std::pair<DpBlock, uint32_t>, uint32_t> regs;
  Log log;
  bool held = false, powered = false, scanning = false, announced = false;
  Sm8750PortDisplay port{};   // what the port's owner made of the pins, AUX on the SBU pair with it
  bool holdFails = false, startFails = false, rejectWide = false, videoTimeout = false;
  Sm8750DpuTiming scanned{};
  Sm8750DpDisplay shown{};
  bool soundAskedFor = false;
  Sm8750DpSound heard = kSm8750DpSoundNone;
  std::vector<std::pair<uint32_t, uint32_t>> linkWrites;
  uint64_t us = 0;
  unsigned transfers = 0, dropAt = ~0u;
  bool stale = false;
  uint32_t intr = 0, intr2 = 0;
  std::vector<uint32_t> faults;   // what the controller says of the next transfers
  uint32_t lostEdid = 0;          // and of the next EDID bytes, which the sink did send
  unsigned starting = 0;          // reads of a dock that answers with nothing in it yet
  std::vector<uint8_t> fifo;
  std::vector<uint8_t> reply;
  int replyAt = -1;
  bool pll = false;
  unsigned plls = 0;          // times the PHY was set up
  bool domainStuck = false;   // the PHY's power domain does not come up
  bool usb3Stuck = false;     // nor its USB 3 half
  unsigned resets = 0;        // of the whole PHY

  uint32_t &reg(DpBlock b, uint32_t o) { return regs[{b, o}]; }
  bool on(DpBlock b, uint32_t branch) { return reg(b, branch) & kClkEnable; }
  bool linkClocks() { return on(DpBlock::DispCc, kCcDpLink) && on(DpBlock::DispCc, kCcDpLinkIntf); }

  // A register read or written without its clock hangs the machine.
  void reachable(DpBlock b, uint32_t o)
  {
    switch (b) {
      case DpBlock::DispCc: CHECK(held && powered); return;
      case DpBlock::Qmp:
        CHECK(phyPowered() && (gcc(sm8750hw::kGccUsb3PhyAux) & 1) && (gcc(sm8750hw::kGccUsb3PhyComAux) & 1));
        CHECK(usbWords[sm8750hw::kTcsrUsb3ClkRef] & 1);
        return;
      case DpBlock::Dp:
        CHECK(held && powered && on(DpBlock::DispCc, kCcDpAux));
        if (o >= kLink && o < kP0) CHECK(linkClocks());
        if (o >= kP0) CHECK(on(DpBlock::DispCc, kCcDpPixel0));
    }
  }

  uint32_t rd(DpBlock b, uint32_t o)
  {
    reachable(b, o);
    if (b == DpBlock::Dp) {
      if (o == kAhbIntrStatus) return intr;
      if (o == kAhbIntrStatus2) return intr2;
      if (o == kAux + kAuxDataNeverRead) {
        const int at = replyAt++;
        return at < 0 ? 0 : uint32_t(at) << 16 | uint32_t(size_t(at) < reply.size() ? reply[size_t(at)] : 0) << 8;
      }
      if (o == kLink + kLinkMainlinkReady) {
        const uint32_t state = reg(b, kLink + kLinkStateCtrl);
        return (reg(b, kLink + kLinkMainlinkCtrl) & kMainlinkEnable) ? (state & 0xf) << 3 : 0;
      }
    }
    if (b == DpBlock::Qmp) {
      if (o == sm8750usbhost::kPcsStatus) return usb3Runs() ? 0 : sm8750usbhost::kPcsPhyStatus;
      if (o == kQmpDpSerdes + kSerdesCReadyStatus) return pll ? kCReady : 0;
      if (o == kQmpDpSerdes + kSerdesCmnStatus) return pll ? kCmnFreqDone | kCmnPllLocked : 0;
      if (o == kQmpDpPhy + kDpPhyStatus) return pll && reg(b, kQmpDpPhy + kDpPhyCfg) == 0x19 ? kPhyTsyncDone | kPhyReady : 0;
    }
    return reg(b, o);
  }

  void wr(DpBlock b, uint32_t o, uint32_t v)
  {
    reachable(b, o);
    switch (b) {
      case DpBlock::DispCc:
        if (o == kCcDpAuxRcg || o == kCcDpLinkRcg || o == kCcDpPixel0Rcg) v &= ~kRcgUpdate;
        if (o == kCcDpPixel0 && !(v & 1)) CHECK(!scanning);
        if (o == kCcDpLink && !(v & 1)) CHECK(!(reg(DpBlock::Dp, kLink + kLinkMainlinkCtrl) & kMainlinkEnable));
        // A branch with no clock at its root stays off.
        if ((o == kCcDpLink || o == kCcDpLinkIntf || o == kCcDpPixel0) && (v & 1) && !pll) v |= kClkOff;
        break;
      case DpBlock::Qmp:
        if (o == kQmpDpSerdes + kSerdesResetSm) {
          pll = v == 0x20 && (reg(b, kQmpDpPhy + kDpPhyPdCtl) & kPdPll) && reg(b, kQmpDpPhy + kDpPhyCfg) == 0x09 &&
                reg(b, kComMode) & kModeDp && !(reg(b, kComResetOverride) & sm8750usbhost::kResetsDp);
          plls += v == 0x20;
        }
        if (o == kQmpDpPhy + kDpPhyPdCtl && !(v & kPdPll)) pll = false;
        if (o >= kQmpDpSerdes && o < kQmpDpPhy) CHECK(!linkClocks() || o == kQmpDpTxA + kTxDrive || o == kQmpDpTxA + kTxEmphasis ||
                                                      o == kQmpDpTxB + kTxDrive || o == kQmpDpTxB + kTxEmphasis);
        break;
      case DpBlock::Dp:
        if (o == kAhbIntrStatus || o == kAhbIntrStatus2) {
          CHECK(!(v & (o == kAhbIntrStatus ? kIntAux : kIntVideo) << 2));   // no interrupt is ever enabled
          (o == kAhbIntrStatus ? intr : intr2) &= ~(v >> 1);
          return;
        }
        if (o == kAhbSwReset && (v & 1)) reg(b, kAux + kAuxCtrl) = 0;
        if (o == kAux + kAuxDataNeverRead) {
          if (v == (kAuxIndexWrite | kAuxDataRead)) replyAt = -1;
          else {
            if (v & kAuxIndexWrite) fifo.clear();
            fifo.push_back(uint8_t(v >> 8));
          }
          return;
        }
        if (o == kAux + kAuxTransCtrl && (v & kAuxGo)) transaction(v);
        if (o == kLink + kLinkStateCtrl && (v & kStateSendVideo)) {
          CHECK(on(DpBlock::DispCc, kCcDpPixel0) && !scanning);
          if (!videoTimeout || !(reg(b, kP0 + kP0IntfConfig) & 0x10)) intr2 |= kIntReadyForVideo;
        }
        if (o == kLink + kLinkStateCtrl && (v & kStatePushIdle)) intr2 |= kIntIdleSent;
        if (o >= kLink && o < kP0) linkWrites.push_back({o - kLink, v});
        break;
    }
    reg(b, o) = v;
  }

  void transaction(uint32_t control)
  {
    if (++transfers == dropAt) stale = true;
    CHECK(reg(DpBlock::Dp, kAux + kAuxCtrl) & 1);
    CHECK((reg(DpBlock::Qmp, kQmpDpPhy + kDpPhyPdCtl) & (kPdPwrdn | kPdAux)) == (kPdPwrdn | kPdAux));
    CHECK(port.lanes && port.orientation == (reg(DpBlock::Qmp, kComTypec) & 1));
    CHECK(!(reg(DpBlock::Dp, kLink + kLinkStateCtrl) & kStateSendVideo) || scanning);
    if (silent || stale) {
      intr |= kIntTimeout;
      return;
    }
    if (!faults.empty()) {
      intr |= faults.back();
      faults.pop_back();
      return;
    }
    CHECK(fifo.size() >= 4);
    const bool read = fifo[0] & 0x10;
    const uint32_t address = uint32_t(fifo[0] & 0xf) << 16 | uint32_t(fifo[1]) << 8 | fifo[2];
    const size_t size = size_t(fifo[3]) + 1;
    const std::span<const uint8_t> sent{fifo.data() + 4, fifo.size() - 4};
    CHECK(size <= 16 && sent.size() == (read ? 0 : size));
    reply.clear();
    if (control & kAuxI2c) {
      CHECK(control == (kAuxGo | kAuxI2c | kAuxNoAddress | (read ? 0 : kAuxNoStop)));
      if (!read && address == 0x30) edidSegment = sent[0];
      else if (!read && address == 0x50) edidOffset = sent[0];
      else {
        CHECK(read && address == 0x50);
        for (size_t i = 0; i < size; ++i) reply.push_back(edid.at(size_t(edidSegment) * 256 + edidOffset + i));
        edidOffset = uint8_t(edidOffset + size);
        edidSegment = 0;
        if (lostEdid) {
          intr |= lostEdid;
          lostEdid = 0;
          return;
        }
      }
    } else if (read) {
      CHECK(control == kAuxGo);
      dpcdRead(address, size);
    } else {
      CHECK(control == kAuxGo);
      dpcdWrite(address, sent);
    }
    intr |= kIntAuxDone;
  }

  bool lock()
  {
    const uint32_t config = reg(DpBlock::Dp, kLink + kLinkConfigCtrl);
    return !linkLost && !slipped && pll && linkClocks() && sinkLink[0] * 27000u <= goodRate && (sinkLink[1] & 0x1fu) <= goodLanes &&
           (sinkLink[1] & 0x1fu) == (config >> 4 & 3) + 1 &&
           bool(sinkLink[1] & 0x80) == bool(config & kConfigEnhanced) && sinkPower == 1;
  }
  void dpcdRead(uint32_t address, size_t size)
  {
    if (address == 0) {
      reply.assign(caps.begin(), caps.begin() + std::ptrdiff_t(size));
      if (starting && starting--) reply.assign(size, 0);
    } else if (address == 0x600) {
      reply = {sinkPower};
    } else if (address == 0x202) {
      CHECK(size == 6 && (reg(DpBlock::Dp, kLink + kLinkStateCtrl) & 0xf));
      const bool ok = lock();
      const uint8_t lanes = !ok ? 0 : (sinkPattern & 0xf) == 1 ? 0x11 : 0x77;
      trained = ok && lanes == 0x77;
      reply = {lanes, lanes, uint8_t(ok), 0, 0, 0};
    } else {
      CHECK(address == 0x200 && (size == 1 || size == 8));
      const uint8_t lanes = lock() && !losePulse ? 0x77 : 0;
      losePulse = false;
      reply = {sinks, 0, lanes, lanes, uint8_t(lock() | (portChanged ? 0x40 : 0)), 0, 0, 0};
      if (size == 8) portChanged = false;
      reply.resize(size);
    }
  }
  void dpcdWrite(uint32_t address, std::span<const uint8_t> bytes)
  {
    if (address == 0x600) sinkPower = bytes[0];
    else if (address == 0x100) sinkLink = {bytes[0], bytes[1]};
    else if (address == 0x102) {
      sinkPattern = bytes[0];
      if (sinkPattern) slipped = false;
      if (pullAt && (sinkPattern & 0xf) == pullAt) stale = true, pullAt = 0;
    }
    else CHECK(address == 0x103 || address == 0x107);
  }

  // ---- the port owner's PHY, and the USB driver across a system sleep (UsbSleep.h)
  std::map<uint64_t, uint32_t> usbWords;   // GCC and TCSR by address
  uint32_t &gcc(uint32_t o) { return usbWords[sm8750hw::kGcc + o]; }
  bool phyPowered() { return gcc(sm8750hw::kGccUsb3PhyGdsc + sm8750hw::kGdscCfgOff) & sm8750hw::kGdscPowerUpComplete; }
  bool usb3Runs()
  {
    using namespace sm8750usbhost;
    return !usb3Stuck && (reg(DpBlock::Qmp, kPcsStart) & 3) == 3 && !(reg(DpBlock::Qmp, kPcsSwReset) & 1) && (reg(DpBlock::Qmp, kPcsPowerDown) & 1) &&
           (reg(DpBlock::Qmp, kComMode) & kModeUsb3) && !(reg(DpBlock::Qmp, kComResetOverride) & kResetsUsb3) &&
           reg(DpBlock::Qmp, kUsb3SerdesAt + kUsb3Serdes[0].offset) == kUsb3Serdes[0].value;
  }
  struct Usb {
    Model &m;
    uint32_t rd(uint64_t pa)
    {
      if (pa >= sm8750usbhost::kQmp && pa < sm8750usbhost::kQmp + 0x4000) return m.rd(DpBlock::Qmp, uint32_t(pa - sm8750usbhost::kQmp));
      return pa == sm8750hw::kTcsrUsb3ClkRef ? m.usbWords[pa] : gcc(uint32_t(pa - sm8750hw::kGcc));
    }
    void wr(uint64_t pa, uint32_t v)
    {
      if (pa >= sm8750usbhost::kQmp && pa < sm8750usbhost::kQmp + 0x4000) m.wr(DpBlock::Qmp, uint32_t(pa - sm8750usbhost::kQmp), v);
      else if (pa == sm8750hw::kTcsrUsb3ClkRef) m.usbWords[pa] = v;
      else gccWrite(uint32_t(pa - sm8750hw::kGcc), v);
    }
    bool rails() { return true; }
    void delayUs(unsigned) {}
    void sleepMs(unsigned) {}
    void udelay(unsigned) {}

    static bool phyBranch(uint32_t o)
    {
      return o == sm8750hw::kGccUsb3PhyAux || o == sm8750hw::kGccUsb3PhyComAux || o == sm8750hw::kGccUsb3PhyPipe;
    }
    uint32_t gcc(uint32_t o)
    {
      using namespace sm8750hw;
      if (o == kGccUsb30Gdsc + kGdscCfgOff) return kGdscPowerUpComplete;
      const uint32_t v = m.gcc(o);
      return (v & kCbcrClkEnable) && (!phyBranch(o) || m.phyPowered()) ? v : v | kCbcrClkOff;
    }
    void gccWrite(uint32_t o, uint32_t v)
    {
      using namespace sm8750hw;
      m.gcc(o) = v & ~kCbcrClkOff;
      if (o == kGccUsb3PhyGdsc) m.gcc(o + kGdscCfgOff) = (v & kGdscSwCollapse) || m.domainStuck ? 0 : kGdscPowerUpComplete;
      if (o != sm8750usbhost::kGccPhyBcr || !(v & 1)) return;
      ++m.resets;
      m.pll = false;
      std::erase_if(m.regs, [](const auto &r) { return r.first.first == DpBlock::Qmp; });
    }
    uint32_t tcsr = 1;
    uint32_t tcsrUsb2() { return tcsr; }
    void tcsrUsb2Write(uint32_t v) { tcsr = v; }
    uint32_t tcsrUsb3() { return rd(sm8750hw::kTcsrUsb3ClkRef); }
    void tcsrUsb3Write(uint32_t v) { wr(sm8750hw::kTcsrUsb3ClkRef, v); }
  } usb{*this};
  sm8750usbhost::ComboPhy<Usb> combo{usb};
  bool phy(bool want, uint8_t lanes, bool reverse)
  {
    if (want) return combo.on(kPhyDisplay, lanes == 4, reverse);
    combo.off(kPhyDisplay);
    return true;
  }
  void usbSleeps()
  {
    CHECK(sm8750usb::sleepPowerDown(usb).ok());
    pll = false;
  }
  void usbWakes()
  {
    CHECK(sm8750usb::sleepPowerUp(usb).ok());
  }

  // ---- DpOutput's Host
  void delayUs(unsigned n) { us += n; }
  void sleepMs(unsigned n) { us += n * 1000; }
  bool wanted() { return !stale; }
  bool hold()
  {
    log.push_back("hold");
    return held = !holdFails;
  }
  bool power(bool want)
  {
    CHECK(held);
    log.push_back(want ? "power" : "power off");
    powered = want;
    return true;
  }
  bool scanout(Sm8750DpuOutputOp op, const Sm8750DpuTiming *timing)
  {
    if (op == kSm8750DpuOutputStart) {
      log.push_back("start " + std::to_string(timing->width));
      CHECK(!scanning && on(DpBlock::DispCc, kCcDpPixel0) && (reg(DpBlock::Dp, kLink + kLinkStateCtrl) & kStateSendVideo));
      scanned = *timing;
      return scanning = !startFails && !(rejectWide && timing->width == 5120);
    }
    if (op == kSm8750DpuOutputStop) {
      log.push_back("stop");
      CHECK(scanning && on(DpBlock::DispCc, kCcDpPixel0));
      scanning = false;
      return true;
    }
    CHECK(op == kSm8750DpuOutputRelease && held && !scanning && !powered);
    log.push_back("release");
    held = false;
    return true;
  }
  void plugged(const Sm8750DpDisplay &display)
  {
    CHECK(scanning && display.count && display.modes[display.current].timing == scanned);
    shown.current = display.current;
    CHECK(!announced || display == shown);
    log.push_back("plugged");
    announced = true;
    shown = display;
  }
  void unplugged()
  {
    CHECK(announced);
    log.push_back("unplugged");
    announced = false;
  }

  bool soundAsked() { return soundAskedFor; }
  void sound(Sm8750DpSound now, const Sm8750DpDisplay &display)
  {
    constexpr const char *kNames[]{"none", "silent", "ready", "on"};
    CHECK(now != heard && display.audio);
    log.push_back(std::string("sound ") + kNames[now]);
    const bool enabled = linkClocks() && (reg(DpBlock::Dp, kLink + kLinkAudioConfig) & 1);
    if (now >= kSm8750DpSoundReady) CHECK(scanning && announced && display == shown && enabled == (now == kSm8750DpSoundOn));
    else {
      // Whoever feeds the controller stops here, on its clock.
      CHECK(!enabled || (heard == kSm8750DpSoundOn && scanning && (reg(DpBlock::Dp, kLink + kLinkStateCtrl) & kStateSendVideo)));
      soundAskedFor = false;
    }
    heard = now;
  }

  void off()
  {
    CHECK(!held && !powered && !scanning && !pll);
    for (uint32_t branch : {kCcDpAux, kCcDpLink, kCcDpLinkIntf, kCcDpPixel0}) CHECK(!on(DpBlock::DispCc, branch));
    CHECK(!(intr2 & kIntVideo));
  }
};

struct Rig {
  Model m;
  DpOutput<Model> out{m};
  DpDemand d;

  sm8750usbhost::PortPins pins;
  bool awake = true;

  Rig() { d.client = true; }
  // The DSP's notification, as ErhaiPower hands it on.
  void port(bool high, bool irq = false, uint8_t pin = 4, uint8_t side = 0)
  {
    std::array<uint8_t, sm8750usbhost::kNotifyBytes> wire{0x0c, 0x80, 0, 0, 2, 0, 0, 0, 0x16, 0, 1, 0xff};
    wire[13] = side;
    wire[14] = pin == 4 ? sm8750usbhost::kMuxUsb3Dp : sm8750usbhost::kMuxDp4;
    wire[20] = uint8_t(pin | (high ? 0x40 : 0) | (irq ? 0x80 : 0));
    sm8750usbhost::PortNotification n;
    CHECK(decodePort(wire.data(), wire.size(), n));
    pins.take(n);
  }
  // One pass of the port's thread.
  void pass()
  {
    m.stale = false;
    d.port = m.port = pins.display(awake);
    out.reconcile(d);
  }
  bool usb3() { return m.reg(DpBlock::Qmp, kComMode) & kModeUsb3; }
  Log run()
  {
    m.log.clear();
    pass();
    if (m.stale) pass();
    return m.log;
  }
  uint32_t link(uint32_t offset) { return m.reg(DpBlock::Dp, kLink + offset); }
};

inline const Log kUp{"hold", "power", "start 3840", "plugged"}, kDown{"unplugged", "stop", "power off", "release"};

} // namespace sm8750dp::test
