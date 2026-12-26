// SPDX-License-Identifier: BSD-2-Clause-Patent
// The display on the USB-C port (Sm8750DpClient.h) as IOMobileFramebuffer wants it told.
#pragma once
#include <Sm8750DpClient.h>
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

// Advertise the port budget even before plug so the placeholder cannot limit later modes.
// A GPU source can be larger than the physical frame mapped for scanout.
constexpr Size kSourceLimit{6400, 3600};
inline Size sourceLimit(const Sm8750DpDisplay &d)
{
    Size size = largest(d);
    if (size.width < kSourceLimit.width) size.width = kSourceLimit.width;
    if (size.height < kSourceLimit.height) size.height = kSourceLimit.height;
    return size;
}

// DisplayProductID-ae3e's first five scale-resolutions, relative to native pixels.
// Round logical points before doubling so each backing has an integral 2x desktop.
template <class Append>
bool recommendations(const Sm8750DpuTiming &native, Append append)
{
    constexpr unsigned ratios[][2] = {{5, 4}, {9, 8}, {1, 1}, {4, 5}, {5, 8}};
    Size last;
    for (const auto &ratio : ratios) {
        const auto backing = [&](uint32_t pixels) { return ((pixels * ratio[0] + ratio[1]) / (2 * ratio[1])) * 2; };
        const Size size{backing(native.width), backing(native.height)};
        if (!size.width || !size.height || size.width > kSourceLimit.width || size.height > kSourceLimit.height ||
            (size.width == last.width && size.height == last.height)) continue;
        const uint32_t pair[] = {__builtin_bswap32(size.width), __builtin_bswap32(size.height)};
        if (!append(pair, sizeof pair)) return false;
        last = size;
    }
    return true;
}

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
