// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "SurfacePixels.h"
#include "Sm8750DpuOutput.h"

// Private to the display's presentation thread and Sm8750Gpu. A null request releases one target.
constexpr const char *kSm8750GpuScale = "sm8750-gpu-scale";
struct Sm8750GpuTarget {
    void *owner = nullptr, *memory = nullptr;
};

struct Sm8750GpuScale {
    struct Box {
        int32_t x, y, w, h;
        bool within(uint32_t width, uint32_t height) const
        {
            return x >= 0 && y >= 0 && w > 0 && h > 0 && int64_t(x) + w <= width && int64_t(y) + h <= height;
        }
    };
    void *surface;
    SurfacePixels pixels;
    uint32_t width, height, outWidth, outHeight;
    Box src, dst;

    // The physical raster always has room for UBWC. The same tile layout feeds A2D and DPU.
    static constexpr SurfacePixels output(uint32_t w, uint32_t h)
    {
        return surfacePixels({0, w, h, 0, 4, 1, SurfaceCompressionAgx, 1, UINT64_MAX});
    }
    static constexpr uint64_t bytes(const SurfacePixels &p, uint32_t h)
    {
        return p.offset + p.bytesPerRow * (p.flagsBytes ? surfaceAlign(h, 16) : h);
    }
    static constexpr bool fits(uint32_t w, uint32_t h)
    {
        // DpuFlip.h checkSurface reserves a page and DpuSmmu.h's four guard pages in each external slot.
        return w >= 64 && w <= 2 * kSm8750DpuMixerWidth && h && h <= 8192 &&
               bytes(output(w, h), h) + 5 * 4096 <= kSm8750DpuExternalSlotBytes;
    }
    bool valid(uint64_t room) const
    {
        const auto &p = pixels;
        if (width > 8192 || height > 8192 || !fits(outWidth, outHeight) ||
            !src.within(width, height) || !dst.within(outWidth, outHeight) || p.bytesPerPixel != 4 ||
            p.offset > room || p.offset % 64 || p.bytesPerRow < width * 4 || p.bytesPerRow > 65535 || p.bytesPerRow % 64)
            return false;
        const auto tiled = output(width, height);
        if (p.flagsBytes || p.flagsBytesPerRow) {
            if (!tiled.flagsBytes || p.offset % 4096 || p.offset < p.flagsBytes || p.bytesPerRow != tiled.bytesPerRow ||
                p.flagsBytes != tiled.flagsBytes || p.flagsBytesPerRow != tiled.flagsBytesPerRow)
                return false;
        }
        return p.bytesPerRow * (p.flagsBytes ? surfaceAlign(height, 16) : height) <= room - p.offset;
    }
};
