// SPDX-License-Identifier: GPL-2.0-only
// The SM8750 DisplayPort source: the QMP combo PHY's DisplayPort half, DISPCC's DPTX0 clocks and the controller's AUX, link and
// stream blocks. Registers, order and bounds are Linux's (drivers/gpu/drm/msm/dp/dp_ctrl.c, dp_aux.c, dp_panel.c and
// drivers/phy/qualcomm/phy-qcom-qmp-combo.c with sm8750_usb3dpphy_cfg, in yzddmr6/linux-sm8750@erhai-v1.0.2); its first form is
// hvp4cjj6yj's DpBridge. The controller's interrupts stay masked: their status bits latch without, and every wait here is bounded.
// Copyright (c) 2012-2020, The Linux Foundation. All rights reserved.
// Copyright (c) 2026 hvp4cjj6yj
#pragma once
#include "DpExternalModes.h"
#include "DpQmpPhy.h"
#include "DpStreamMath.h"

namespace sm8750dp {

enum class DpBlock : uint8_t { DispCc, Qmp, Dp };   // 0xaf00000, 0x88e8000, 0xaf54000

// dispcc-sm8750.c, its parent maps 8 and 5.
constexpr uint32_t kClkEnable = 1u << 0, kClkOff = 1u << 31;
constexpr uint32_t kRcgUpdate = 1u << 0, kRcgSource = 7u << 8, kRcgMode = 3u << 12, kRcgDivider = 0x1f, kRcgDualEdge = 2u << 12;
constexpr uint32_t kRcgPhyLink = 1u << 8, kRcgPhyVcoDiv = 2u << 8;
// The controller's blocks and the words DpHw.h does not name (dp_reg.h).
constexpr uint32_t kAux = 0x200, kLink = 0x1000, kP0 = 0x2000;
constexpr uint32_t kAuxPhyIntClear = 0x4c, kAuxPhyIntStatus = 0xbc;
constexpr uint32_t kAuxI2c = 1u << 8, kAuxGo = 1u << 9, kAuxNoAddress = 1u << 10, kAuxNoStop = 1u << 11;
constexpr uint32_t kAuxIndexWrite = 1u << 31, kAuxDataRead = 1u << 0;
constexpr uint32_t kIntAuxDone = 1u << 3, kIntWrongAddress = 1u << 6, kIntTimeout = 1u << 9, kIntNackDefer = 1u << 12,
                   kIntI2cNack = 1u << 18, kIntI2cDefer = 1u << 21, kIntAuxError = 1u << 27, kIntAux = 0x09249248;
constexpr uint32_t kIntReadyForVideo = 1u << 0, kIntIdleSent = 1u << 3, kIntVideo = 0x249;
constexpr uint32_t kMainlinkEnable = 1u << 0, kMainlinkReset = 1u << 1, kMainlinkPeripheralFlush = 3u << 23, kMainlinkFbBoundary = 1u << 25;
constexpr uint32_t kStateSendVideo = 1u << 7, kStatePushIdle = 1u << 8;
constexpr uint32_t kConfigVideo = 0x4107;   // LSCLK a quarter of the link clock, 8 bpc, progressive, static M, synchronous clock
constexpr uint32_t kConfigEnhanced = 1u << 6;
constexpr uint32_t kLinkMvid = 0x10, kLinkNvid = 0x18, kLinkStart = 0x20, kLinkSync = 0x24, kLinkValidBoundary = 0x30,
                   kLinkValidBoundary2 = 0x34;
constexpr uint32_t kMiscDepth = 7u << 5, kMisc8BitSynchronous = 0x21;
// Sound (dp_reg.h MMSS_DP_AUDIO_*, MMSS_DP_SDP_CFG*).
constexpr uint32_t kLinkAudioConfig = 0x200, kLinkAudioStatus = 0x204, kLinkAudioAcr = 0x210, kLinkSdpConfig = 0x228, kLinkSdpConfig2 = 0x22c;
constexpr uint32_t kAudioEnable = 1u << 0, kSdpAudio = 1u << 1 | 1u << 2 | 1u << 5 | 1u << 6 | 1u << 20, kSdpFromRegisters = 3u;
constexpr uint32_t kLevelsKept = 0xfe0;
// dp_audio.c msm_dp_audio_setup_sdp for two channels: stream, time stamp, infoframe, copy management and ISRC.
struct DpSdp {
  uint32_t offset;
  uint8_t header[4];
};
constexpr DpSdp kAudioSdps[] = {
  {0x240, {0, 0x02, 0, 1}}, {0x230, {0, 0x01, 0x17, 0x44}}, {0x2a8, {0, 0x84, 0x1b, 0x44}}, {0x278, {0, 0x05, 0x0f, 0}}, {0x290, {0, 0x06, 0x0f, 0}},
};
constexpr uint32_t kP0DscDto = 0x7c, kP0WideBus = 1u << 4;
// The PHY's words neither DpHw.h nor the tables name.
constexpr uint32_t kSerdesBiasEn = 0xdc, kSerdesResetSm = 0x118, kPhyAuxIntMask = 0x54, kPhyLaneCtl01 = 0x78, kPhyLaneCtl23 = 0x9c;
constexpr uint32_t kQmpDpTx[] = {kQmpDpTxA, kQmpDpTxB}, kTxEmphasis = 0x0c, kTxDrive = 0x14, kTxBias = 0x54, kTxHighZ = 0x58, kTxPolarity = 0x5c;
constexpr unsigned kAuxTries = 32, kAuxRetryUs = 500;   // drm_dp_helper.c drm_dp_dpcd_access, AUX_RETRY_INTERVAL

// DisplayPort's parity of one header byte, a nibble at a time (dp_utils.c msm_dp_utils_calculate_parity).
constexpr uint8_t dpSdpParity(uint8_t byte)
{
  unsigned x0 = 0, x1 = 0;
  for (unsigned shift = 0; shift < 8; shift += 4) {
    const unsigned c = (byte >> shift & 15) ^ x1, top = c >> 3;
    x1 = x0 ^ ((c ^ c << 1 ^ top * 3) & 15);
    x0 = (c << 1 & 15) ^ top * 3;
  }
  return uint8_t(x1 | x0 << 4);
}

// Hw supplies rd(DpBlock, offset), wr(DpBlock, offset, value), delayUs(us), sleepMs(ms), phy(on, lanes, reverse), the PHY its DP half
// can run on (sm8750_port_phy), and wanted(): false once the sink this works for is gone, which ends AUX retries.
template <class Hw>
class DpSource {
 public:
  explicit DpSource(Hw &hw) : hw_(hw) {}
  DpSource(const DpSource &) = delete;
  DpSource &operator=(const DpSource &) = delete;

