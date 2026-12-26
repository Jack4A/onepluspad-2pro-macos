// SPDX-License-Identifier: BSD-2-Clause-Patent
// Part of the existing panel-rate Aqua agent. Run the temporary enable/disable
// configuration only in a child, so it cannot outlive that operation.
#import "live.h"
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOMessage.h>
#import <sys/wait.h>
#import <spawn.h>
#import <dlfcn.h>
#import <unistd.h>
#import <crt_externs.h>

// A primary or mirrored external display can be provisioned for its next
// connection. Only an awake secondary in an extended desktop can be toggled.
static CGDirectDisplayID display(BOOL reload) {
    CGDirectDisplayID ids[2], ext = 0;
    uint32_t n = 0, count = 0;
    if (CGGetOnlineDisplayList(0, NULL, &count) || count > 2 || !count ||
        CGGetOnlineDisplayList(2, ids, &n) || count != n || (reload && n != 2)) return 0;
    for (unsigned i = 0; i < n; ++i) {
        if (reload && (!CGDisplayIsActive(ids[i]) || CGDisplayIsInMirrorSet(ids[i]) ||
                       CGDisplayIsAsleep(ids[i]) || !!CGDisplayIsBuiltin(ids[i]) != !!CGDisplayIsMain(ids[i]))) return 0;
        if (!CGDisplayIsBuiltin(ids[i])) {
            if (ext || CGDisplayIsAsleep(ids[i])) return 0;
            ext = ids[i];
        }
    }
    for (unsigned i = 0; ext && i < n; ++i)
        if (CGDisplayIsBuiltin(ids[i]) && CGDisplayVendorNumber(ids[i]) == CGDisplayVendorNumber(ext) &&
            CGDisplayModelNumber(ids[i]) == CGDisplayModelNumber(ext)) return 0;
    return ext;
}

typedef enum { Pending, Incomplete, Loaded } Modes;
static Modes modesFor(CGDirectDisplayID d,NSDictionary *p) {
    NSDictionary *opts=@{(__bridge NSString*)kCGDisplayShowDuplicateLowResolutionModes:@YES};
    NSArray *modes=CFBridgingRelease(CGDisplayCopyAllDisplayModes(d,(__bridge CFDictionaryRef)opts));
    if(!modes.count)return Pending;
    for(NSData *item in p[@"scale-resolutions"]){
        uint32_t xy[2];[item getBytes:xy length:sizeof xy];
        size_t x=ntohl(xy[0]),y=ntohl(xy[1]);
        BOOL found=NO;
        for(id m in modes){
            CGDisplayModeRef r=(__bridge CGDisplayModeRef)m;
            if(CGDisplayModeGetPixelWidth(r)==x && CGDisplayModeGetPixelHeight(r)==y &&
               CGDisplayModeGetWidth(r)*2==x && CGDisplayModeGetHeight(r)*2==y &&
               CGDisplayModeIsUsableForDesktopGUI(r)){found=YES;break;}
        }
        if(!found)return Incomplete;
    }
    return Loaded;
}
static NSDictionary *current(CGDirectDisplayID d, NSString **connection, CacheState *state) {
    if (!d || !geteuid()) return nil;
    NSDictionary *p = live(connection);
    if (!p || display(NO) != d || CGDisplayVendorNumber(d) != number(p[@"DisplayVendorID"]) ||
        CGDisplayModelNumber(d) != number(p[@"DisplayProductID"])) return nil;
    *state = cacheState([@"/Library/Displays" stringByAppendingPathComponent:relativePath(p)], p, NULL);
    return p;
}

static NSString *target(NSString *connection, CGDirectDisplayID d, NSDictionary *p) {
    NSMutableString *key = [NSMutableString stringWithFormat:@"%@/%u", connection, d];
    [key appendFormat:@"/%@", [p[@"DisplayPixelDimensions"] base64EncodedStringWithOptions:0]];
    for (NSData *pair in p[@"scale-resolutions"]) [key appendFormat:@"/%@", [pair base64EncodedStringWithOptions:0]];
    return key;
}

