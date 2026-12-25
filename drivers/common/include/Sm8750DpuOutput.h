// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Sm8750Dpu service's external output, header only: no link dependency. The driver of the DisplayPort controller finds the service
// by its class name and calls
//   service->callPlatformFunction("Sm8750DpuOutput", false, request, nullptr, nullptr, nullptr)
// Hold comes before any register of the display subsystem is touched and release after the last: the display's power stays in between,
// also through a sleep of the panel. Start wants the pixel clock running and stop wants it running still. Between the two the output
// shows black, then what the flips that name it bring (Sm8750DpuFlipClient.h). All block: call them from a thread.
#ifndef SM8750_DPU_OUTPUT_H
#define SM8750_DPU_OUTPUT_H
#include <stdint.h>

#define kSm8750DpuOutputFunction "Sm8750DpuOutput"
#define kSm8750DpuOutputVersion 1u

namespace sm8750dp {
constexpr uint32_t kDpMaxPixelKhz = 675000;   // dp_display.h DP_MAX_PIXEL_CLK_KHZ, after packing pairs
}

struct Sm8750DpuTiming {
  uint32_t width, hfp, hsync, hbp;
  uint32_t height, vfp, vsync, vbp;
  uint32_t pixelKhz;
  bool hsyncLow, vsyncLow;   // the pulse is low
  constexpr bool operator==(const Sm8750DpuTiming &) const = default;
  constexpr bool wideBus() const { return pixelKhz > sm8750dp::kDpMaxPixelKhz; }
  constexpr uint32_t htotal() const { return width + hfp + hsync + hbp; }
  constexpr uint32_t vtotal() const { return height + vfp + vsync + vbp; }
};

// The mixers a timing takes, 0 when two are too few. Linux: DEFAULT_DPU_OUTPUT_LINE_WIDTH a mixer, and its part of the lines at
// dpu_plane.c _dpu_plane_calc_clk's rate with clk_inefficiency_factor 105, under the MDP clock's 575 MHz.
constexpr uint32_t kSm8750DpuMixerWidth = 2560, kSm8750DpuMdpKhz = 575000;
constexpr unsigned sm8750DpuMixers(const Sm8750DpuTiming &t)
{
  if (!t.width || !t.height || !t.pixelKhz) return 0;
  const uint64_t khz = uint64_t(t.pixelKhz) * t.width / t.htotal() * 105 / 100;
  for (unsigned n = 1; n <= 2; ++n)
    if (t.width <= n * kSm8750DpuMixerWidth && khz <= uint64_t(n) * kSm8750DpuMdpKhz && t.width % n == 0) return n;
  return 0;
}

enum Sm8750DpuOutputOp : uint32_t {
  kSm8750DpuOutputHold = 0,    // waits a second for the panel's path, whose translation the output shares: kIOReturnNotReady
  kSm8750DpuOutputStart,       // the timing
  kSm8750DpuOutputStop,        // every window let go when it returns
  kSm8750DpuOutputRelease,
};

struct Sm8750DpuOutputRequest {
  uint32_t size;      // sizeof(Sm8750DpuOutputRequest)
  uint32_t version;   // kSm8750DpuOutputVersion
  uint32_t op;        // Sm8750DpuOutputOp
  Sm8750DpuTiming timing;
};

#endif
