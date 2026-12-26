// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import "profile.h"
static id property(io_service_t service,NSString *key) {
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(service,(__bridge CFStringRef)key,kCFAllocatorDefault,0));
}
static NSDictionary *live(unsigned *scaling,BOOL describe) {
    CGDirectDisplayID ids[12],ext=0;
    uint32_t n=0;
    if (CGGetOnlineDisplayList(12,ids,&n)!=kCGErrorSuccess) return nil;
    for (uint32_t i=0;i<n;i++) if (!CGDisplayIsBuiltin(ids[i]) && CGDisplayIsActive(ids[i])) {
        if(ext) return nil;
        ext=ids[i];
    }
    if (!ext) return nil;
    unsigned v=CGDisplayVendorNumber(ext),p=CGDisplayModelNumber(ext);
    for (uint32_t i=0;i<n;i++) if (CGDisplayIsBuiltin(ids[i]) &&
        v==CGDisplayVendorNumber(ids[i]) && p==CGDisplayModelNumber(ids[i])) return nil;
    io_service_t dp=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("Sm8750Dp"));
    if(!dp)return nil;
    NSString *port=property(dp,@"sm8750-dp");
    IOObjectRelease(dp);
    io_iterator_t it=0;
    if(IOServiceGetMatchingServices(kIOMainPortDefault,IOServiceMatching("NativeGopDisplay"),&it))return nil;
    NSDictionary *result=nil;
    io_service_t s;
    while ((s=IOIteratorNext(it))) {
        NSMutableDictionary *info=[NSMutableDictionary dictionary];
        for(NSString *key in @[@"IOMFBUUID",@"NativeGopDisplayRole",@"DisplayAttributes",@"DPTimingModeId",@"TimingElements",@"IOMFBMaxSrcPixels",@"IOMFBScalingLimits"])
            info[key]=property(s,key);
        IOObjectRelease(s);
        NSDictionary *profile=externalProfile(info,port);
        if(number(profile[@"DisplayVendorID"])!=v || number(profile[@"DisplayProductID"])!=p)continue;
        if(!profile)continue;
        if(result) {result=nil;break;}
        result=profile;
        *scaling=[info[@"IOMFBScalingLimits"][@"RGBLayer_MaxScale"] unsignedIntValue];
        if(describe) {
            printf("EDID %x/%x, timing %u, scale %u, logical 2x",v,p,[info[@"DPTimingModeId"] unsignedIntValue],*scaling);
            for(NSData *pair in profile[@"scale-resolutions"]) {
                uint32_t a[2]; [pair getBytes:a length:sizeof a];
                printf(" %ux%u",ntohl(a[0])/2,ntohl(a[1])/2);
            }
            puts("");fflush(stdout);
        }
    }
    IOObjectRelease(it);
    return result;
}
