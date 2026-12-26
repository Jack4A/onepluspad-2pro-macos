// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GopScale.h"
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace gopcompose;

static unsigned checks;
static unsigned failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static void testUnfinishedBootBackDecision()
{
    const Rect whole = panelRect(3392, 2400);
    const BaseGeometry nativeGeom{whole, whole};
    const BaseGeometry scaledGeom{panelRect(3876, 2742), whole};
    int surfaceA = 0;

    // 1. Pure flip mode hitting Verdict::Unfinished on a swap must preserve the last flipped surface before boot-back.
    PanelState flippedPanel;
    flippedPanel.flipped = true;
    flippedPanel.current = false;
    const UnfinishedBootBack fb = unfinishedBootBack(flippedPanel, false, &surfaceA, nativeGeom, whole);
    CHECK(fb.bootBack);
    CHECK(fb.preserve);
    CHECK(fb.plan.count == 1);
    CHECK(fb.plan.rect[0] == whole);
    CHECK(fb.plan.full);
    CHECK(!fb.plan.damage);
    CHECK(!fb.plan.tryFlip);
    CHECK(fb.plan.bootBack);
    CHECK(!fb.plan.cursorForced);
    CHECK(fb.job.kind == Job::kFull);
    CHECK(!fb.job.refresh);
    CHECK(fb.job.base == &surfaceA);
    CHECK(fb.job.overlay == nullptr);
    CHECK(fb.job.geometry.source == nativeGeom.source && fb.job.geometry.destination == nativeGeom.destination);

    // Padded backing on a native 200% surface keeps identity geometry (no unintended rescale).
    CHECK(gopscale::identity(fb.job.geometry, 3424, 2416, 3392, 2400));

    // Scaled HiDPI surface preserves its exact source/destination scaling geometry.
    const UnfinishedBootBack scaledFb = unfinishedBootBack(flippedPanel, false, &surfaceA, scaledGeom, whole);
    CHECK(scaledFb.bootBack && scaledFb.preserve);
    CHECK(!gopscale::identity(scaledFb.job.geometry, 3876, 2742, 3392, 2400));
    CHECK(scaledFb.job.geometry.source == scaledGeom.source);
    CHECK(scaledFb.job.geometry.destination == scaledGeom.destination);

    // 2. Refresh/retry jobs never boot-back or copy on Verdict::Unfinished.
    const UnfinishedBootBack onRefresh = unfinishedBootBack(flippedPanel, true, &surfaceA, nativeGeom, whole);
    CHECK(!onRefresh.bootBack && !onRefresh.preserve && onRefresh.plan.count == 0);

    // 3. Copy mode (panel not flipped) never triggers flip boot-back.
    PanelState copiedPanel;
    copiedPanel.flipped = false;
    copiedPanel.current = true;
    const UnfinishedBootBack inCopy = unfinishedBootBack(copiedPanel, false, &surfaceA, nativeGeom, whole);
    CHECK(!inCopy.bootBack && !inCopy.preserve && inCopy.plan.count == 0);

    // 4. Defensive null-surface and empty-panel handling: still boot-back without composing.
    const UnfinishedBootBack nullSurface = unfinishedBootBack(flippedPanel, false, nullptr, nativeGeom, whole);
    CHECK(nullSurface.bootBack && !nullSurface.preserve && nullSurface.plan.count == 0 && nullSurface.job.base == nullptr);

    const UnfinishedBootBack emptyPanel = unfinishedBootBack(flippedPanel, false, &surfaceA, nativeGeom, Rect{});
    CHECK(emptyPanel.bootBack && !emptyPanel.preserve && emptyPanel.plan.count == 0);
}

static void testBootFramebufferPreservedNoBlackFlash()
{
    Tables tables;
    tables.init();

    // Native 1:1 pure flip fallback: boot framebuffer starts all black (never composed before).
    {
        const uint32_t w = 32, h = 16;
        const Rect whole = panelRect(w, h);
        const uint32_t framePixel = 0xff336699u;
        std::vector<uint32_t> flippedBuf(size_t(w) * h, framePixel);
        std::vector<uint32_t> scanout(size_t(w) * h, kBlack);
        PanelState panel;
        panel.flipped = true;
        const UnfinishedBootBack fb = unfinishedBootBack(panel, false, flippedBuf.data(), {whole, whole}, whole);
        CHECK(fb.bootBack && fb.preserve && fb.plan.count == 1);

        RowSource base{reinterpret_cast<const uint8_t *>(fb.job.base), uint64_t(w) * 4, w, h, kFormatBGRA};
        std::vector<uint32_t> line(w);
        std::vector<uint8_t> scratch(size_t(w) * 8);
        const Rect &r = fb.plan.rect[0];
        for (int32_t y = r.y; y < r.bottom(); ++y) {
            composeRow(line.data(), scratch.data(), y, r.x, int32_t(r.right()), &base, nullptr, Overlay{}, Rect{}, tables);
            for (int32_t x = r.x; x < r.right(); ++x)
                scanout[size_t(y) * w + size_t(x)] = line[size_t(x)];
        }
        for (uint32_t px : scanout)
            CHECK(px == framePixel);
    }


}