  uint32_t auxTransfers = 0, auxErrors = 0;
  struct { uint32_t address, interrupts; } auxFault = {};   // the last transfer on this connection that never succeeded; 0: no answer at all
  const char *failure = nullptr;   // the last step that did not finish

  // With MDSS up: the clocks and the PHY AUX needs. lanes: the connector's for the display, 4, or 2 beside USB 3's.
  bool open(uint8_t lanes, bool reverse)
  {
    lanes_ = lanes;
    reverse_ = reverse;
    auxFault = {};
    failure = nullptr;
    wr(DpBlock::DispCc, kCcDpAuxRcg + kRcgCfg, 0);   // the crystal
    if (!rcgUpdate(kCcDpAuxRcg) || !clockOn(kCcDpAux)) return fail("AUX clock");
    open_ = true;
    return phyOn();
  }

  // After linkOff().
  void close()
  {
    if (!open_) return;
    wr(DpBlock::Dp, kAux + kAuxCtrl, rd(DpBlock::Dp, kAux + kAuxCtrl) & ~1u);
    phyOff();
    clockOff(kCcDpAux);
    open_ = false;
  }

  // ------------------------------------------------------------------------------------------------------------------ AUX
  DpAuxStatus auxRead(uint32_t address, uint8_t *bytes, size_t size) { return transfer(true, true, address, bytes, size); }
  DpAuxStatus auxWrite(uint32_t address, const uint8_t *bytes, size_t size)
  {
    return transfer(true, false, address, const_cast<uint8_t *>(bytes), size);
  }
  // E-DDC: the segment, the offset, then the bytes; a sink that loses its place between two reads is told again every time, and one
  // whose answer was lost is past those bytes.
  DpAuxStatus readEdid(size_t offset, uint8_t *bytes, size_t size)
  {
    uint8_t segment = uint8_t(offset >> 8), start = uint8_t(offset);
    for (unsigned i = 0;; ++i) {
      DpAuxStatus status = segment ? transfer(false, false, 0x30, &segment, 1) : DpAuxStatus::Ack;
      if (status == DpAuxStatus::Ack) status = transfer(false, false, 0x50, &start, 1);
      if (status != DpAuxStatus::Ack) return status;
      status = transfer(false, true, 0x50, bytes, size);
      if (!lost(status) || i == kAuxTries || !hw_.wanted()) return status;
    }
  }
  void delayUs(unsigned us) { hw_.delayUs(us); }

