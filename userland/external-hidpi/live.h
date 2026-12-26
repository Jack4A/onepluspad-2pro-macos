// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <IOKit/IOKitLib.h>
#import <notify.h>
#import "profile.h"
#import <sys/stat.h>
#import <sys/xattr.h>
#import <unistd.h>

#define REQUEST "org.erhai.external-hidpi.request"
#define READY "org.erhai.external-hidpi.ready"
#define STAMP "org.erhai.hidpi.generated"

static id property(io_service_t s, NSString *name) {
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(s, (__bridge CFStringRef)name, NULL, 0));
}

// The board has one external head. Never pick an arbitrary member of an ambiguous set.
static io_service_t external(void) {
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("NativeGopDisplay"), &it)) return 0;
    io_service_t s, match = 0;
    while ((s = IOIteratorNext(it))) {
        if (![property(s, @"NativeGopDisplayRole") isEqual:@"external"]) { IOObjectRelease(s); continue; }
        if (match) { IOObjectRelease(s); IOObjectRelease(match); match = 0; break; }
        match = s;
    }
    IOObjectRelease(it);
    return match;
}

// The writer derives this itself. The notification carries no path, EDID or other input.
static NSDictionary *live(NSString **connection) {
    io_service_t dp = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Dp"));
    if (!dp) return nil;
    NSNumber *generation = property(dp, @"sm8750-dp-plugs");
    NSString *wire = property(dp, @"sm8750-dp");
    io_service_t fb = external();
    NSDictionary *p = nil;
    if (fb && [generation isKindOfClass:NSNumber.class]) {
        NSMutableDictionary *info = [NSMutableDictionary dictionary];
        for (NSString *key in @[@"IOMFBUUID", @"NativeGopDisplayRole", @"DisplayAttributes", @"DPTimingModeId",
                                 @"TimingElements", @"IOMFBMaxSrcPixels", @"IOMFBScalingLimits"])
            info[key] = property(fb, key);
        p = externalProfile(info, wire);
        if (![wire isEqual:property(dp, @"sm8750-dp")] || ![generation isEqual:property(dp, @"sm8750-dp-plugs")] ||
            ![info[@"IOMFBUUID"] isEqual:property(fb, @"IOMFBUUID")] ||
            ![info[@"DPTimingModeId"] isEqual:property(fb, @"DPTimingModeId")]) p = nil;
        if (p) *connection = [NSString stringWithFormat:@"%@/%@/%@", generation, p[@"DisplayVendorID"], p[@"DisplayProductID"]];
    }
    if (fb) IOObjectRelease(fb);
    IOObjectRelease(dp);
    return p;
}

static NSString *relativePath(NSDictionary *p) {
    return [NSString stringWithFormat:@"Contents/Resources/Overrides/DisplayVendorID-%x/DisplayProductID-%x",
            number(p[@"DisplayVendorID"]), number(p[@"DisplayProductID"])];
}

// Never claim a link, user override, built-in product or manually edited file.
typedef enum { Preserve, Missing, Stale, Current } CacheState;
static CacheState cacheState(NSString *path, NSDictionary *p, NSDictionary **saved) {
    struct stat st;
    const char *f = path.fileSystemRepresentation;
    if (lstat(f, &st)) return errno == ENOENT ? Missing : Preserve;
    if (!S_ISREG(st.st_mode) || st.st_uid || (st.st_mode & 0022) || st.st_nlink != 1 ||
        st.st_size < 1 || st.st_size > 16384) return Preserve;
    NSMutableData *xml = [NSMutableData dataWithLength:(NSUInteger)st.st_size];
    if (getxattr(f, STAMP, xml.mutableBytes, xml.length, 0, XATTR_NOFOLLOW) != st.st_size ||
        ![xml isEqual:[NSData dataWithContentsOfFile:path]]) return Preserve;
    NSDictionary *disk = dictionary([NSPropertyListSerialization propertyListWithData:xml options:0 format:NULL error:nil]);
    if (![disk[@"DisplayVendorID"] isEqual:p[@"DisplayVendorID"]] ||
        ![disk[@"DisplayProductID"] isEqual:p[@"DisplayProductID"]]) return Preserve;
    if (saved) *saved = disk;
    for (NSString *key in p) if (![disk[key] isEqual:p[key]]) return Stale;
    return Current;
}