static void testFlipSurfaceLifecycleAndMultiTimeout()
{
    struct MockSurface {
        int refs = 1;
        uint32_t color = 0;
        void retain() { ++refs; }
        void release()
        {
            CHECK(refs > 0);
            --refs;
        }
    };

    const Rect whole = panelRect(3392, 2400);
    const BaseGeometry nativeGeom{whole, whole};
    PanelState panel;
    MockSurface *flippedSurface = nullptr;
    BaseGeometry flippedGeometry{};
    uint32_t bootFramebufferPixel = kBlack;
    unsigned preserveCopies = 0;
    unsigned dpuBootBacks = 0;

    auto setFlipped = [&](MockSurface *s, const BaseGeometry &g) {
        if (s) s->retain();
        if (flippedSurface) flippedSurface->release();
        flippedSurface = s;
        flippedGeometry = s ? g : BaseGeometry{};
    };

    auto flipTo = [&](MockSurface *s, const BaseGeometry &g) {
        Plan plan;
        plan.tryFlip = true;
        plan.count = 1;
        plan.rect[0] = whole;
        plan.full = true;
        plan.bootBack = true;
        setFlipped(s, g);
        commitJob(panel, plan, true, Rect{});
    };

    auto onUnfinished = [&](bool refresh) {
        if (!refresh) {
            panel.current = false;
            const UnfinishedBootBack fb = unfinishedBootBack(panel, refresh, flippedSurface, flippedGeometry, whole);
            if (fb.bootBack) {
                if (fb.preserve) {
                    bootFramebufferPixel = static_cast<const MockSurface *>(fb.job.base)->color;
                    ++preserveCopies;
                }
                CHECK(flippedSurface != nullptr && flippedSurface->refs == 2);
                ++dpuBootBacks;
                setFlipped(nullptr, {});
                panel.flipped = false;
                panel.cursor = Rect();
            }
        }
    };

    MockSurface s1{1, 0xff112233u}, s2{1, 0xff445566u}, s4{1, 0xff778899u}, s5{1, 0xffaabbccu}, s6{1, 0xffddeeffu};

    // Normal flip sequence: zero copies, balanced retains/releases including same-surface reshow.
    flipTo(&s1, nativeGeom);
    CHECK(s1.refs == 2 && flippedSurface == &s1 && preserveCopies == 0);
    flipTo(&s2, nativeGeom);
    CHECK(s1.refs == 1 && s2.refs == 2 && flippedSurface == &s2 && preserveCopies == 0);
    flipTo(&s2, nativeGeom);  // same-surface reshow must retain before release
    CHECK(s2.refs == 2 && flippedSurface == &s2 && preserveCopies == 0);
    CHECK(bootFramebufferPixel == kBlack);

    // Swap S3 times out: S2 is copied into boot framebuffer before dpuFlip(nullptr), eliminating black flash.
    onUnfinished(false);
    CHECK(bootFramebufferPixel == s2.color);
    CHECK(preserveCopies == 1 && dpuBootBacks == 1);
    CHECK(flippedSurface == nullptr && s2.refs == 1);
    CHECK(!panel.flipped && !panel.current);

    // Retry Unfinished and a subsequent swap Unfinished while still on boot framebuffer: no extra copy or boot-back.
    onUnfinished(true);
    onUnfinished(false);
    CHECK(preserveCopies == 1 && dpuBootBacks == 1);
    CHECK(bootFramebufferPixel == s2.color);

    // Recovery flip to S4, then cursor forces boot-back -> releases S4.
    flipTo(&s4, nativeGeom);
    CHECK(panel.flipped && s4.refs == 2);
    {
        Job cursorFrame;
        cursorFrame.kind = Job::kFull;
        cursorFrame.flip = true;
        cursorFrame.base = &s4;
        const Rect cursorRect{100, 100, 64, 64};
        const Plan plan = planJob(panel, cursorFrame, cursorRect, whole, false);
        CHECK(!plan.tryFlip && plan.bootBack && plan.full);
        setFlipped(nullptr, {});
        commitJob(panel, plan, false, cursorRect);
        CHECK(!panel.flipped && panel.current && flippedSurface == nullptr && s4.refs == 1);
    }

    // Flip S5, then a non-refresh cursor swap hits Verdict::Unfinished -> S5 preserved before boot-back.
    flipTo(&s5, nativeGeom);
    CHECK(panel.flipped && s5.refs == 2);
    onUnfinished(false);
    CHECK(bootFramebufferPixel == s5.color && preserveCopies == 2 && dpuBootBacks == 2);
    CHECK(flippedSurface == nullptr && s5.refs == 1);

    // Flip S6, then driver stopCopies() releases S6 cleanly.
    flipTo(&s6, nativeGeom);
    CHECK(s6.refs == 2);
    setFlipped(nullptr, {});
    CHECK(flippedSurface == nullptr && s6.refs == 1);

    // Drop owner references: every surface must settle to 0 (no leaks).
    for (MockSurface *s : {&s1, &s2, &s4, &s5, &s6}) {
        s->release();
        CHECK(s->refs == 0);
    }
}

int main()
{
    testUnfinishedBootBackDecision();
    testBootFramebufferPreservedNoBlackFlash();
    testFlipSurfaceLifecycleAndMultiTimeout();
    std::printf("flip boot-back and native preservation: %u checks, %u failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