  // ----------------------------------------------------------------------------------------------------------------- link
  bool setPhy(uint32_t rateKhz, unsigned lanes, bool enhanced, unsigned swing, unsigned preemphasis)
  {
    DpQmpPhySettings settings;
    if (!lookupDpQmpPhy(rateKhz, {swing, preemphasis}, settings)) return fail("PHY settings");
    if (linkOn_ && link_.rateKhz == rateKhz && link_.lanes == lanes) {
      drive(settings);
      return true;
    }
    if (linkOn_) {   // msm_dp_ctrl_reinitialize_mainlink
      mainlinkOff();
      linkClocksOff();
      wr(DpBlock::Qmp, kQmpDpPhy + kDpPhyPdCtl, kPdPoweredOff);
      hw_.sleepMs(20);
    }
    link_ = {rateKhz, lanes};
    if (!phyLink(settings) || !linkClocksOn()) return false;

    // msm_dp_ctrl_mainlink_enable, then msm_dp_ctrl_config_ctrl_link.
    uint32_t main = rd(DpBlock::Dp, kLink + kLinkMainlinkCtrl) & ~(kMainlinkReset | kMainlinkEnable);
    wr(DpBlock::Dp, kLink + kLinkMainlinkCtrl, main);
    wr(DpBlock::Dp, kLink + kLinkMainlinkCtrl, main | kMainlinkReset);
    wr(DpBlock::Dp, kLink + kLinkMainlinkCtrl, main);
    wr(DpBlock::Dp, kLink + kLinkMainlinkCtrl, main | kMainlinkEnable | kMainlinkFbBoundary);
    wr(DpBlock::Dp, kLink + kLinkConfigCtrl, kConfigVideo | (lanes - 1) << 4 | (enhanced ? kConfigEnhanced : 0));
    wr(DpBlock::Dp, kLink + kLinkStateCtrl, 0);
    return true;
  }

  void setPattern(DpTrainingPattern pattern)
  {
    wr(DpBlock::Dp, kLink + kLinkStateCtrl, 0);
    if (pattern == DpTrainingPattern::Disabled) return;
    const uint32_t bit = 1u << (unsigned(pattern) - 1);
    wr(DpBlock::Dp, kLink + kLinkStateCtrl, bit);
    if (!poll(DpBlock::Dp, kLink + kLinkMainlinkReady, bit << 3, bit << 3, 10, 1000)) fail("training pattern");
  }

