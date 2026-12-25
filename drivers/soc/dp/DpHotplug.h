// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hotplug of one routed SST sink. Events are serialized.
#pragma once
#include "DpExternalModes.h"

namespace sm8750dp {

enum class DpHotplugStatus : uint8_t {
  Disconnected, Active, InvalidPinLanes, EdidAuxError, BadEdid, TrainFailed, NoMode, StreamFailed,
  NoSink,
};

constexpr uint32_t kDpSinkCount = 0x200;
constexpr size_t kDpSinkStatusBytes = 8;   // DPCD 0x200-0x207
constexpr size_t kDpEdidAuxChunk = 16;
static_assert(kEdidBlockBytes % kDpEdidAuxChunk == 0);
// A dock pulses and drops its lock while its own output changes mode, on an SM8550 for over 1.5 s with an HDMI one: what it says in that
// time is neither an unplug nor another display. A sink that is there and stays unlocked is trained again sooner.
constexpr unsigned kDpSettleStepMs = 100, kDpRelockMs = 200, kDpGoneMs = 1500;

constexpr unsigned dpSinkCount(uint8_t byte, uint8_t revision)
{
  return (byte & 0x3f) | (revision >= 0x12 ? (byte & 0x80) >> 1 : 0);
}

// Io supplies the trainDpLink callbacks plus readEdid(offset, bytes, size),
// startStream(link, timing), teardown() and wanted(), false once the port moved on. readEdid maps a linear EDID offset
// to a complete I2C-over-AUX read; Ack promises the full chunk. teardown clears
// adapter state after any attempted plug, including failed AUX probes and partially started streams.
class DpHotplug {
 public:
  DpHotplug() = default;
  DpHotplug(const DpHotplug &) = delete;
  DpHotplug &operator=(const DpHotplug &) = delete;

  DpHotplugStatus status() const { return status_; }
  DpLink link() const { return link_; }
  const DpExternalModes &modes() const { return modes_; }
  size_t mode() const { return mode_; }   // the one streaming, an index of modes()
  const EdidInfo &edid() const { return edid_; }
  // What the sink said after the last pulse, DPCD 0x200 on.
  const uint8_t (&sinkStatus() const)[kDpSinkStatusBytes] { return sinkStatus_; }

  template <typename Io>
  DpHotplugStatus hpd(Io &io, bool high, bool irq, unsigned pinLanes)
  {
    if (!high) {
      wideFailed_ = false;
      disconnect(io);
      chosen_ = {};
      return status_;
    }
    const bool active = status_ == DpHotplugStatus::Active;
    if (status_ != DpHotplugStatus::Disconnected && pinLanes_ == pinLanes && (!irq || (active && settled(io))) &&
        (!active || pick(modes_) == mode_))
      return status_;
    return restart(io, pinLanes);
  }

  // The mode the next hpd() streams, and later ones for as long as the sink stays and offers it.
  void choose(const Sm8750DpuTiming &timing) { chosen_ = timing; }

  // The stream ends with the sink still there: the next hpd() starts it again.
  template <typename Io>
  void suspend(Io &io)
  {
    disconnect(io);
  }

 private:
  DpHotplugStatus status_ = DpHotplugStatus::Disconnected;
  unsigned pinLanes_ = 0;
  DpLink link_{};
  DpExternalModes modes_{};
  size_t mode_ = 0;
  Sm8750DpuTiming chosen_{};
  bool wideFailed_ = false;
  EdidInfo edid_{};
  DpReceiverCaps caps_{};
  uint8_t sinkStatus_[kDpSinkStatusBytes]{};

  template <typename Io>
  void disconnect(Io &io)
  {
    const bool wasActive = status_ == DpHotplugStatus::Active;
    link_ = {};
    modes_ = {};
    mode_ = 0;
    if (!wideFailed_) edid_ = {};
    caps_ = {};
    for (uint8_t &byte : sinkStatus_) byte = 0;
    status_ = DpHotplugStatus::Disconnected;
    pinLanes_ = 0;
    if (wasActive) io.teardown();
  }

  size_t pick(const DpExternalModes &modes) const
  {
    size_t mode = modes.count - 1;
    while (mode && dpuTiming(modes.modes[mode]) != chosen_) --mode;
    return mode;
  }

  template <typename Io>
  DpHotplugStatus restart(Io &io, unsigned pinLanes)
  {
    disconnect(io);
    pinLanes_ = pinLanes;
    if (!validDpLaneCount(pinLanes)) return status_ = DpHotplugStatus::InvalidPinLanes;
    bool fallback = false;
    status_ = activate(io, fallback);
    if (fallback) {
      // Teardown powers off the PHY. Start from AUX again before training the default stream.
      io.teardown();
      if (!io.wanted()) return status_;
      status_ = activate(io, fallback);
    }
    if (status_ != DpHotplugStatus::Active) io.teardown();
    return status_;
  }