typedef CGError (*Enable)(CGDisplayConfigRef, CGDirectDisplayID, bool);
static CGError apply(Enable enable,CGDirectDisplayID d,bool on){
    CGDisplayConfigRef cfg=NULL;
    CGError e=CGBeginDisplayConfiguration(&cfg);
    if(e)return e;
    e=enable(cfg,d,on);
    if(e){CGCancelDisplayConfiguration(cfg);return e;}
    return CGCompleteDisplayConfiguration(cfg,kCGConfigureForAppOnly);
}
// Always exit after toggling. The scope of both changes ends with this child.
int reloadExternal(const char *expected) { @autoreleasepool {
    CGDirectDisplayID ext=display(YES);
    CacheState state;
    NSString *connection = nil;
    NSDictionary *p = current(ext, &connection, &state);
    if (!p || state != Current || modesFor(ext, p) != Incomplete || strcmp(expected, target(connection, ext, p).UTF8String)) return 1;
    void *sky=dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",RTLD_LAZY);
    Enable fn=sky?dlsym(sky,"SLSConfigureDisplayEnabled"):NULL;
    if(!fn || display(YES)!=ext)return 1;
    if(apply(fn,ext,false))return 2;
    // Empirical on the tested desktop. Process exit ends both temporary changes.
    usleep(600000);
    if(CGDisplayIsBuiltin(ext) || CGDisplayVendorNumber(ext)!=number(p[@"DisplayVendorID"]) ||
       CGDisplayModelNumber(ext)!=number(p[@"DisplayProductID"]))return 2;
    return apply(fn,ext,true)?3:0;
}}

static CFRunLoopTimerRef timer;
static void schedule(void) {
    CFRunLoopTimerSetNextFireDate(timer, CFAbsoluteTimeGetCurrent() + 1);
}
static void linkChanged(void *context, io_service_t service, natural_t type, void *arg) {
    (void)context; (void)service; (void)arg;
    if (type == kIOMessageServicePropertyChange) schedule();
}

void watchExternal(IONotificationPortRef port, CFRunLoopTimerRef settled) {
    timer = settled;
    io_service_t dp = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Dp"));
    if (dp) {
        static io_object_t interest;
        IOServiceAddInterestNotification(port, dp, kIOGeneralInterest, linkChanged, NULL, &interest);
        IOObjectRelease(dp);
    }
    static int token;
    notify_register_dispatch(READY, &token, dispatch_get_main_queue(), ^(int t) { (void)t; schedule(); });
}

void checkExternal(void) { @autoreleasepool {
    static BOOL busy, deferred;
    static NSString *attachment;
    static NSMutableSet *tried;
    if (busy) { deferred = YES; return; }
    NSString *connection = nil;
    CGDirectDisplayID ext = display(NO);
    CacheState state;
    NSDictionary *p = current(ext, &connection, &state);
    if (!p || state == Preserve) return;
    if (state != Current) {
        notify_post(REQUEST);
        return;
    }
    if (display(YES) != ext) return;
    Modes modes = modesFor(ext, p);
    if (modes == Pending) return;
    // A stable, fully loaded mode ends the transition. A subsequent user
    // change back to an earlier raster on the same cable is a new transition.
    if (modes == Loaded) { [tried removeAllObjects]; return; }

    // Do not clear this guard when the screen goes dark during the reload itself.
    if (![attachment isEqual:connection]) {
        attachment = connection;
        tried = [NSMutableSet set];
    }
    if ([tried containsObject:p]) return;
    NSString *key = target(connection, ext, p);
    char *cmd[] = {"/opt/erhai/libexec/erhai-panel-rate", "--reload-external", (char *)key.UTF8String, NULL};
    pid_t pid;
    if (posix_spawn(&pid, cmd[0], NULL, NULL, cmd, *_NSGetEnviron())) return;
    busy = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int status;
        pid_t result;
        do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
        // Only exit 1 proves the child stopped before a configuration attempt.
        // Even a failed enable can trigger CG callbacks on AppOnly rollback.
        BOOL attempted = !(result == pid && WIFEXITED(status) && WEXITSTATUS(status) == 1);
        dispatch_async(dispatch_get_main_queue(), ^{
            busy = NO;
            if (attempted) [tried addObject:p];
            if (attempted || deferred) schedule();
            deferred = NO;
        });
    });
}}
