// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GopScale.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gopcompose;

static unsigned failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static void testPlanPolicy()
{
    const Rect whole = panelRect(3392, 2400);
    const BaseGeometry geometry{panelRect(3876, 2742), whole};
    Pipeline pipe;
    int image = 0, cursorImg = 0;
    SwapLayers swap;
    swap.mask = 1;
    swap.surface[0] = &image;
    swap.geometry = geometry;
    LayerChange change;
    Job frame = pipe.swapJob(swap, true, &change);
    PanelState panel;

    // 1. GPU fence timeout -> Unfinished -> retryJob recovers onto QSEED hardware scanout.
    CHECK(verdict(frame, false, kRefreshUncovered, false) == Verdict::Unfinished);
    pipe.swapDone(false);
    Job retry;
    CHECK(pipe.retryJob(true, &retry) && retry.refresh && !retry.flip);
    CHECK(verdict(retry, false, kRefreshUncovered, false) == Verdict::Unfinished);
    CHECK(verdict(retry, true, kRefreshUncovered, false) == Verdict::Draw);
    Plan recover = gopscale::plan(panel, retry, geometry, Rect{}, whole, true, true, true, false);
    CHECK(recover.tryFlip && recover.full && recover.count == 1 && recover.bootBack);
    commitJob(panel, recover, true, Rect{});
    CHECK(panel.flipped && !panel.current);

    // Once scanning on DPU, ordinary refresh ticks do nothing; a newer unfinished frame still retries.
    Plan idle = gopscale::plan(panel, retry, geometry, Rect{}, whole, true, true, false, false);
    CHECK(!idle.tryFlip && idle.count == 0);
    Plan newer = gopscale::plan(panel, retry, geometry, Rect{}, whole, true, true, true, false);
    CHECK(newer.tryFlip && newer.full && newer.count == 1);

    // 2. No scaled flip with scanout disabled or a visible cursor without a hardware plane.
    CHECK(!gopscale::plan(panel, frame, geometry, Rect{}, whole, true, false, false, false).tryFlip);
    const Rect cursorRect{100, 120, 64, 64};
    CHECK(!gopscale::plan(panel, frame, geometry, cursorRect, whole, true, true, false, false).tryFlip);
    SwapLayers moveSwap;
    moveSwap.mask = 2;
    moveSwap.surface[1] = &cursorImg;
    moveSwap.x1 = 108;
    moveSwap.y1 = 124;
    Job cursorJob = pipe.swapJob(moveSwap, true, &change);
    const Rect cursorMoved{108, 124, 64, 64};
    // After a latch refusal the next cursor-only swap has a snapshot of the missed frame.
    Plan restore = gopscale::plan(panel, cursorJob, geometry, cursorMoved, whole, true, true, true, false, true);
    CHECK(restore.tryFlip && restore.full && !restore.cursorOnlyFlip);
    Plan nativeRestore = gopscale::plan(panel, cursorJob, {whole, whole}, cursorMoved, whole, false, true, true, true, true);
    CHECK(nativeRestore.tryFlip && nativeRestore.full && !nativeRestore.cursorOnlyFlip && !nativeRestore.damage);

    // Hardware cursor enabled over QSEED-scaled desktop stays on DPU flip for both full and cursor-only swaps.
    PanelState hwScaledPanel;
    Plan scaledHwCur = gopscale::plan(hwScaledPanel, frame, geometry, cursorRect, whole, true, true, false, false, true);
    CHECK(scaledHwCur.tryFlip && !scaledHwCur.cursorOnlyFlip && !scaledHwCur.cursorForced);
    commitJob(hwScaledPanel, scaledHwCur, true, cursorRect);
    CHECK(hwScaledPanel.flipped && (hwScaledPanel.cursor == cursorRect));
    Plan scaledCurMove = gopscale::plan(hwScaledPanel, cursorJob, geometry, cursorMoved, whole, true, true, false, false, true);
    CHECK(scaledCurMove.tryFlip && scaledCurMove.cursorOnlyFlip && !scaledCurMove.cursorForced);
    commitJob(hwScaledPanel, scaledCurMove, true, cursorMoved);
    Plan scaledCurHide = gopscale::plan(hwScaledPanel, cursorJob, geometry, Rect{}, whole, true, true, false, false, true);
    CHECK(scaledCurHide.tryFlip && scaledCurHide.cursorOnlyFlip);
    commitJob(hwScaledPanel, scaledCurHide, true, Rect{});
    CHECK(gopscale::plan(hwScaledPanel, cursorJob, geometry, Rect{}, whole, true, true, false, false, true).count == 0);

    // An inset destination needs a separate cursor plane for A2D.
    auto partial = geometry;
    partial.destination.w /= 2;
    Plan letterbox = gopscale::plan(PanelState{}, frame, partial, Rect{}, whole, true, true, false, false);
    CHECK(!letterbox.tryFlip && letterbox.full && letterbox.count == 1);
    CHECK(gopscale::plan(PanelState{}, frame, partial, Rect{}, whole, true, true, false, false, true).tryFlip);
    CHECK(!gopscale::plan(PanelState{}, frame, partial, Rect{}, whole, true, false, false, false, true).tryFlip);

    // 3. Default 200% (!scaled) equivalence to gopcompose::planJob across swap, damage, cursor and refresh.
    PanelState pMain, pScale;
    SwapLayers nativeSwap;
    nativeSwap.mask = 1;
    nativeSwap.surface[0] = &image;
    nativeSwap.geometry = {whole, whole};
    nativeSwap.dirty = {true, {200, 300, 400, 500}};
    Pipeline pipeMain, pipeScale;
    pipeMain.damage = pipeScale.damage = true;
    Job jMain = pipeMain.swapJob(nativeSwap, true, &change);
    Job jScale = pipeScale.swapJob(nativeSwap, true, &change);
    for (const Rect &c : {Rect{}, cursorRect, cursorMoved}) {
        for (bool dmg : {false, true}) {
            Plan a = planJob(pMain, jMain, c, whole, dmg);
            Plan b = gopscale::plan(pScale, jScale, {whole, whole}, c, whole, false, true, false, dmg);
            CHECK(a.tryFlip == b.tryFlip && a.count == b.count && a.full == b.full &&
                  a.damage == b.damage && a.bootBack == b.bootBack && a.cursorForced == b.cursorForced);
            for (unsigned i = 0; i < a.count; ++i)
                CHECK(a.rect[i] == b.rect[i]);
            commitJob(pMain, a, a.tryFlip, c);
            commitJob(pScale, b, b.tryFlip, c);
        }
    }

    // A frame that is not scaled and was left undrawn: only the DPU may be able to read it, so the retry offers it again.
    PanelState undrawn;
    undrawn.flipped = true;
    Job again;
    CHECK(pipeMain.retryJob(true, &again) && again.refresh && !again.flip);
    CHECK(gopscale::plan(undrawn, again, {whole, whole}, Rect{}, whole, false, true, false, false, true).count == 0);
    for (const bool flipped : {true, false}) {
        undrawn.flipped = flipped;
        const Plan offered = gopscale::plan(undrawn, again, {whole, whole}, cursorRect, whole, false, true, true, false, true);
        CHECK(offered.tryFlip && !offered.cursorOnlyFlip && offered.full && offered.count == 1 && offered.bootBack);
    }
    CHECK(!gopscale::plan(undrawn, again, {whole, whole}, cursorRect, whole, false, true, true, false, false).tryFlip);
    CHECK(!gopscale::plan(undrawn, again, {whole, whole}, Rect{}, whole, false, false, true, false, true).tryFlip);

    CHECK(gopscale::identity({whole, whole}, 3392, 2400, 3392, 2400));
    CHECK(gopscale::identity({whole, whole}, 3424, 2416, 3392, 2400));  // backing padding is not scaling
    auto crop = whole;
    crop.x = 16;
    CHECK(!gopscale::identity({crop, whole}, 3424, 2416, 3392, 2400));  // source offset requires scaling/crop path
    CHECK(!gopscale::identity(geometry, 3876, 2742, 3392, 2400));
}

static void testPanelModes()
{
    const Rect whole = panelRect(3392, 2400);
    for (int w : {2120, 2544, 2968, 3392, 3816}) {
        Job frame;
        frame.base = &w;
        frame.kind = Job::kFull;
        frame.flip = true;
        const int h = w * 75 / 106;
        const auto geometry = gopscale::resolve({}, w, h, 3392, 2400);
        const bool native = gopscale::identity(geometry, w, h, 3392, 2400);
        CHECK(native == (w == 3392));
        const auto plan = gopscale::plan({}, frame, geometry, {}, whole, !native, true, false, false, true);
        CHECK(plan.tryFlip && !plan.cursorOnlyFlip);
    }
}

int main()
{
    testPlanPolicy();
    testPanelModes();
    std::printf("five panel modes, hardware retry and native equivalence: %u failure(s)\n", failures);
    return failures ? 1 : 0;
}