  // After a pulse: whether the stream stands.
  template <typename Io>
  bool settled(Io &io)
  {
    bool changed = false;   // a downstream port; reading it clears it
    for (unsigned ms = 0;; ms += kDpSettleStepMs) {
      const bool answered = io.auxRead(kDpSinkCount, sinkStatus_, sizeof sinkStatus_) == DpAuxStatus::Ack;
      const bool present = answered && (!caps_.hasSinkCount() || dpSinkCount(sinkStatus_[0], caps_.revision));
      changed |= answered && caps_.hasSinkCount() && (sinkStatus_[4] & 0x40);
      if (present && dp_train_detail::linkEqualized(sinkStatus_ + 2, link_.lanes)) {
        EdidInfo now;
        return !changed || readDisplay(io, now) != DpHotplugStatus::Active || now == edid_;   // unread is not another display
      }
      if (!io.wanted()) return false;
      if (ms >= (present ? kDpRelockMs : kDpGoneMs)) {
        if (present && dpuTiming(modes_.modes[mode_]).wideBus()) wideFailed_ = true;
        return false;
      }
      io.delayUs(kDpSettleStepMs * 1000);
    }
  }

  template <typename Io>
  DpHotplugStatus readDisplay(Io &io, EdidInfo &edid)
  {
    uint8_t bytes[kEdidMaxBytes]{};
    size_t length = kEdidBlockBytes;
    for (size_t offset = 0; offset < length; offset += kDpEdidAuxChunk) {
      if (io.readEdid(offset, bytes + offset, kDpEdidAuxChunk) != DpAuxStatus::Ack) return DpHotplugStatus::EdidAuxError;
      if (offset + kDpEdidAuxChunk == kEdidBlockBytes) {
        if (!edid_detail::edidHeaderOk(bytes) || !edid_detail::edidChecksumOk(bytes)) return DpHotplugStatus::BadEdid;
        for (; bytes[126] >= kEdidMaxBlocks; ++bytes[127]) --bytes[126];
        length = (size_t(bytes[126]) + 1) * kEdidBlockBytes;
      }
    }
    while (parseEdid(bytes, length, edid) != EdidStatus::Ok) {   // Linux drops what it cannot read (edid_filter_invalid_blocks)
      if (length == kEdidBlockBytes) return DpHotplugStatus::BadEdid;
      length -= kEdidBlockBytes;
      --bytes[126];
      ++bytes[127];
    }
    return DpHotplugStatus::Active;
  }

  template <typename Io>
  DpHotplugStatus activate(Io &io, bool &fallback)
  {
    DpReceiverCaps caps;
    DpAuxStatus aux;
    if (!dp_train_detail::readReceiverCaps(io, caps, aux)) return DpHotplugStatus::TrainFailed;
    if (caps.hasSinkCount()) {
      uint8_t count = 0;
      if (io.auxRead(kDpSinkCount, &count, 1) != DpAuxStatus::Ack) return DpHotplugStatus::TrainFailed;
      if (!dpSinkCount(count, caps.revision)) return DpHotplugStatus::NoSink;   // with several, the branch shows the one stream
    }

    EdidInfo edid;
    const DpHotplugStatus read = readDisplay(io, edid);
    if (read != DpHotplugStatus::Active) return read;
    if (wideFailed_ && edid != edid_) wideFailed_ = false;
    if (wideFailed_ && chosen_.wideBus()) chosen_ = {};
    const DpTrainResult training = dp_train_detail::trainWithCaps(io, pinLanes_, caps);
    if (training.status != DpTrainStatus::Trained) return DpHotplugStatus::TrainFailed;

    const auto modes = buildDpExternalModes(edid, training.link, DpPixelFormat::Rgb8, !wideFailed_);
    if (!modes.count) return DpHotplugStatus::NoMode;
    const size_t mode = pick(modes);
    if (!io.startStream(training.link, modes.modes[mode])) {
      // Republish without the failed timing so the client takes the EDID default.
      if (dpuTiming(modes.modes[mode]).wideBus() && io.wanted()) {
        fallback = wideFailed_ = true;
        chosen_ = {};
        edid_ = edid;
      }
      return DpHotplugStatus::StreamFailed;
    }
    link_ = training.link;
    modes_ = modes;
    mode_ = mode;
    edid_ = edid;
    caps_ = caps;
    return DpHotplugStatus::Active;
  }
};

} // namespace sm8750dp