  // --------------------------------------------------------------------------------------------------------------- stream
  // msm_dp_ctrl_on_stream: the pixel clock runs and the link is ready for the DPU's pixels when it returns.
  bool videoOn(DpLink link, const DpExternalTiming &t)
  {
    const auto &h = t.horizontal, &v = t.vertical;
    const uint32_t pixelKhz = t.pixelHz / 1000;
    // dp_ctrl.c: only the clock between INTF0 and DP is divided. MSA and TU describe the full stream.
    const bool wide = dpuTiming(t).wideBus();
    const DpFraction clock = dpPixelFraction(pixelKhz, vcoDivKhz_);
    if (!pixelClockOn(wide ? dpPixelFraction(pixelKhz / 2, vcoDivKhz_) : clock)) return fail("pixel clock");
    wr(DpBlock::Dp, kLink + kLinkLaneMap, 0xe4);
    wr(DpBlock::Dp, kLink + kLinkMainlinkCtrl, rd(DpBlock::Dp, kLink + kLinkMainlinkCtrl) | kMainlinkPeripheralFlush);
    wr(DpBlock::Dp, kLink + kLinkMisc, (rd(DpBlock::Dp, kLink + kLinkMisc) & ~kMiscDepth) | kMisc8BitSynchronous);
    wr(DpBlock::Dp, kLink + kLinkTotalHorVer, uint32_t(v.total) << 16 | h.total);
    wr(DpBlock::Dp, kLink + kLinkStart, uint32_t(v.syncWidth + v.backPorch) << 16 | uint32_t(h.syncWidth + h.backPorch));
    wr(DpBlock::Dp, kLink + kLinkSync, (v.positiveSync ? 0 : 1u << 31) | uint32_t(v.syncWidth) << 16 |
                                           (h.positiveSync ? 0 : 1u << 15) | h.syncWidth);
    wr(DpBlock::Dp, kLink + kLinkActiveHorVer, uint32_t(v.active) << 16 | h.active);
    const uint32_t config = rd(DpBlock::Dp, kP0 + kP0IntfConfig);
    wr(DpBlock::Dp, kP0 + kP0IntfConfig, wide ? config | kP0WideBus : config & ~kP0WideBus);
    const DpMvidNvid ratio = dpMvidNvid(clock, link.rateKhz);
    wr(DpBlock::Dp, kLink + kLinkMvid, ratio.m);
    wr(DpBlock::Dp, kLink + kLinkNvid, ratio.n);
    wr(DpBlock::Dp, kP0 + kP0DscDto, 0);
    const DpTransferUnit unit = dpTransferUnit(pixelKhz, h.active, h.total - h.active, link.rateKhz, link.lanes);
    wr(DpBlock::Dp, kLink + kLinkValidBoundary, unit.validBoundary);
    wr(DpBlock::Dp, kLink + kLinkTu, unit.tu);
    wr(DpBlock::Dp, kLink + kLinkValidBoundary2, unit.validBoundary2);
    ackVideo();
    wr(DpBlock::Dp, kLink + kLinkStateCtrl, kStateSendVideo);
    bool ready = false;
    for (unsigned ms = 0; ms < 500 && !ready; ++ms) {   // WAIT_FOR_VIDEO_READY_TIMEOUT_JIFFIES
      ready = (rd(DpBlock::Dp, kAhbIntrStatus2) & kIntReadyForVideo) || (rd(DpBlock::Dp, kLink + kLinkMainlinkReady) & 1);
      if (!ready) hw_.sleepMs(1);
    }
    ackVideo();
    return ready || fail("ready for video");
  }
  // msm_dp_audio_prepare, while the stream runs.
  void audioOn()
  {
    if (audioOn_) return;
    wr(DpBlock::Dp, kLink + kLinkSdpConfig, rd(DpBlock::Dp, kLink + kLinkSdpConfig) | kSdpAudio);
    wr(DpBlock::Dp, kLink + kLinkSdpConfig2, rd(DpBlock::Dp, kLink + kLinkSdpConfig2) & ~kSdpFromRegisters);
    for (const DpSdp &s : kAudioSdps)
      for (unsigned i = 0; i < 4; i += 2)
        wr(DpBlock::Dp, kLink + s.offset + 2 * i, s.header[i] | uint32_t(dpSdpParity(s.header[i])) << 8 | uint32_t(s.header[i + 1]) << 16 |
                                                      uint32_t(dpSdpParity(s.header[i + 1])) << 24);
    const uint32_t rate = link_.rateKhz == kDpHbr3Khz ? 3 : link_.rateKhz == kDpHbr2Khz ? 2 : link_.rateKhz == kDpHbrKhz ? 1 : 0;
    wr(DpBlock::Dp, kLink + kLinkAudioAcr, 1u << 31 | 1u << 14 | 1u << 8 | rate << 4);
    const uint32_t safeToExit = link_.lanes == 4 ? 5 : link_.lanes == 2 ? 8 : 14;
    wr(DpBlock::Dp, kLink + kLinkLevels, (rd(DpBlock::Dp, kLink + kLinkLevels) & kLevelsKept) | safeToExit);
    wr(DpBlock::Dp, kLink + kLinkAudioConfig, rd(DpBlock::Dp, kLink + kLinkAudioConfig) | kAudioEnable);
    audioOn_ = true;
  }
  void audioOff()
  {
    if (audioOn_) wr(DpBlock::Dp, kLink + kLinkAudioConfig, rd(DpBlock::Dp, kLink + kLinkAudioConfig) & ~kAudioEnable);
    audioOn_ = false;
  }
  // msm_dp_ctrl_push_idle, while the DPU still sends.
  void videoIdle()
  {
    if (!pixelOn_) return;
    ackVideo();
    wr(DpBlock::Dp, kLink + kLinkStateCtrl, kStatePushIdle);
    poll(DpBlock::Dp, kAhbIntrStatus2, kIntIdleSent, kIntIdleSent, 30, 1000);   // IDLE_PATTERN_COMPLETION_TIMEOUT_JIFFIES
    ackVideo();
  }
  // Once the DPU has stopped.
  void videoOff()
  {
    if (pixelOn_) clockOff(kCcDpPixel0);
    pixelOn_ = false;
  }
  // msm_dp_ctrl_off_link. The next AUX transfer brings the PHY back up.
  void linkOff()
  {
    videoOff();
    if (!linkOn_) return;
    mainlinkOff();
    controllerReset();
    linkClocksOff();
    phyOff();
  }

