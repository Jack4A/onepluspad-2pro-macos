// SPDX-License-Identifier: BSD-2-Clause-Patent
// The built-in panel's refresh rate where macOS has no choice of the user's to go by. macOS keeps a choice per combination of displays
// and starts a new one at the panel's highest rate, whatever the driver prefers. This agent starts it at 120 Hz, or at the rate the
// panel had when a display came or went. What the user then picks in System Settings stays theirs: each combination is touched once.
// While the pen is in hand the rate is 120 Hz: at 144 Hz the touch controller does not find it.
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <stdlib.h>
#include <string.h>

extern void watchExternal(IONotificationPortRef port, CFRunLoopTimerRef timer);
extern void checkExternal(void);
extern int reloadExternal(const char *expected);

#define SEEN CFSTR("DisplaysSeen")
#define PEN_IN_USE CFSTR("ErhaiPenInUse")
static double gRate = 120;
static io_service_t gTouch;
static bool gLowered;   // for the pen; macOS keeps the user's own rate meanwhile

static int byName(const void *a, const void *b)
{
    return (int)CFStringCompare(*(const CFStringRef *)a, *(const CFStringRef *)b, 0);
}

// The online displays' UUIDs in one string, and the built-in one among them (0: none).
static CFStringRef copyDisplays(CGDirectDisplayID *panel)
{
    CGDirectDisplayID ids[16];
    CFStringRef names[16];
    uint32_t count = 0, n = 0;
    *panel = 0;
    if (CGGetOnlineDisplayList(16, ids, &count)) return NULL;
    for (uint32_t i = 0; i < count; ++i) {
        CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(ids[i]);
        if (CGDisplayIsBuiltin(ids[i])) *panel = ids[i];
        if (!uuid) continue;
        names[n++] = CFUUIDCreateString(NULL, uuid);
        CFRelease(uuid);
    }
    qsort(names, n, sizeof names[0], byName);
    CFMutableStringRef all = CFStringCreateMutable(NULL, 0);
    for (uint32_t i = 0; i < n; ++i) {
        CFStringAppend(all, names[i]);
        CFRelease(names[i]);
    }
    return all;
}

static bool isRate(CGDisplayModeRef mode, double rate)
{
    const double d = CGDisplayModeGetRefreshRate(mode) - rate;
    return d > -1 && d < 1;
}

// The same size at another rate.
static bool setRate(CGDirectDisplayID panel, CGDisplayModeRef now, double rate, CGConfigureOption option)
{
    if (isRate(now, rate)) return true;
    const void *key = kCGDisplayShowDuplicateLowResolutionModes, *yes = kCFBooleanTrue;
    CFDictionaryRef options =
        CFDictionaryCreate(NULL, &key, &yes, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(panel, options);
    CFRelease(options);
    if (!modes) return false;
    bool done = false;
    for (CFIndex i = 0; i < CFArrayGetCount(modes) && !done; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        CGDisplayConfigRef config;
        if (!isRate(m, rate) || CGDisplayModeGetWidth(m) != CGDisplayModeGetWidth(now) ||
            CGDisplayModeGetPixelWidth(m) != CGDisplayModeGetPixelWidth(now) ||
            CGDisplayModeGetPixelHeight(m) != CGDisplayModeGetPixelHeight(now) || CGBeginDisplayConfiguration(&config))
            continue;
        if (CGConfigureDisplayWithDisplayMode(config, panel, m, NULL)) CGCancelDisplayConfiguration(config);
        else done = !CGCompleteDisplayConfiguration(config, option);
    }
    CFRelease(modes);
    return done;
}

static bool penInUse(void)
{
    CFTypeRef value = gTouch ? IORegistryEntryCreateCFProperty(gTouch, PEN_IN_USE, NULL, 0) : NULL;
    if (value) CFRelease(value);
    return value == kCFBooleanTrue;
}

static void settled(CFRunLoopTimerRef timer, void *context)
{
    (void)context;
    CGDirectDisplayID panel;
    CFStringRef displays = copyDisplays(&panel);
    CGDisplayModeRef now = displays && panel ? CGDisplayCopyDisplayMode(panel) : NULL;
    if (now && penInUse()) {
        gLowered |= !isRate(now, 120) && setRate(panel, now, 120, kCGConfigureForAppOnly);
    } else if (gLowered) {
        gLowered = false;
        CGRestorePermanentDisplayConfiguration();   // and once that has settled, here again
    } else if (now) {
        CFPropertyListRef old = CFPreferencesCopyAppValue(SEEN, kCFPreferencesCurrentApplication);
        CFMutableArrayRef seen = old && CFGetTypeID(old) == CFArrayGetTypeID() ? CFArrayCreateMutableCopy(NULL, 0, old)
                                                                              : CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
        if (CFArrayContainsValue(seen, CFRangeMake(0, CFArrayGetCount(seen)), displays)) {
            gRate = CGDisplayModeGetRefreshRate(now);
        } else if (setRate(panel, now, gRate, kCGConfigurePermanently)) {   // as a choice in System Settings
            CFArrayAppendValue(seen, displays);
            CFPreferencesSetAppValue(SEEN, seen, kCFPreferencesCurrentApplication);
            CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
        }
        CFRelease(seen);
        if (old) CFRelease(old);
    }
    CGDisplayModeRelease(now);
    if (displays) CFRelease(displays);
    if (timer) checkExternal();
}

// macOS tells a reconfiguration display by display and in more than one step: a second after the last word it is over.
static void changed(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *timer)
{
    (void)display;
    (void)flags;
    CFRunLoopTimerSetNextFireDate(timer, CFAbsoluteTimeGetCurrent() + 1);
}

static void touchSays(void *context, io_service_t service, natural_t type, void *argument)
{
    (void)service;
    (void)argument;
    if (type == kIOMessageServicePropertyChange) settled(NULL, context);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--reload-external")) return reloadExternal(argv[2]);
    if (argc != 1) return 1;
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1, 1e10, 0, 0, settled, NULL);
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopDefaultMode);
    if (CGDisplayRegisterReconfigurationCallback(changed, timer)) return 1;
    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    io_object_t interest;
    gTouch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ErhaiTouchHID"));
    if (gTouch) IOServiceAddInterestNotification(port, gTouch, kIOGeneralInterest, touchSays, NULL, &interest);
    watchExternal(port, timer);
    CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);
    CFRunLoopRun();
    return 0;
}
