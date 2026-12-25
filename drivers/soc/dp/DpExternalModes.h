// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// SPDX-License-Identifier: BSD-2-Clause-Patent
// The timings a display is offered with. No allocation or I/O.
#pragma once
#include <Sm8750DpuOutput.h>
#include "DpLinkTrain.h"

namespace sm8750dp {

enum class DpPixelFormat : uint8_t { Rgb8, Rgb10, Ycbcr420 };

struct DpExternalAxis {
  uint16_t total, active, syncWidth, backPorch, frontPorch;
  bool positiveSync;
  constexpr bool operator==(const DpExternalAxis &) const = default;
};

struct DpExternalTiming {
  DpExternalAxis horizontal, vertical;
  uint32_t pixelHz, refresh16_16;
  constexpr bool operator==(const DpExternalTiming &) const = default;
};

struct DpExternalModes {
  static constexpr size_t kMaxModes = 16;
  static constexpr uint32_t kFirstTimingId = 1000;
  size_t count = 0;
  DpExternalTiming modes[kMaxModes]{};

  constexpr uint32_t timingId(size_t index) const { return index < count ? kFirstTimingId + uint32_t(index) : 0; }
};

constexpr Sm8750DpuTiming dpuTiming(const DpExternalTiming &t)
{
  const DpExternalAxis &h = t.horizontal, &v = t.vertical;
  return {h.active, h.frontPorch, h.syncWidth, h.backPorch, v.active, v.frontPorch, v.syncWidth, v.backPorch,
          t.pixelHz / 1000, !h.positiveSync, !v.positiveSync};
}

// Keep detailed timings (including the base preferred timing) before VICs, in EDID
// order within each group. Identical rasters, clocks and syncs share an ID.
inline DpExternalModes buildDpExternalModes(const EdidInfo &edid, DpLink link, DpPixelFormat format, bool allowWide = true)
{
  DpExternalModes table;
  if (format != DpPixelFormat::Rgb8 || !validDpLink(link) || link.rateKhz > kSm8750DpMaxRateKhz ||
      edid.modeCount > EdidInfo::kMaxModes || edid.tile.multiTile()) return table;

  for (unsigned source = 0; source < 2; ++source) {
    for (size_t i = 0; i < edid.modeCount; ++i) {
      const EdidMode &mode = edid.modes[i];
      const DpTiming &t = mode.timing;
      if (unsigned(mode.vic != 0) != source || !mode.rgb) continue;
      if (!dpStreamFits(t, link)) continue;

      const uint16_t hTotal = uint16_t(t.hActive + t.hBlank), vTotal = uint16_t(t.vActive + t.vBlank);
      const uint32_t pixelHz = t.pixelKhz * 1000;
      const uint32_t framePixels = uint32_t(hTotal) * vTotal;
      const uint64_t refresh = ((uint64_t(pixelHz) << 16) + framePixels / 2) / framePixels;
      if (refresh > UINT32_MAX) continue;  // not representable in 16.16
      const DpExternalTiming timing{
        {hTotal, t.hActive, t.hSyncWidth, uint16_t(t.hBlank - t.hSyncOffset - t.hSyncWidth), t.hSyncOffset, t.hSyncPositive},
        {vTotal, t.vActive, t.vSyncWidth, uint16_t(t.vBlank - t.vSyncOffset - t.vSyncWidth), t.vSyncOffset, t.vSyncPositive},
        pixelHz, uint32_t(refresh),
      };
      const auto scan = dpuTiming(timing);
      if (!sm8750DpuMixers(scan)) continue;
      if (scan.wideBus()) {
        // Limit two-pixel operation to selectable 5K60 with a single-pixel default. No rounding of clocks or sync edges.
        if (!allowWide || !table.count || scan.width != 5120 || scan.height != 2880 || ((refresh + 0x8000) >> 16) != 60 ||
            ((scan.pixelKhz | scan.hfp | scan.hsync | scan.hbp) & 1) || scan.pixelKhz / 2 > kDpMaxPixelKhz) continue;
      }
      size_t index = 0;
      while (index < table.count && table.modes[index] != timing) ++index;
      if (index != table.count) continue;
      table.modes[table.count++] = timing;
      if (table.count == DpExternalModes::kMaxModes) return table;
    }
  }
  return table;
}

} // namespace sm8750dp