 private:
  Hw &hw_;
  uint32_t interrupts_ = 0;   // the last transfer's
  uint8_t lanes_ = 0;
  bool reverse_ = false, open_ = false, auxOn_ = false, linkOn_ = false, pixelOn_ = false, audioOn_ = false;
  DpLink link_{};
  uint32_t vcoDivKhz_ = 0;

  uint32_t rd(DpBlock block, uint32_t offset) { return hw_.rd(block, offset); }
  void wr(DpBlock block, uint32_t offset, uint32_t value) { hw_.wr(block, offset, value); }
  bool fail(const char *step)
  {
    failure = step;
    return false;
  }
  bool poll(DpBlock block, uint32_t offset, uint32_t mask, uint32_t value, unsigned tries, uint32_t us)
  {
    for (unsigned i = 0;; ++i) {
      if ((rd(block, offset) & mask) == value) return true;
      if (i == tries) return false;
      hw_.delayUs(us);
    }
  }

  // ------------------------------------------------------------------------------------------------- clocks and the domain
  bool rcgUpdate(uint32_t rcg)
  {
    wr(DpBlock::DispCc, rcg, rd(DpBlock::DispCc, rcg) | kRcgUpdate);
    return poll(DpBlock::DispCc, rcg, kRcgUpdate, 0, 500, 1);   // clk-rcg2.c update_config
  }
  bool clockOn(uint32_t branch)
  {
    wr(DpBlock::DispCc, branch, rd(DpBlock::DispCc, branch) | kClkEnable);
    return poll(DpBlock::DispCc, branch, kClkOff, 0, 200, 1);   // clk-branch.c clk_branch_wait
  }
  void clockOff(uint32_t branch) { wr(DpBlock::DispCc, branch, rd(DpBlock::DispCc, branch) & ~kClkEnable); }
  bool linkClocksOn()
  {
    wr(DpBlock::DispCc, kCcDpLinkRcg + kRcgCfg,
       (rd(DpBlock::DispCc, kCcDpLinkRcg + kRcgCfg) & ~(kRcgSource | kRcgMode | kRcgDivider)) | kRcgPhyLink | 1);   // undivided
    linkOn_ = true;
    return (rcgUpdate(kCcDpLinkRcg) && clockOn(kCcDpLink) && clockOn(kCcDpLinkIntf)) || fail("link clock");
  }
  void mainlinkOff() { wr(DpBlock::Dp, kLink + kLinkMainlinkCtrl, rd(DpBlock::Dp, kLink + kLinkMainlinkCtrl) & ~kMainlinkEnable); }
  void linkClocksOff()
  {
    clockOff(kCcDpLinkIntf);
    clockOff(kCcDpLink);
    linkOn_ = false;
  }
  // clk_rcg2_dp_set_rate with clk_rcg2_configure's M, N and D.
  bool pixelClockOn(DpFraction f)
  {
    if (!f.m || !f.n || f.m > f.n) return false;
    const bool divided = f.m != f.n;
    if (divided) {
      const uint32_t twice = 2 * (f.n - f.m), d = f.n > twice ? (twice > f.m ? twice : f.m) : f.n;
      wr(DpBlock::DispCc, kCcDpPixel0Rcg + kRcgM, f.m);
      wr(DpBlock::DispCc, kCcDpPixel0Rcg + kRcgN, ~(f.n - f.m) & 0xffff);
      wr(DpBlock::DispCc, kCcDpPixel0Rcg + kRcgD, ~d & 0xffff);
    }
    wr(DpBlock::DispCc, kCcDpPixel0Rcg + kRcgCfg, (rd(DpBlock::DispCc, kCcDpPixel0Rcg + kRcgCfg) & ~(kRcgSource | kRcgMode)) |
                                                      kRcgPhyVcoDiv | (divided ? kRcgDualEdge : 0));
    pixelOn_ = true;
    return rcgUpdate(kCcDpPixel0Rcg) && clockOn(kCcDpPixel0);
  }

