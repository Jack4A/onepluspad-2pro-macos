// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Dpu B1b in the kernel (DpuFlip.cpp).
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <string.h>
#include <LogLine.h>
#include "DpuSurvey.h"

class IOService;
class OSSymbol;
struct Sm8750DpuScanoutRequest;
struct Sm8750DpuOutputRequest;
struct Sm8750DpuTiming;

namespace sm8750dpu {

// One driver log line, in pieces of the console's 254 characters, each after the first starting with "Sm8750Dpu: + "
// (drivers/common/log/LogLine.h).
inline void vlog(const char *fmt, va_list ap) { erhai_log::vlogf("Sm8750Dpu: ", fmt, ap); }

// sm8750-dpu=2: B1b's ladder (sm8750-dpu-flip=N, docs/drivers/dpu.md section 8) on the calling thread, after the survey s and m
// (smmuLevel: sm8750-dpu-smmu, 3 lets a bank the boot loader translates be walked and taken over). Step 4 does not return while
// it serves: the thread then watches the surface on the panel (sm8750-dpu-watch) and logs the summaries.
void flipRun(IOService *owner, const Survey &s, const SmmuSurvey &m, uint32_t smmuLevel);

// Sm8750Dpu::callPlatformFunction: true when name is "Sm8750DpuFlip" (Sm8750DpuFlipClient.h), with *result set.
bool flipFunction(const OSSymbol *name, void *request, void *handoff, IOReturn *result);
bool vsyncFunction(const OSSymbol *name, void *request, IOReturn *result);
IOReturn scanoutRead(Sm8750DpuScanoutRequest *request);
void panelBandwidth(uint32_t kbps);                         // Sm8750Dpu.cpp: of its mode
#if !SM8750_DPU_COMMAND_PANEL
IOReturn modeFunction(unsigned mode);                       // Sm8750DpuFlipClient.h
IOReturn steadyFunction(bool on);                           // Sm8750DpuSteady.h
#endif
#if SM8750_DPU_EXTERNAL
IOReturn outputFunction(Sm8750DpuOutputRequest *request);   // Sm8750DpuOutput.h
bool externalHeld();         // it needs the display's power
void externalBandwidth(const Sm8750DpuTiming &timing, uint32_t sw = 0, uint32_t sh = 0);      // Sm8750Dpu.cpp; no timing, none
#endif

// Serializes timing and PCC transactions with flips.
IOLock *flipTransactionLock();
void flipInvalidateCleanEpochs();   // caller holds flipTransactionLock()
uint32_t flipPendingUnderruns(bool clear);   // underruns acknowledged by the interrupt handler

// The panel worker calls these as a pair after the flip ladder has finished.
void flipPanelBegin();
void flipPanelEnd(bool paused);

#if SM8750_DPU_COMMAND_PANEL
// The picture's side of a DCS transfer (DpuCommandPanel.h's Link): the flips' lock is held from stop() and show() to resume() or dark().
// Only after the flip ladder, which found the link.
struct PanelLink {
  bool stop();
  void resume();
  void dark();
  bool show();
  void setTeCount(uint32_t clocks);
  // Around another CTL flush on the same path (the PCC's); the caller holds flipTransactionLock().
  void beforeFlush();
  void afterFlush();
};
// The kernel panics: the boot framebuffer on the panel. IOPlatformPanicAction comes on one CPU and before the kernel writes why it
// panics: nothing here takes a lock, so the console is not turned on again if the desktop had taken the screen.
void flipCrash();
#endif

}  // namespace sm8750dpu
