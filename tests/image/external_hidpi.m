// SPDX-License-Identifier: BSD-2-Clause-Patent
// On macOS, compile with clang -fobjc-arc -framework Foundation -Iuserland/external-hidpi tests/image/external_hidpi.m
#import "profile.h"
#include <assert.h>

static NSDictionary *timing(unsigned i, unsigned width, unsigned height) {
    return @{@"ID": @(i), @"HorizontalAttributes": @{@"Active": @(width)}, @"VerticalAttributes": @{@"Active": @(height)}};
}

static void check(unsigned w, unsigned h, unsigned activeHeight) {
    NSMutableDictionary *attrs = [@{@"ProductAttributes": @{@"ManufacturerID": @"XYZ", @"LegacyManufacturerID": @25402,
                                                            @"ProductID": @777},
                                     @"NativeFormatHorizontalPixels": @(w), @"NativeFormatVerticalPixels": @(h)} mutableCopy];
    NSMutableDictionary *fb = [@{@"DisplayAttributes": attrs, @"DPTimingModeId": @8,
        @"TimingElements": @[timing(9, w, h), timing(8, w, activeHeight)],
        @"IOMFBMaxSrcPixels": @{@"MaxSrcRectWidthForPipe": @[@6400], @"MaxSrcRectHeightForPipe": @[@3600],
                                @"MaxSrcRectTotal": @23040000}} mutableCopy];
    NSString *wire = [NSString stringWithFormat:@"active: Test %ux%u, 594000 kHz", w, activeHeight];
    NSDictionary *p = profileFor(fb, wire, 25402, 777);
    uint32_t native[] = {htonl(w), htonl(h)}, current[] = {htonl(w), htonl(activeHeight)};
    assert([p[@"DisplayPixelDimensions"] isEqual:[NSData dataWithBytes:native length:sizeof native]]);
    assert([p[@"scale-resolutions"][2] isEqual:[NSData dataWithBytes:current length:sizeof current]]);
    assert([p[@"scale-resolutions"] count] == 7);
    attrs[@"NativeFormatVerticalPixels"] = @(h - 1);
    assert(!profileFor(fb, wire, 25402, 777));
    [attrs removeObjectForKey:@"NativeFormatVerticalPixels"];
    assert(!profileFor(fb, wire, 25402, 777));
    attrs[@"NativeFormatVerticalPixels"] = @3700;
    fb[@"TimingElements"] = @[timing(9, w, 3700), timing(8, w, activeHeight)];
    assert(!profileFor(fb, wire, 25402, 777));
}
int main(void) { @autoreleasepool {
    check(3840, 2400, 2160);
    check(3840, 2400, 2400);
    check(3840, 2160, 2160);
    check(5120, 2880, 2880);
    check(3440, 1440, 1440);
    puts("PASS preferred raster, active scales, missing, inconsistent and oversized dimensions");
}}