  // ------------------------------------------------------------------------------------------------------------ controller
  void controllerReset()
  {
    const uint32_t reset = rd(DpBlock::Dp, kAhbSwReset);
    wr(DpBlock::Dp, kAhbSwReset, reset | 1);
    hw_.delayUs(1000);
    wr(DpBlock::Dp, kAhbSwReset, reset & ~1u);
  }
  // A status bit is acknowledged one bit up; the enable bit another one up stays clear.
  void ackVideo() { wr(DpBlock::Dp, kAhbIntrStatus2, (rd(DpBlock::Dp, kAhbIntrStatus2) & kIntVideo) << 1); }

  // Without a whole answer nobody knows whether the sink served the bytes.
  static bool lost(DpAuxStatus status)
  {
    return status == DpAuxStatus::IoError || status == DpAuxStatus::ShortTransfer || status == DpAuxStatus::Timeout;
  }
  // Whatever went wrong, the same again, as drm_dp_dpcd_access does: the controller has one bit for a sink's no and its not yet, and a
  // dock that starts up answers late or garbled. An I2C read that was lost starts over at its offset instead.
  DpAuxStatus transfer(bool native, bool read, uint32_t address, uint8_t *bytes, size_t size)
  {
    if (!open_ || !size || size > 16) return DpAuxStatus::IoError;
    DpAuxStatus status = DpAuxStatus::Nack;
    for (unsigned i = 0; status != DpAuxStatus::Ack && i < kAuxTries && hw_.wanted(); ++i) {
      if (i && !native && read && lost(status)) break;
      if (i) hw_.delayUs(kAuxRetryUs);
      if (!auxOn_ && !phyOn()) return DpAuxStatus::IoError;
      status = transferOnce(native, read, address, bytes, size);
      ++auxTransfers;
    }
    if (status != DpAuxStatus::Ack) {
      ++auxErrors;
      auxFault = {address, interrupts_};
    }
    return status;
  }
  // msm_dp_aux_transfer and msm_dp_aux_isr.
  DpAuxStatus transferOnce(bool native, bool read, uint32_t address, uint8_t *bytes, size_t size)
  {
    const uint32_t stale = rd(DpBlock::Dp, kAhbIntrStatus) & kIntAux;
    if (stale) wr(DpBlock::Dp, kAhbIntrStatus, stale << 1);
    const uint8_t header[4] = {uint8_t((address >> 16 & 0xf) | (read ? 0x10 : 0)), uint8_t(address >> 8), uint8_t(address), uint8_t(size - 1)};
    for (size_t i = 0; i < 4 + (read ? 0 : size); ++i)
      wr(DpBlock::Dp, kAux + kAuxDataNeverRead, uint32_t(i < 4 ? header[i] : bytes[i - 4]) << 8 | (i ? 0 : kAuxIndexWrite));
    wr(DpBlock::Dp, kAux + kAuxTransCtrl, 0);
    clearPhyInterrupts();
    wr(DpBlock::Dp, kAux + kAuxTransCtrl, kAuxGo | (native ? 0 : kAuxI2c | kAuxNoAddress | (read ? 0 : kAuxNoStop)));

    uint32_t status = 0;
    for (uint32_t us = 0; us < 250000 && !status; us += 20) {   // msm_dp_aux_cmd_fifo_tx's 250 ms; the controller times out sooner
      hw_.delayUs(20);
      status = rd(DpBlock::Dp, kAhbIntrStatus) & kIntAux;
    }
    interrupts_ = status;
    if (!status) {   // msm_dp_aux_reset
      const uint32_t control = rd(DpBlock::Dp, kAux + kAuxCtrl);
      wr(DpBlock::Dp, kAux + kAuxCtrl, control | 2);
      hw_.delayUs(1000);
      wr(DpBlock::Dp, kAux + kAuxCtrl, control & ~2u);
      return DpAuxStatus::Timeout;
    }
    wr(DpBlock::Dp, kAhbIntrStatus, status << 1);
    if (status & kIntAuxError) {
      clearPhyInterrupts();
      return DpAuxStatus::IoError;
    }
    if (status & (kIntNackDefer | kIntWrongAddress)) return DpAuxStatus::Nack;
    if (status & kIntTimeout) return DpAuxStatus::Timeout;
    if (!native && (status & kIntI2cNack)) return DpAuxStatus::Nack;
    if (!native && (status & kIntI2cDefer)) return status & kIntAuxDone ? DpAuxStatus::Nack : DpAuxStatus::Defer;
    if (!(status & kIntAuxDone)) return DpAuxStatus::IoError;
    if (!read) return DpAuxStatus::Ack;

    wr(DpBlock::Dp, kAux + kAuxTransCtrl, rd(DpBlock::Dp, kAux + kAuxTransCtrl) & ~kAuxGo);
    wr(DpBlock::Dp, kAux + kAuxDataNeverRead, kAuxIndexWrite | kAuxDataRead);
    (void)rd(DpBlock::Dp, kAux + kAuxDataNeverRead);   // the reply's first byte is not data
    for (size_t i = 0; i < size; ++i) {
      const uint32_t word = rd(DpBlock::Dp, kAux + kAuxDataNeverRead);
      if ((word >> 16 & 0xff) != i) return DpAuxStatus::ShortTransfer;
      bytes[i] = uint8_t(word >> 8);
    }
    return DpAuxStatus::Ack;
  }
  void clearPhyInterrupts()
  {
    rd(DpBlock::Dp, kAux + kAuxPhyIntStatus);
    constexpr uint32_t kClear[] = {0x1f, 0x9f, 0};
    for (const uint32_t value : kClear) wr(DpBlock::Dp, kAux + kAuxPhyIntClear, value);
  }

