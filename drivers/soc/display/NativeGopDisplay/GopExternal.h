// SPDX-License-Identifier: BSD-2-Clause-Patent
// The display on the USB-C port (Sm8750DpClient.h) as IOMobileFramebuffer wants it told.
#pragma once
#include <Sm8750DpClient.h>
#include <Sm8750GpuScale.h>
#include "../Sm8750Dpu/Sm8750DpuFlipClient.h"

namespace gopexternal {

// Published while nothing is plugged in.
inline Sm8750DpDisplay nothing(uint32_t firstTimingId)
{
    Sm8750DpDisplay d;
    d.count = 1;
    d.modes[0] = {{1920, 88, 44, 148, 1080, 4, 5, 36, 148500, false, false}, firstTimingId, 60u << 16};   // CTA-861's 1080p60
    return d;
}

inline const Sm8750DpDisplay::Mode *findMode(const Sm8750DpDisplay &d, uint32_t id)
{
    for (uint32_t i = 0; i < d.count; ++i)
        if (d.modes[i].id == id) return &d.modes[i];
    return nullptr;
}

constexpr uint32_t hertz(const Sm8750DpDisplay::Mode &m) { return (m.refresh + 0x8000) >> 16; }

// Whether a flip leaves nothing to do. An output that does not run is owed nothing: when it starts, the frame of the moment is brought
// to it. Black is not offered twice either: there is no surface a retry could hold.
constexpr bool settled(bool frame, uint32_t result)
{
    return !frame || result == kSm8750DpuFlipShown || result == kSm8750DpuFlipPaused;
}

// The copy thread, after a non-GPU flip. A scaled desktop may need A2D again when the panel
// takes its pipes back. Keep one retired destination, never a front still being scanned.
// A cursor or a failed flip says nothing about the base. A reshow cannot retire a new front.
template <class Release>
void retireBlit(Sm8750GpuTarget &front, Sm8750GpuTarget &back, const Sm8750DpuFlipRequest &flip, bool scaled, Release release)
{
    if (flip.keepBase || flip.result != kSm8750DpuFlipShown) return;
    if (scaled && flip.latched && !back.owner) {
        back = front;
        front = {};
    }
    if (front.owner) release(front);
    if (!scaled && back.owner) release(back);
}

// EDID's word for the vendor's three letters.
constexpr uint32_t vendorNumber(const char (&v)[4]) { return (v[0] & 31u) << 10 | (v[1] & 31u) << 5 | (v[2] & 31u); }

// The largest picture of any mode: what a frame's source may measure.
struct Size {
    uint32_t width = 0, height = 0;
};
inline Size largest(const Sm8750DpDisplay &d)
{
    Size s;
    for (uint32_t i = 0; i < d.count; ++i) {
        if (d.modes[i].timing.width > s.width) s.width = d.modes[i].timing.width;
        if (d.modes[i].timing.height > s.height) s.height = d.modes[i].timing.height;
    }
    return s;
}

// WindowServer caches these at framebuffer startup, often with just the 1080p placeholder.
// The port handles Studio Display's full 3200..6400 source range independently of EDID and timing.
constexpr uint32_t kScale = kSm8750DpuExternalScale;
inline Size sourceLimit(const Sm8750DpDisplay &d)
{
    Size size = largest(d);
    if (size.width < 6400) size.width = 6400;
    if (size.height < 3600) size.height = 3600;
    return size;
}

struct Raster {
    uint32_t width, height;
    constexpr SurfacePixels pixels() const { return Sm8750GpuScale::output(width, height); }
    constexpr uint64_t allocation() const { return surfaceAlign(Sm8750GpuScale::bytes(pixels(), height), 4096); }
    constexpr bool valid() const { return Sm8750GpuScale::fits(width, height); }
    void describe(Sm8750DpuFlipRequest &r, void *buffer) const
    {
        const auto p = pixels();
        r.surface = r.memory = buffer;
        r.width = r.sourceWidth = width;
        r.height = r.sourceHeight = height;
        r.rowBytes = p.bytesPerRow;
        r.flagsBytes = p.flagsBytes;
        r.flagsRowBytes = p.flagsBytesPerRow;
        r.format = 0x42475241;   // BGRA
    }
};

// WindowServer keeps a display's arrangement and mode under its UUID; Apple's drivers too make it of the EDID's identity.
inline void uuid(const Sm8750DpDisplay &d, char (&out)[37])
{
    const uint32_t vendor = vendorNumber(d.vendor), size = uint32_t(d.widthMm) << 16 | d.heightMm;
    const uint32_t words[4] = {vendor << 16 | d.product, d.serial, uint32_t(d.week) << 24 | uint32_t(d.year) << 8, size};
    char *c = out;
    for (unsigned i = 0; i < 32; ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) *c++ = '-';
        *c++ = "0123456789ABCDEF"[words[i / 8] >> (28 - 4 * (i % 8)) & 15];
    }
    *c = 0;
}

}  // namespace gopexternal
