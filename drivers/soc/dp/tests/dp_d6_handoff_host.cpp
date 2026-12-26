// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// SPDX-License-Identifier: BSD-2-Clause-Patent
// DpOutput and DpSource against the register model: what each step needs has to be on when it runs, the words of a stream are
// Linux's, and whatever ends a plug leaves everything off.
#include "DpHandoffModel.h"

namespace {
using namespace sm8750dp;
using namespace sm8750dp::test;

void testPlug()
{
  Rig r;
  CHECK(r.run().empty());
  r.port(true);
  CHECK(r.run() == kUp && r.out.status() == Hotplug::Active);
  CHECK(r.out.link().rateKhz == kDpHbr3Khz && r.out.link().lanes == 2 && r.usb3() && r.m.trained && !r.m.sinkPattern);
  // 4K60 CVT-RB: the words Linux writes for it on two HBR3 lanes.
  CHECK(r.link(kLinkConfigCtrl) == 0x4157 && r.link(kLinkTotalHorVer) == (2222u << 16 | 4000) && r.link(kLinkStart) == (59u << 16 | 112));
  CHECK(r.link(kLinkSync) == (0x80000000u | 5u << 16 | 32) && r.link(kLinkActiveHorVer) == (2160u << 16 | 3840));
  CHECK(uint64_t(r.link(kLinkMvid)) * kDpHbr3Khz == uint64_t(533250) * r.link(kLinkNvid));
  CHECK(r.link(kLinkTu) == 0x1f && r.link(kLinkValidBoundary) == 0xc0020 && r.link(kLinkValidBoundary2) == 0x23003f);
  CHECK(r.link(kLinkMisc) == 0x21 && r.link(kLinkLaneMap) == 0xe4 && r.link(kLinkMainlinkCtrl) == 0x3800001);
  CHECK(r.m.reg(DpBlock::Dp, kP0 + kP0IntfConfig) & 0x10);
  CHECK(r.m.reg(DpBlock::DispCc, kCcDpPixel0Rcg + kRcgM) == 79 && r.m.reg(DpBlock::DispCc, kCcDpPixel0Rcg + kRcgN) == (~321u & 0xffff));
  CHECK(r.m.reg(DpBlock::DispCc, kCcDpPixel0Rcg + kRcgCfg) == 0x2200);
  // Two lanes the plain way round: the pair away from USB.
  CHECK(r.m.reg(DpBlock::Qmp, kQmpDpPhy + kDpPhyPdCtl) == 0x75 && r.m.reg(DpBlock::Qmp, kQmpDpPhy + kDpPhyMode) == 0x5c);
  CHECK(r.m.reg(DpBlock::Qmp, kComMode) == 3);

  const Sm8750DpDisplay &s = r.m.shown;
  CHECK(std::string(s.vendor) == "TST" && std::string(s.name) == "UHD 60" && s.serial == 7 && s.widthMm == 600 && s.heightMm == 340);
  CHECK(s.count == 3 && !s.current && s.modes[0].timing == dpuTiming(kTest2160p60) && s.modes[0].refresh == kTest2160p60.refresh16_16);
  CHECK(s.modes[1].timing == dpuTiming(kTest1440p60) && s.modes[1].refresh == kTest1440p60.refresh16_16 && s.modes[2].timing.width == 1920);
  CHECK(s.modes[0].id == 1000 && s.modes[2].id == 1002);

  CHECK(r.run().empty());
  r.port(false);
  CHECK(r.run() == kDown);
  r.m.off();
  const unsigned quiet = r.m.transfers;
  CHECK(r.run().empty() && r.m.transfers == quiet);
}

void testWide()
{
  // DisplayID Type I 5120x2880 at 60 Hz, 967.33 MHz. The base block prefers 4K60.
  Block block{0x70, 0x12, 23, 3, 0, 3, 1, 20, 0xdc, 0x79, 1, 0x84, 0xff, 19, 103, 1, 23, 128, 95, 0,
              63, 11, 61, 0, 47, 0, 7, 0};
  checksum(block, 1, 28);
  Rig r;
  r.m.edid = makeEdid(kUhd60Rb, {block});
  r.port(true);
  CHECK(r.run() == kUp && r.m.shown.count == 1);
  r.port(true, false, 3);
  r.m.goodRate = kDpHbr2Khz;
  r.run();
  CHECK(r.out.link().rateKhz == kDpHbr2Khz && r.m.shown.count == 1);
  const auto uhd = r.m.shown.modes[0].timing;
  CHECK(uhd.width == 3840 && r.m.scanned == uhd);
  r.m.goodRate = kDpHbr3Khz;
  r.port(false);
  r.run();
  r.port(true, false, 3);
  CHECK((r.run() == Log{"hold", "power", "start 5120", "plugged"}));
  const auto wide = r.m.shown.modes[0].timing;
  CHECK(wide.width == 5120 && wide.height == 2880 && wide.pixelKhz == 967330);
  CHECK(r.m.shown.count == 2 && !r.m.shown.current && r.m.shown.modes[0].id == 1001);
  const auto bus = [&] { return r.m.reg(DpBlock::Dp, kP0 + kP0IntfConfig) & 0x10; };
  CHECK(r.m.scanned == wide && bus());
  CHECK(r.link(kLinkTotalHorVer) == (2942u << 16 | 5480) && r.link(kLinkActiveHorVer) == (2880u << 16 | 5120));
  CHECK(r.link(kLinkStart) == (14u << 16 | 336) && r.link(kLinkTu) == 0x2f && r.link(kLinkValidBoundary) == 0xa002b);
  CHECK(r.link(kLinkMvid) == 127555 && r.link(kLinkNvid) == 106809);
  CHECK(r.m.reg(DpBlock::DispCc, kCcDpPixel0Rcg + kRcgM) == 10100);
  CHECK(r.m.reg(DpBlock::DispCc, kCcDpPixel0Rcg + kRcgN) == (~18091u & 0xffff));
  CHECK(r.m.shown.modes[1].timing == uhd && r.m.shown.modes[1].id == 1000);
  r.d.mode = uhd;
  CHECK((r.run() == Log{"stop", "start 3840", "plugged"}) && r.m.scanned == uhd && r.m.shown.current == 1);
  CHECK(r.run().empty());
  r.d.mode = wide;
  r.run();
  CHECK(r.m.scanned == wide && !r.m.shown.current);
  r.awake = false;
  r.run();
  r.m.goodRate = kDpHbr2Khz;
  r.awake = true;
  r.run();
  CHECK(r.m.scanned == uhd && bus() && r.m.shown.count == 1 && r.m.shown.modes[0].id == 1000);
  r.awake = false;
  r.run();
  r.m.goodRate = kDpHbr3Khz;
  r.awake = true;
  r.run();
  CHECK(r.m.scanned == wide && bus() && r.m.shown.count == 2 && !r.m.shown.current);
  r.port(false);
  r.run();
  r.m.off();

  // The base prefers UHD. Its timing and all three UHD VICs remain selectable.
  block[11] &= 0x7f;
  checksum(block, 1, 28);
  r.m.edid = makeEdid(kUhd60Rb, {kCta, block});
  r.port(true, false, 3);
  r.run();
  CHECK(r.m.scanned == wide && r.m.shown.count == 6 && r.m.shown.modes[0].id == 1001);
  CHECK(r.m.shown.modes[1].id == 1000 && r.m.shown.modes[1].timing == uhd);
  for (unsigned i = 2; i < 6; ++i) {
    const auto &m = r.m.shown.modes[i];
    CHECK(m.id == 1000 + i && m.timing.width == (i == 2 ? 1920u : 3840u));
    r.d.mode = m.timing;
    r.run();
    CHECK(r.m.scanned == r.d.mode && r.m.shown.current == i);
  }
  r.d.mode = wide;
  r.run();
  CHECK(r.m.scanned == wide && !r.m.shown.current);
  r.port(false);
  r.run();
  r.m.off();

  // With an interlaced base timing, 5K is the first usable mode. Its front and back porches are both odd.
  ++block[16];
  checksum(block, 1, 28);
  auto interlaced = kHd60;
  interlaced[17] |= 0x80;
  r.m.edid = makeEdid(interlaced, {block});
  r.d.mode = {};
  r.port(true, false, 3);
  CHECK((r.run() == Log{"hold", "power", "start 5120", "plugged"}));
  CHECK(r.m.shown.count == 1 && r.m.scanned.width == 5120 && bus());
  CHECK(r.m.scanned.hfp == 25 && r.m.scanned.hbp == 239);
  r.port(false);
  r.run();
  r.m.off();
}

void testSidesAndLanes()
{
  Rig r;
  r.port(true, false, 3, 1);   // four lanes, turned over
  CHECK(r.run() == kUp && r.out.link().lanes == 4 && !r.usb3() && r.m.port.orientation == 1);
  CHECK(r.m.reg(DpBlock::Qmp, kComMode) == 2 && r.m.reg(DpBlock::Qmp, kQmpDpPhy + kDpPhyPdCtl) == 0x7d &&
        r.m.reg(DpBlock::Qmp, kQmpDpPhy + kDpPhyMode) == 0x4c);
  // Turned round and changed to two lanes between two passes: another plug.
  r.port(false, false, 3, 1);
  r.port(true, false, 4, 0);
  Log both = kDown;
  both.insert(both.end(), kUp.begin(), kUp.end());
  CHECK(r.run() == both && r.out.link().lanes == 2 && r.m.port.orientation == 0);
  // A cable that carries less: the next rate down, and the modes that fit it.
  r.port(false);
  r.run();
  r.m.goodRate = kDpHbr2Khz;
  r.port(true);
  CHECK((r.run() == Log{"hold", "power", "start 2560", "plugged"}) && r.out.link().rateKhz == kDpHbr2Khz && r.m.shown.count == 2);
}

void testModes()
{
  Rig r;
  r.port(true);
  r.run();
  r.d.mode = r.m.shown.modes[1].timing;
  CHECK((r.run() == Log{"stop", "start 2560", "plugged"}) && r.link(kLinkActiveHorVer) == (1440u << 16 | 2560));
  CHECK(r.link(kLinkTu) == 0x23 && r.link(kLinkValidBoundary) == 0x260011 && r.link(kLinkValidBoundary2) == 0x910021);
  CHECK(r.run().empty());
  // It outlives the display's sleep, which is no unplugging.
  r.d.on = false;
  CHECK((r.run() == Log{"stop", "power off", "release"}));
  r.m.off();
  CHECK(r.run().empty());
  r.d.on = true;
  CHECK((r.run() == Log{"hold", "power", "start 2560", "plugged"}) && r.m.shown.current == 1);
  // The system's sleep is the same; another display found on the way back is another plug.
  r.awake = false;
  r.run();
  r.m.off();
  r.m.edid = uhdMonitor(8);
  r.awake = true;
  CHECK((r.run() == Log{"hold", "power", "start 2560", "unplugged", "plugged"}) && r.m.shown.serial == 8 && r.m.shown.current == 1);
  // It does not outlive a plug.
  r.d.mode = {};
  r.port(false);
  r.run();
  r.port(true);
  CHECK(r.run() == kUp && !r.m.shown.current);
}

// What the wire makes of an EDID's later blocks.
void testBlocks()
{
  Rig r;
  r.m.edid = makeEdid(kHd60, {kCta, Block{2, 3, 4}, displayId()});   // the last in E-DDC's second segment
  r.port(true);
  CHECK(r.run().back() == "plugged" && r.m.scanned.pixelKhz == 241500 && r.m.shown.modes[0].id == 1001);
  r.port(false);
  r.run();
  r.m.edid = makeEdid(kUhd60Rb, {Block{2, 3, 5, 0, 0x5f}});   // a data block past its end
  r.port(true);
  CHECK(r.run() == kUp && r.m.shown.count == 1);
  r.port(false);
  r.run();
  r.m.edid = makeEdid(kUhd60Rb, {Block{2, 3, 6, 0, 0x41, 16}, Block{0x70, 0x12, 2, 3, 0, 0x7f}});   // the block before it still counts
  r.port(true);
  CHECK(r.run() == kUp && r.m.shown.count == 2);
  r.port(false);
  r.run();
  r.m.edid = makeEdid(kUhd60Rb, {Block{2, 3, 6, 0, 0x41, 16}, Block{0x70}, Block{0x70}, Block{0x70}, Block{0x70}});   // more than are read
  r.port(true);
  CHECK(r.run() == kUp && r.m.shown.count == 2);
}

// A dock that starts up: every word of the controller's but the sink's yes is followed by the same transfer.
void testAuxRetries()
{
  for (const uint32_t word : {kIntNackDefer, kIntNackDefer | kIntAuxDone, kIntAuxError, kIntTimeout, kIntWrongAddress}) {
    Rig r;
    r.m.faults.assign(31, word);
    r.port(true);
    CHECK(r.run() == kUp && r.m.faults.empty() && !r.out.source().auxErrors);
    r.m.faults.assign(32, word);
    uint8_t byte = 0;
    CHECK(r.out.auxRead(0x200, &byte, 1) != Aux::Ack && r.m.faults.empty());
    CHECK(r.out.source().auxErrors == 1 && r.out.source().auxFault.address == 0x200 && r.out.source().auxFault.interrupts == word);
  }
  Rig r;
  r.m.starting = 3;
  r.port(true);
  CHECK(r.run() == kUp && !r.m.starting);
  for (const uint32_t word : {kIntAuxError, kIntTimeout}) {   // the sink is past the bytes whose answer was lost
    uint8_t bytes[16];
    r.m.lostEdid = word;
    CHECK(r.out.readEdid(32, bytes, sizeof bytes) == Aux::Ack && !r.m.lostEdid);
    CHECK(std::equal(bytes, bytes + sizeof bytes, r.m.edid.begin() + 32));
  }
}

void testIrq()
{
  Rig r;
  r.port(true);
  r.run();
  r.port(true, true);
  CHECK(r.run().empty());
  r.m.linkLost = true;
  r.port(true, true);
  CHECK((r.run() == Log{"stop", "unplugged"}) && r.out.status() == Hotplug::TrainFailed);
  r.m.linkLost = false;
  r.port(true, true);
  CHECK((r.run() == Log{"start 3840", "plugged"}));

  Rig q;   // an adapter first, its display later
  q.m.caps[5] = 5;
  q.m.sinks = 0;
  q.port(true);
  CHECK((q.run() == Log{"hold", "power"}) && q.out.status() == Hotplug::NoSink);
  q.m.sinks = 1;
  q.port(true, true);
  CHECK((q.run() == Log{"start 3840", "plugged"}));
  q.m.sinks = 0;
  q.port(true, true);
  q.m.log.clear();
  q.port(false);
  CHECK(q.run() == kDown);
  q.m.off();
}

void testRefusals()
{
  Rig r;
  r.m.holdFails = true;
  r.port(true);
  CHECK(r.run() == Log{"hold"} && r.out.status() == Hotplug::Disconnected);
  r.m.off();
  r.m.holdFails = false;   // the DPU came after the display: the same plug
  CHECK(r.run() == kUp);
  r.awake = false;
  r.run();
  r.m.holdFails = true;
  r.awake = true;
  CHECK((r.run() == Log{"hold", "unplugged"}));
  r.m.holdFails = false;
  CHECK(r.run() == kUp);
  r.port(false);
  CHECK(r.run() == kDown);
  r.port(true);
  r.m.startFails = true;
  CHECK((r.run() == Log{"hold", "power", "start 3840"}) && r.out.status() == Hotplug::StreamFailed);
  r.port(false);
  CHECK((r.run() == Log{"power off", "release"}));
  r.m.off();
  r.m.silent = true;
  r.port(true);
  const uint64_t since = r.m.us;
  CHECK((r.run() == Log{"hold", "power", "power off", "release"}) && r.m.us - since < 5000000);
  r.m.off();
}

// However many interrupts wait, one look at the display answers them; HPD low goes before them.
void testIrqStorm()
{
  Rig r;
  r.port(true);
  CHECK(r.run() == kUp);
  for (unsigned turn = 0; turn < 3; ++turn) {
    const unsigned before = r.m.transfers;
    for (unsigned i = 0; i < 1024; ++i) r.port(true, true);
    CHECK(r.run().empty() && r.m.transfers == before + 1);
    CHECK(r.run().empty() && r.m.transfers == before + 1);
  }
  const unsigned before = r.m.transfers;
  for (unsigned i = 0; i < 1024; ++i) r.port(true, true);
  r.port(false, true);
  CHECK(r.run() == kDown && r.m.transfers == before);
  r.m.off();
  for (unsigned i = 0; i < 1024; ++i) r.port(false, true);
  CHECK(r.run().empty());

  // Out of lock: one new training, the same picture.
  r.port(true);
  CHECK(r.run() == kUp);
  const unsigned plls = r.m.plls;
  r.m.slipped = true;
  for (unsigned i = 0; i < 1024; ++i) r.port(true, true);
  CHECK((r.run() == Log{"stop", "start 3840", "plugged"}) && r.m.plls == plls + 1);
  CHECK(r.run().empty() && r.out.status() == Hotplug::Active);
}

void testTrainingUnplug()
{
  for (uint8_t pattern : {uint8_t(1), uint8_t(2)}) {
    Rig r;
    r.m.pullAt = pattern;
    r.port(true, false, 3);
    r.m.log.clear();
    r.pass();
    CHECK(r.m.stale && !r.m.pullAt && r.m.plls == 1);
    CHECK((r.m.log == Log{"hold", "power", "power off", "release"}));
    r.m.off();
    r.port(false, false, 3);
    CHECK(r.run().empty() && r.out.status() == Hotplug::Disconnected);
    r.port(true, false, 3);
    CHECK(r.run() == kUp && r.out.link().lanes == 4);
  }
}

// What a display offers, the lanes the port gives and the link the cable carries.
void testModeAdmission()
{
  Rig r;
  const auto streams = [&r](uint32_t rate, unsigned lanes, unsigned width, uint32_t khz, unsigned count) {
    CHECK(r.out.status() == Hotplug::Active && r.m.announced && r.m.scanning);
    CHECK(r.out.link().rateKhz == rate && r.out.link().lanes == lanes);
    CHECK(r.m.scanned.width == width && r.m.scanned.pixelKhz == khz);
    CHECK(r.m.shown.count == count);
  };
  const auto replug = [&r](uint8_t pin) {
    r.port(false, false, pin);
    r.run();
    r.m.off();
    r.port(true, false, pin);
    r.run();
  };
  r.m.edid = makeEdid(kUhd60, {kCta, displayId()});
  replug(3);
  streams(kDpHbr3Khz, 4, 3840, 594000, 5);   // the DTD and the VIC of UHD60 are one mode

  replug(4);   // 594 MHz is past two lanes: the first of the display's modes that fits
  streams(kDpHbr3Khz, 2, 2560, 241500, 4);
  CHECK(r.m.shown.modes[1].timing.pixelKhz == 148500);
  CHECK(r.m.shown.modes[2].refresh == 24u << 16);
  CHECK(r.m.shown.modes[3].timing.pixelKhz == 297000 && r.m.shown.modes[3].refresh == 30u << 16);

  r.m.goodLanes = 2;
  r.m.goodRate = kDpHbrKhz;
  unsigned plls = r.m.plls;
  replug(3);   // Linux's order: each rate on four lanes, then on two
  streams(kDpHbrKhz, 2, 1920, 148500, 1);
  CHECK(r.m.plls == plls + 7);

  r.m.goodRate = kDpHbr2Khz;
  r.m.edid = makeEdid(kUhd60, {displayId(1)});
  replug(4);
  streams(kDpHbr2Khz, 2, 2560, 241500, 1);

  r.m.edid = makeEdid(kUhd60);
  replug(4);
  CHECK(r.out.status() == Hotplug::NoMode && !r.m.announced);
  CHECK(!r.m.scanning);
  r.m.goodLanes = 4;
  r.m.edid = makeEdid(kHd60, {kCta, displayId(2)});
  replug(3);   // half of a tiled display
  CHECK(r.out.status() == Hotplug::NoMode && !r.m.announced);
}

void testSleepAndWake()
{
  for (const bool system : {false, true}) {
    Rig r;
    r.m.edid = makeEdid(kHd60, {kCta});
    r.port(true, false, 3);
    CHECK(r.run().back() == "plugged" && r.m.scanned.pixelKhz == 594000 && r.m.shown.modes[0].id == 1003);
    r.port(true, true, 3);   // goes unanswered
    (system ? r.awake : r.d.on) = false;
    const unsigned before = r.m.transfers;
    CHECK((r.run() == Log{"stop", "power off", "release"}) && r.m.announced);
    CHECK(r.m.transfers == before);
    r.m.off();
    const unsigned asleep = r.m.transfers;
    r.awake = false;
    CHECK(r.run().empty());
    r.d.on = true;           // the system still sleeps
    CHECK(r.run().empty() && r.m.transfers == asleep);

    r.m.edid = makeEdid(kUhd60, {displayId()});
    r.port(true, true, 4);   // another display on other pins, seen while asleep
    CHECK(r.run() == Log{"unplugged"});
    r.awake = true;
    CHECK((r.run() == Log{"hold", "power", "start 2560", "plugged"}));
    CHECK(r.out.link().lanes == 2 && r.m.shown.count == 1);
    r.port(false);
    CHECK(r.run() == kDown);
    r.m.off();
  }

  Rig r;   // a plug that came and went while the system slept
  r.awake = false;
  r.port(true);
  CHECK(r.run().empty());
  r.port(false);
  r.awake = true;
  CHECK(r.run().empty() && !r.m.transfers);

  r.port(true);
  CHECK(r.run() == kUp);
  r.d.on = false;
  r.run();
  r.m.edid[127] ^= 1;   // what was known of the display is not used again
  r.d.on = true;
  CHECK((r.run() == Log{"hold", "power", "unplugged"}));
  CHECK(r.out.status() == Hotplug::BadEdid && !r.m.announced);
}

// The PHY's clocks gone before the output is down: USB asleep first, or a power domain that never came up.
void testPhyUnclocked()
{
  for (const bool streaming : {true, false}) {
    Rig r;
    r.m.caps[5] = streaming ? 0 : 5;   // an adapter without a display: the PHY up for AUX alone
    r.m.sinks = streaming;
    r.port(true);
    r.run();
    r.m.usbSleeps();
    r.awake = false;
    CHECK(r.run() == (streaming ? Log{"stop", "power off", "release"} : Log{"power off", "release"}));
    r.m.off();
    r.m.sinks = 1;
    r.awake = true;
    CHECK(r.run() == kUp && r.out.status() == Hotplug::Active);
  }

  // The power tree's order, and the wake's either way.
  for (const bool usbFirst : {true, false}) {
    Rig r;
    r.port(true);
    CHECK(r.run() == kUp);
    r.awake = false;
    r.run();
    r.m.usbSleeps();
    r.m.off();
    if (usbFirst) r.m.usbWakes();
    r.awake = true;
    CHECK(r.run() == kUp);
    if (!usbFirst) r.m.usbWakes();
    r.port(true, true);
    CHECK(r.run().empty() && r.out.status() == Hotplug::Active);
  }

  Rig r;
  r.m.domainStuck = true;
  for (const uint32_t branch : {sm8750hw::kGccUsb3PhyAux, sm8750hw::kGccUsb3PhyComAux}) r.m.gcc(branch) = 1;   // as USB has them
  r.port(true);
  CHECK((r.run() == Log{"hold", "power", "power off", "release"}) && r.out.source().failure);
  r.m.off();
  r.m.domainStuck = false;
  r.port(false);
  r.port(true);
  CHECK(r.run() == kUp);
}

// The display and USB 3 on one PHY: neither's coming and going disturbs the other.
void testBesideUsb3()
{
  for (const uint8_t side : {0, 1})
    for (const bool usbFirst : {true, false}) {
      Rig r;
      auto usb3 = [&] { CHECK(r.m.combo.on(kPhyUsb3, false, side) && r.m.usb3Runs()); };
      if (usbFirst) usb3();
      r.port(true, false, 4, side);
      CHECK(r.run() == kUp && r.out.link().lanes == 2);
      if (!usbFirst) usb3();
      CHECK(r.m.resets == 1 && r.m.usb3Runs() && r.m.lock());
      if (usbFirst) {
        r.port(false, false, 4, side);
        CHECK(r.run() == kDown && r.m.usb3Runs());
        r.port(true, false, 4, side);
        CHECK(r.run() == kUp && r.m.usb3Runs() && r.m.resets == 1);
      }
      r.m.combo.off(kPhyUsb3);
      CHECK(!r.m.usb3Runs() && r.m.lock());
      r.port(true, true, 4, side);
      CHECK(r.run().empty() && r.out.status() == Hotplug::Active);
      r.port(false, false, 4, side);
      CHECK(r.run() == kDown);
      r.m.off();
    }

  Rig r;   // all four lanes, and a plug the other way round
  CHECK(r.m.combo.on(kPhyUsb3, false, false) && !r.m.combo.fits(true, false) && !r.m.combo.fits(false, true) && r.m.combo.fits(false, false));
  r.port(true, false, 3);
  CHECK((r.run() == Log{"hold", "power", "power off", "release"}) && r.m.usb3Runs() && r.m.resets == 1);
  r.m.combo.off(kPhyUsb3);
  r.port(false);
  r.port(true, false, 3);
  CHECK(r.run() == kUp && r.out.link().lanes == 4);
  CHECK(!r.m.combo.on(kPhyUsb3, false, false) && !r.m.combo.on(kPhyUsb3, true, false) && r.m.combo.failure && r.m.lock());

  Rig stuck;   // a USB 3 half that does not start leaves the display alone, and the next session tries again
  stuck.port(true);
  CHECK(stuck.run() == kUp);
  stuck.m.usb3Stuck = true;
  CHECK(!stuck.m.combo.on(kPhyUsb3, false, false) && stuck.m.combo.failure && stuck.m.lock() && stuck.m.resets == 1);
  stuck.m.usb3Stuck = false;
  CHECK(stuck.m.combo.on(kPhyUsb3, false, false) && stuck.m.usb3Runs() && stuck.m.lock());

  stuck.m.usbSleeps();   // nothing is written without the clocks, and the next user sets all of it up again
  stuck.m.combo.off(kPhyUsb3);
  stuck.awake = false;
  stuck.run();
  stuck.m.off();
  stuck.awake = true;
  CHECK(stuck.run() == kUp && stuck.m.resets == 2);
}

// The plug pulled at every AUX transfer of a bring-up: the rest is cut short and all of it ends.
void testPulled()
{
  Rig whole;
  whole.port(true);
  whole.run();
  const unsigned total = whole.m.transfers;
  CHECK(total > 20);
  for (unsigned at = 1; at <= total; ++at) {
    Rig r;
    r.port(true);
    r.m.dropAt = at;
    r.m.log.clear();
    r.pass();
    CHECK(r.m.stale && r.m.transfers <= at + 1);
    r.m.stale = false;
    r.port(false);
    r.pass();
    r.m.off();
    CHECK(!r.m.announced);
    r.m.dropAt = ~0u;
    r.port(true);
    CHECK(r.run() == kUp);
  }
}

// CTA blocks of monitors: a Dell U2719D's lists its audio formats, an Acer (ACR053E) sets the bit for basic audio alone, and a Dell
// P3424WE has no sound.
constexpr Block kAudioFormats{
  0x02, 0x03, 0x1c, 0xf1, 0x4f, 0x90, 0x05, 0x04, 0x03, 0x02, 0x07, 0x16, 0x01, 0x06, 0x11, 0x12, 0x15, 0x13, 0x14, 0x1f, 0x23, 0x09, 0x7f, 0x07, 0x83,
  0x01, 0x00, 0x00, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1e, 0x7e, 0x39, 0x00, 0xa0,
  0x80, 0x38, 0x1f, 0x40, 0x30, 0x20, 0x3a, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1a, 0x01, 0x1d, 0x00, 0x72, 0x51, 0xd0, 0x1e, 0x20, 0x6e, 0x28, 0x55,
  0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1e, 0xbf, 0x16, 0x00, 0xa0, 0x80, 0x38, 0x13, 0x40, 0x30, 0x20, 0x3a, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1a};
constexpr Block kBasicAudio{
  0x02, 0x03, 0x21, 0xf2, 0x4d, 0x9f, 0x90, 0x14, 0x13, 0x12, 0x1e, 0x16, 0x01, 0x04, 0x05, 0x07, 0x03, 0x0e, 0x83, 0x01, 0x00, 0x00, 0x67, 0x03, 0x0c,
  0x00, 0x10, 0x00, 0x38, 0x2d, 0xe2, 0x00, 0x4f, 0x02, 0x3a, 0x80, 0xd0, 0x72, 0x38, 0x2d, 0x40, 0x10, 0x2c, 0x45, 0x80, 0x09, 0x25, 0x21, 0x00, 0x00,
  0x1e, 0x01, 0x1d, 0x80, 0xd0, 0x72, 0x1c, 0x16, 0x20, 0x10, 0x2c, 0x25, 0x00, 0x09, 0x25, 0x21, 0x00, 0x00, 0x9e, 0x01, 0x1d, 0x00, 0xbc, 0x52, 0xd0,
  0x1e, 0x20, 0xb8, 0x28, 0x55, 0x40, 0x09, 0x25, 0x21, 0x00, 0x00, 0x1e, 0x8c, 0x0a, 0xd0, 0x90, 0x20, 0x40, 0x31, 0x20, 0x0c, 0x40, 0x55, 0x00, 0x09,
  0x25, 0x21, 0x00, 0x00, 0x9e, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0x00, 0x09, 0x25, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00,
  0x1e, 0x1e};
constexpr Block kNoAudio{
  0x02, 0x03, 0x13, 0xb1, 0x4b, 0x90, 0x03, 0x01, 0x12, 0x1f, 0x4b, 0x4c, 0x02, 0x04, 0x13, 0x45, 0xe2, 0x00, 0x6a, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38,
  0x2d, 0x40, 0x58, 0x2c, 0x45, 0x00, 0x20, 0x4f, 0x31, 0x00, 0x00, 0x1e, 0x7e, 0x48, 0x00, 0xe0, 0xa0, 0x38, 0x1f, 0x40, 0x40, 0x40, 0x3a, 0x00, 0x20,
  0x4f, 0x31, 0x00, 0x00, 0x1a, 0x56, 0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0x00, 0x20, 0x4f, 0x31, 0x00, 0x00, 0x1a, 0x3c, 0x41,
  0xb8, 0xa0, 0x60, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x3a, 0x00, 0x20, 0x4f, 0x31, 0x00, 0x00, 0x1a};

Log operator+(Log a, const Log &b)
{
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

void testSound()
{
  const Log up{"hold", "power", "start 2560", "plugged", "sound ready"};
  Rig r;
  r.m.edid = makeEdid(kQhd60, {kBasicAudio});
  r.port(true);
  CHECK(r.run() == up && r.m.shown.audio);
  r.port(false);
  CHECK(r.run() == Log{"sound none"} + kDown);
  r.m.edid = makeEdid(kQhd60, {kNoAudio});
  r.port(true);
  CHECK((r.run() == Log{"hold", "power", "start 2560", "plugged"}) && !r.m.shown.audio);
  r.m.soundAskedFor = true;
  CHECK(r.run().empty() && !r.link(kLinkAudioConfig));   // no one's to ask for
  r.m.soundAskedFor = false;
  r.port(false);
  CHECK(r.run() == kDown);
  r.m.edid = makeEdid(kQhd60, {kAudioFormats});
  r.port(true);
  CHECK(r.run() == up && r.m.shown.audio);

  // msm_dp_audio_prepare's writes for two channels on two HBR3 lanes, over what the registers hold.
  r.m.reg(DpBlock::Dp, kLink + kLinkSdpConfig2) = 7;
  r.m.reg(DpBlock::Dp, kLink + kLinkLevels) = 0x1ff3;
  r.m.linkWrites.clear();
  CHECK(r.run().empty() && r.m.linkWrites.empty());
  r.m.soundAskedFor = true;
  CHECK(r.run() == Log{"sound on"});
  const std::vector<std::pair<uint32_t, uint32_t>> linux{
    {0x228, 0x100066}, {0x22c, 4}, {0x240, 0xce020000}, {0x244, 0x67010000}, {0x230, 0x67010000}, {0x234, 0x33443517}, {0x2a8, 0x84840000},
    {0x2ac, 0x3344d71b}, {0x278, 0xd8050000}, {0x27c, 0x4b0f}, {0x290, 0x71060000}, {0x294, 0x4b0f}, {0x210, 0x80004130}, {0x44, 0xfe8}, {0x200, 1}};
  CHECK(r.m.linkWrites == linux && r.run().empty());
  r.m.soundAskedFor = false;
  CHECK(r.run() == Log{"sound ready"} && r.m.linkWrites.back() == (std::pair<uint32_t, uint32_t>{0x200, 0}));

  // Whatever takes the stream down waits for the sound first, and has it asked for again after.
  const auto play = [&r] {
    r.m.soundAskedFor = true;
    CHECK(r.run() == Log{"sound on"} && r.link(kLinkAudioConfig) == 1);
  };
  play();
  r.d.mode = r.m.shown.modes[1].timing;
  CHECK((r.run() == Log{"sound silent", "stop", "start 1920", "plugged", "sound ready"}));
  play();
  r.m.slipped = true;
  r.port(true, true);
  CHECK((r.run() == Log{"sound silent", "stop", "start 1920", "plugged", "sound ready"}));
  for (bool *awake : {&r.d.on, &r.awake}) {
    play();
    *awake = false;
    CHECK((r.run() == Log{"sound silent", "stop", "power off", "release"}));
    r.m.off();
    *awake = true;
    CHECK((r.run() == Log{"hold", "power", "start 1920", "plugged", "sound ready"}));
  }
  play();
  r.port(false);
  CHECK(r.run() == Log{"sound none"} + kDown);
  r.m.off();
  r.d.mode = {};

  // Four lanes of HBR2; another display found after a sleep; a driver of the sound that comes late.
  r.m.goodRate = kDpHbr2Khz;
  r.port(true, false, 3);
  CHECK(r.run() == up);
  play();
  CHECK(r.link(kLinkAudioAcr) == 0x80004120 && (r.link(kLinkLevels) & 0x1f) == 5);
  r.d.on = false;
  r.run();
  r.m.edid = makeEdid(kQhd60, {kNoAudio});
  r.d.on = true;
  CHECK((r.run() == Log{"hold", "power", "start 2560", "sound none", "unplugged", "plugged"}));
  r.port(false, false, 3);
  r.run();
  r.m.edid = makeEdid(kQhd60, {kAudioFormats});
  r.port(true, false, 3);
  CHECK(r.run() == up);
  r.m.heard = kSm8750DpSoundNone;
  r.out.soundClientChanged();
  CHECK(r.run() == Log{"sound ready"});
}

void testOpenLink()
{
  for (const DpExternalTiming *timing : {&kTest1440p60, &kTest2160p60}) {
    Rig r;
    r.out.test = timing;
    CHECK((r.run() == Log{"hold", "power", "start " + std::to_string(timing->horizontal.active), "plugged", "sound ready"}));
    CHECK(!r.m.transfers && r.m.scanned == dpuTiming(*timing) && r.m.shown.count == 1 && r.out.status() == Hotplug::Active);
    CHECK(r.run().empty());
    r.d.on = false;
    CHECK((r.run() == Log{"sound silent", "stop", "power off", "release"}));
    r.m.off();
    r.d.on = true;
    CHECK(r.run().size() == 5);
  }
}

}  // namespace

int main()
{
  testPlug();
  testWide();
  testSidesAndLanes();
  testModes();
  testBlocks();
  testAuxRetries();
  testIrq();
  testRefusals();
  testIrqStorm();
  testTrainingUnplug();
  testModeAdmission();
  testSleepAndWake();
  testPhyUnclocked();
  testBesideUsb3();
  testPulled();
  testSound();
  testOpenLink();
  std::puts("Sm8750Dp D6 handoff host tests: passed");
}