  // ------------------------------------------------------------------------------------------------------------------- PHY
  // msm_dp_display_host_init, then msm_dp_ctrl_phy_init: qmp_combo_com_init, the port's, and qmp_v4_dp_aux_init.
  bool phyOn()
  {
    controllerReset();
    const uint32_t control = rd(DpBlock::Dp, kAux + kAuxCtrl);
    wr(DpBlock::Dp, kAux + kAuxTimeoutCount, 0xffff);
    wr(DpBlock::Dp, kAux + kAuxLimits, 0xffff);
    wr(DpBlock::Dp, kAux + kAuxCtrl, control | 1);
    wr(DpBlock::Dp, kAhbPhyCtrl, 5);
    hw_.delayUs(1000);
    wr(DpBlock::Dp, kAhbPhyCtrl, 0);

    if (!hw_.phy(true, lanes_, reverse_)) return fail("PHY");
    wr(DpBlock::Qmp, kQmpDpPhy + kDpPhyPdCtl, kPdPwrdn | kPdPsr | kPdAux | kPdPll | kPdClamp);
    wr(DpBlock::Qmp, kQmpDpSerdes + kSerdesBiasEn, 0x17);
    for (const auto &entry : sm8750_dp_qmp_aux_dp_phy) wr(DpBlock::Qmp, kQmpDpPhy + entry.offset, entry.value);
    wr(DpBlock::Qmp, kQmpDpPhy + kPhyAuxIntMask, 0x1f);
    auxOn_ = true;
    return true;
  }
  void phyOff()
  {
    hw_.phy(false, lanes_, reverse_);
    auxOn_ = false;
  }
  void drive(const DpQmpPhySettings &s)   // qmp_v4_configure_dp_tx
  {
    for (const uint32_t tx : kQmpDpTx) wr(DpBlock::Qmp, tx + kTxDrive, 0x27);
    for (const uint32_t tx : kQmpDpTx) wr(DpBlock::Qmp, tx + kTxEmphasis, 0x20);
    for (const uint32_t tx : kQmpDpTx) {
      wr(DpBlock::Qmp, tx + kTxDrive, s.swing);
      wr(DpBlock::Qmp, tx + kTxEmphasis, s.preemphasis);
    }
  }
  bool phyReady(uint32_t offset, uint32_t bit, const char *step)
  {
    return poll(DpBlock::Qmp, offset, bit, bit, 20, 500) || fail(step);
  }
  // qmp_combo_dp_power_on with qmp_v4_configure_dp_phy.
  bool phyLink(const DpQmpPhySettings &s)
  {
    const uint32_t phy = kQmpDpPhy;
    for (const auto &entry : sm8750_dp_qmp_serdes_common) wr(DpBlock::Qmp, kQmpDpSerdes + entry.offset, entry.value);
    for (unsigned i = 0; i < s.rate->serdes_count; ++i)
      wr(DpBlock::Qmp, kQmpDpSerdes + s.rate->serdes[i].offset, s.rate->serdes[i].value);
    for (const uint32_t tx : kQmpDpTx)
      for (const auto &entry : sm8750_dp_qmp_tx_shared) wr(DpBlock::Qmp, tx + entry.offset, entry.value);
    drive(s);

    const bool four = link_.lanes == 4;
    wr(DpBlock::Qmp, phy + kDpPhyCfg1, 0x0f);
    wr(DpBlock::Qmp, phy + kDpPhyPdCtl, kPdPwrdn | kPdAux | kPdPll | kPdClamp | (four || reverse_ ? kPdLane01 : 0) |
                                            (four || !reverse_ ? kPdLane23 : 0));
    wr(DpBlock::Qmp, phy + kDpPhyMode, reverse_ ? 0x4c : 0x5c);
    wr(DpBlock::Qmp, phy + kDpPhyAuxCfg0 + 4, 0x13);
    wr(DpBlock::Qmp, phy + kDpPhyAuxCfg0 + 8, 0xa4);
    wr(DpBlock::Qmp, phy + kPhyLaneCtl01, 0x05);
    wr(DpBlock::Qmp, phy + kPhyLaneCtl23, 0x05);
    wr(DpBlock::Qmp, phy + kDpPhyVcoDiv, s.rate->vco_div);
    vcoDivKhz_ = s.rate->vco_div_clk_hz / 1000;
    constexpr uint32_t kStart[] = {0x01, 0x05, 0x01, 0x09};
    for (const uint32_t value : kStart) wr(DpBlock::Qmp, phy + kDpPhyCfg, value);
    wr(DpBlock::Qmp, kQmpDpSerdes + kSerdesResetSm, 0x20);
    if (!phyReady(kQmpDpSerdes + kSerdesCReadyStatus, kCReady, "PHY PLL") ||
        !phyReady(kQmpDpSerdes + kSerdesCmnStatus, kCmnFreqDone, "PHY PLL frequency") ||
        !phyReady(kQmpDpSerdes + kSerdesCmnStatus, kCmnPllLocked, "PHY PLL lock")) return false;
    wr(DpBlock::Qmp, phy + kDpPhyCfg, 0x19);
    if (!phyReady(phy + kDpPhyStatus, kPhyTsyncDone, "PHY sync") || !phyReady(phy + kDpPhyStatus, kPhyReady, "PHY ready")) return false;

    // The transmitters of the lanes in use: A is the pair of lanes USB would have in the reverse orientation.
    const bool one = link_.lanes == 1;
    const uint32_t used = one ? 0x3e : 0x3f, unused = 0x15;
    wr(DpBlock::Qmp, kQmpDpTxA + kTxHighZ, one && reverse_ ? 0x13 : 0x10);
    wr(DpBlock::Qmp, kQmpDpTxA + kTxBias, four || reverse_ ? used : unused);
    wr(DpBlock::Qmp, kQmpDpTxB + kTxHighZ, one && !reverse_ ? 0x13 : 0x10);
    wr(DpBlock::Qmp, kQmpDpTxB + kTxBias, four || !reverse_ ? used : unused);
    wr(DpBlock::Qmp, phy + kDpPhyCfg, 0x18);
    hw_.delayUs(2000);
    wr(DpBlock::Qmp, phy + kDpPhyCfg, 0x19);
    if (!phyReady(phy + kDpPhyStatus, kPhyReady, "PHY lanes")) return false;
    for (const uint32_t tx : kQmpDpTx) wr(DpBlock::Qmp, tx + kTxPolarity, 0x0a);
    drive(s);
    return true;
  }
};

}  // namespace sm8750dp
