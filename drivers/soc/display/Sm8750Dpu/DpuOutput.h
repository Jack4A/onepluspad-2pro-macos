// SPDX-License-Identifier: BSD-2-Clause-Patent
// The external output's path: CTL1, one or two mixers of the board's pair behind a MERGE_3D, a DMA pipe for each and one for the cursor,
// INTF0 to the DisplayPort controller. No DSPP, no DSC, one or two pixels a clock.
// Registers, their order and their values: Linux drm/msm/disp/dpu1 dpu_encoder_phys_vid.c, dpu_encoder.c
// (dpu_encoder_helper_phys_cleanup), dpu_hw_intf.c, dpu_hw_ctl.c, dpu_hw_lm.c, dpu_hw_merge3d.c, dpu_hw_top.c, dpu_plane.c.
#pragma once
#include "DpuCursor.h"
#include "Sm8750DpuOutput.h"

namespace sm8750dpu {
namespace output {

constexpr unsigned kCtl = 1, kIntf = 0, kPipe[2] = {4, 5}, kCursorPipe = 6;   // DMA0, DMA1; DMA2
constexpr uint32_t kFormat = 0x000236ffu;            // linear BGRA8888, its alpha not used
constexpr uint32_t kSolidFill = 1u << 22;            // SRC_FORMAT: the constant color, nothing fetched
constexpr uint32_t kOpaque = 0x100, kOpaqueAlpha = 0x03ff0000u;   // BLEND_OP and CONST_ALPHA of the base stage
constexpr uint32_t kRightMixer = 1u << 31;           // LM_OP_MODE
constexpr uint32_t kMergeRows = 3;                   // MERGE_3D_MODE: on, BLEND_3D_H_ROW_INT
constexpr uint32_t kFlushMerge3d = 1u << 23, kFlushIntf = 1u << 31;
constexpr uint32_t kDpPhySelect = 1u | 2u << 3 | 1u << 6 | 2u << 9;   // INTF0 to PHY0, INTF1 to PHY1, and back
constexpr uint32_t kFetchLines = 24;                 // catalog intf_0 prog_fetch_lines_worst_case
constexpr uint32_t kConfigActive = 1u << 29 | 1u << 30, kConfigFetch = 1u << 31, kConfig2DataHctl = 1u << 4;
constexpr uint32_t kConfig2Wide = 1u;   // dpu_hw_intf.c INTF_CFG2_DATABUS_WIDEN
constexpr uint32_t kPanelFormat8 = 0x213f, kUnderflow = 0xff;

constexpr uint64_t ctl(uint32_t off) { return kMdp + kCtlBase + kCtlStride * kCtl + off; }
constexpr uint64_t intf(uint32_t off) { return kMdp + kIntfBase + kIntfStride * kIntf + off; }
constexpr uint64_t mixer(unsigned m, uint32_t off) { return kMdp + kLmBase + kLmStride * m + off; }
constexpr uint64_t merge3d(unsigned pair, uint32_t off) { return kMdp + kMerge3dBase[pair] + off; }

// first: the board's even mixer, whose neighbour is the other half of a wide picture.
struct Layout {
  Sm8750DpuTiming timing{};
  unsigned first = 0, mixers = 0;
  constexpr uint32_t part() const { return timing.width / mixers; }
  constexpr uint32_t mixerFlush() const { return 1u << kLmFlushBit[first] | (mixers == 2 ? 1u << kLmFlushBit[first + 1] : 0u); }
  constexpr uint32_t pipeBits(unsigned Pipe::*bit) const
  {
    return 1u << kPipes[kPipe[0]].*bit | (mixers == 2 ? 1u << kPipes[kPipe[1]].*bit : 0u);
  }
  constexpr uint32_t pathFlush() const
  {
    return mixerFlush() | cursor::kCtlFlushBit | kFlushMerge3d | kFlushIntf | pipeBits(&Pipe::flushBit);
  }
  constexpr cursor::Plane plane() const
  {
    return {timing.width, timing.height, 1, {{kCursorPipe, first, mixers, 0, int32_t(timing.width)}, {}}};
  }
};

template <class Hw>
void timing(Hw &hw, Sm8750DpuTiming t)
{
  // dpu_encoder_phys_vid.c: align DP data to the bottom right, then count pairs at the interface only.
  if (t.wideBus()) {
    t.hbp = (t.hbp + t.hfp) / 2;
    t.vbp += t.vfp;
    t.hfp = t.vfp = 0;
    t.hsync /= 2;
    t.width /= 2;
  }
  const uint32_t htotal = t.htotal(), vtotal = t.vtotal(), left = t.hsync + t.hbp, above = t.vsync + t.vbp;
  const uint32_t across = (left + t.width - 1) << 16 | left, first = above * htotal + left;
  hw.wr(intf(kIntfHsyncCtl), htotal << 16 | t.hsync);
  hw.wr(intf(kIntfVsyncPeriod), vtotal * htotal);
  hw.wr(intf(kIntfVsyncWidth), t.vsync * htotal);
  hw.wr(intf(kIntfDispHctl), across);
  hw.wr(intf(kIntfDispVStart), first);
  hw.wr(intf(kIntfDispVEnd), (vtotal - t.vfp) * htotal - 1 - t.hfp);
  hw.wr(intf(kIntfActHctl), across);
  hw.wr(intf(kIntfActVStart), first);
  hw.wr(intf(kIntfActVEnd), first + t.height * htotal - 1);
  hw.wr(intf(kIntfBorder), 0);
  hw.wr(intf(kIntfUnderflowColor), kUnderflow);
  hw.wr(intf(kIntfHsyncSkew), 0);
  hw.wr(intf(kIntfPolarity), uint32_t(t.vsyncLow) << 1 | uint32_t(t.hsyncLow));
  hw.wr(intf(kIntfCountEn), 3);
  hw.wr(intf(kIntfPanelFormat), kPanelFormat8);
  hw.wr(intf(kIntfConfig2), kConfig2DataHctl | (t.wideBus() ? kConfig2Wide : 0));
  hw.wr(intf(kIntfDataHctl), across);
  hw.wr(intf(kIntfActDataHctl), 0);
  // The fetch of a frame starts in the front porch of the one before when sync and back porch are short for it.
  const uint32_t missing = above < kFetchLines ? kFetchLines - above : 0, early = missing < t.vfp ? missing : t.vfp;
  if (early) hw.wr(intf(kIntfProgFetch), (vtotal - early) * htotal + 1);
  hw.wr(intf(kIntfConfig), (hw.rd(intf(kIntfConfig)) & ~kConfigFetch) | kConfigActive | (early ? kConfigFetch : 0));
}

template <class Hw>
void clearMixers(Hw &hw, const Layout &l)
{
  for (unsigned m = l.first; m < l.first + l.mixers; ++m)
    for (unsigned s = 0; s < kLmStages; ++s) hw.wr(mixer(m, lmStage(s) + kLmFgSrcSel), cursor::kNoSource);
}

// The path programmed with black on it and its timing engine started. The pixel clock runs.
template <class Hw>
void connect(Hw &hw, const Layout &l, const cursor::PipeDefaults &defs)
{
  const uint32_t size = l.timing.height << 16 | l.part(), active = l.pipeBits(&Pipe::activeBit);
  clearMixers(hw, l);
  for (unsigned i = 0; i < l.mixers; ++i) {
    const uint64_t pipe = kMdp + kPipes[kPipe[i]].base;
    cursor::startPipe(hw, pipe, defs, kFormat | kSolidFill);
    for (uint32_t ext : cursor::kPixExt) hw.wr(pipe + ext + 8, size);
    hw.wr(pipe + kSrcSize, size);
    hw.wr(pipe + kSrcXy, i * l.part());
    hw.wr(pipe + kOutSize, size);
    hw.wr(pipe + kOutXy, i * l.part());
    const unsigned m = l.first + i;
    hw.wr(mixer(m, kLmOutSize), size);
    hw.wr(mixer(m, kLmOpMode), i ? kRightMixer : 0);
    hw.wr(mixer(m, kLmBgSrcSel), cursor::kNoSource);
    hw.wr(mixer(m, kLmBorder0), 0);
    hw.wr(mixer(m, kLmBorder1), 0);
    hw.wr(mixer(m, lmStage(0) + kLmConstAlpha), kOpaqueAlpha);
    hw.wr(mixer(m, lmStage(0) + kLmBlendOp), kOpaque);
    // Both mixers of a pair are staged alike: each draws its half of the picture's columns.
    hw.wr(mixer(m, lmStage(0) + kLmFgSrcSel),
          l.mixers == 2 ? kPipes[kPipe[0]].id | kPipes[kPipe[1]].id << 8 : 0xc000u | kPipes[kPipe[0]].id);
  }
  hw.wr(kMdp + kTopDpPhyIntfSel, kDpPhySelect);
  timing(hw, l.timing);
  hw.wr(intf(kIntfMux), (hw.rd(intf(kIntfMux)) & ~0xfu) | l.first);   // the first mixer's PINGPONG
  hw.wr(merge3d(l.first / 2, kMerge3dMode), l.mixers == 2 ? kMergeRows : 0);
  if (l.mixers != 2) hw.wr(merge3d(l.first / 2, kMerge3dMux), 0);
  hw.wr(ctl(kCtlTop), 0xf0000000u);
  hw.wr(ctl(kCtlIntfActive), 1u << kIntf);
  hw.wr(ctl(kCtlDscActive), 0);
  hw.wr(ctl(kCtlMerge3dActive), l.mixers == 2 ? 1u << l.first / 2 : 0);
  hw.wr(ctl(kCtlLayerActive), (l.mixers == 2 ? 3u : 1u) << l.first);
  hw.wr(ctl(kCtlFetchActive), active);
  hw.wr(ctl(kCtlPipeActive), active);
  hw.wr(ctl(kCtlMerge3dFlush), 1u << l.first / 2);
  hw.wr(ctl(kCtlIntfFlush), 1u << kIntf);
  hw.barrier();
  hw.wr(ctl(kCtlFlush), l.pathFlush());
  hw.barrier();
  hw.wr(intf(kIntfEn), 1);
  hw.barrier();
}

// The timing engine stopped at a frame's end, then the path taken apart. False: it did not stop within timeoutMs, or CTL1 stayed in
// reset (DPU_REG_RESET_TIMEOUT_US).
template <class Hw>
bool disconnect(Hw &hw, const Layout &l, uint32_t timeoutMs)
{
  hw.wr(intf(kIntfEn), 0);
  hw.barrier();
  bool stopped = false;
  for (uint32_t ms = 0; !(stopped = !(hw.rd(intf(kIntfStatus)) & 1u)) && ms < timeoutMs; ++ms) hw.sleepMs(1);
  hw.wr(ctl(kCtlSwReset), 1);
  bool reset = false;
  for (uint32_t us = 0; !(reset = !(hw.rd(ctl(kCtlSwReset)) & 1u)) && us < 2000; us += 50) hw.delayUs(50);
  clearMixers(hw, l);
  hw.wr(ctl(kCtlLayerActive), 0);
  hw.wr(ctl(kCtlFetchActive), 0);
  hw.wr(ctl(kCtlPipeActive), 0);
  hw.wr(intf(kIntfMux), hw.rd(intf(kIntfMux)) | 0xfu);
  hw.wr(merge3d(l.first / 2, kMerge3dMode), 0);
  hw.wr(merge3d(l.first / 2, kMerge3dMux), 0);
  hw.wr(ctl(kCtlMerge3dActive), 0);
  hw.wr(ctl(kCtlIntfActive), 0);
  hw.wr(ctl(kCtlMerge3dFlush), 1u << l.first / 2);
  hw.wr(ctl(kCtlIntfFlush), 1u << kIntf);
  hw.barrier();
  hw.wr(ctl(kCtlFlush), l.pathFlush());
  hw.wr(ctl(kCtlStart), 1);
  hw.barrier();
  return stopped && reset;
}

}  // namespace output
}  // namespace sm8750dpu
