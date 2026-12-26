// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <IOKit/IOKitLib.h>
#import "profile.h"
#import "storage.h"
#import <notify.h>

static id get(io_service_t s,NSString *name) {
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(s,(__bridge CFStringRef)name,0,0));
}
// No GUI session or requests from unprivileged processes. Use the external service only.
static NSDictionary *observe(io_service_t fb,io_service_t dp) {
    NSString *wire=get(dp,@"sm8750-dp");
    if(![wire isKindOfClass:NSString.class] || ![wire hasPrefix:@"active: "])return nil;
    NSMutableDictionary *snapshot=[NSMutableDictionary dictionary];
    for(NSString *name in @[@"IOMFBUUID",@"NativeGopDisplayRole",@"DisplayAttributes",@"DPTimingModeId",
                            @"TimingElements",@"IOMFBMaxSrcPixels",@"IOMFBScalingLimits"])
        snapshot[name]=get(fb,name);
    NSDictionary *p=externalProfile(snapshot,wire);
    if(!p || ![wire isEqual:get(dp,@"sm8750-dp")] ||
       ![snapshot[@"IOMFBUUID"] isEqual:get(fb,@"IOMFBUUID")] ||
       ![snapshot[@"DPTimingModeId"] isEqual:get(fb,@"DPTimingModeId")])return nil;
    return p;
}
static io_service_t external(void) {
    io_iterator_t it=0;
    if(IOServiceGetMatchingServices(kIOMainPortDefault,IOServiceMatching("NativeGopDisplay"),&it))return 0;
    io_service_t s,match=0;
    while((s=IOIteratorNext(it))){
        if(![get(s,@"NativeGopDisplayRole") isEqual:@"external"]){IOObjectRelease(s);continue;}
        if(match){IOObjectRelease(s);IOObjectRelease(match);match=0;break;}
        match=s;
    }
    IOObjectRelease(it);
    return match;
}
int main(int argc,char **argv) { @autoreleasepool {
    BOOL check=argc==2 && !strcmp(argv[1],"--check");
    if(!check && (argc!=1 || geteuid()!=0))return 1;
    umask(022);
    io_service_t dp=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("Sm8750Dp"));
    io_service_t fb=external();
    if(!dp || !fb)return 2;
    NSArray *last=nil;
    do { @autoreleasepool {
        NSString *wire=get(dp,@"sm8750-dp");
        if(![wire isKindOfClass:NSString.class] || ![wire hasPrefix:@"active: "]) {
            if(check)return 3;
            last=nil;
            sleep(1);
            continue;
        }
        NSArray *now=@[wire,get(fb,@"IOMFBUUID")?:@"",get(fb,@"DPTimingModeId")?:@0];
        if(![last isEqual:now]){
            NSDictionary *p=observe(fb,dp);
            if(!p){if(check)return 3;last=nil;sleep(1);continue;}
            if(!check){
                usleep(250000);
                if(![p isEqual:observe(fb,dp)])continue;
            }
            unsigned vendor=number(p[@"DisplayVendorID"]),product=number(p[@"DisplayProductID"]);
            printf("external %04x/%04x",vendor,product);
            for(NSData *size in p[@"scale-resolutions"]){
                uint32_t v[2];[size getBytes:v length:sizeof v];
                printf(" %ux%u",ntohl(v[0])/2,ntohl(v[1])/2);
            }
            puts("");fflush(stdout);
            if(check)return 0;
            // A working project override (including the effective built-in identity) is reserved.
            NSString *reserved=[NSString stringWithFormat:
              @"/opt/erhai/share/Displays/Contents/Resources/Overrides/DisplayVendorID-%x/DisplayProductID-%x",vendor,product];
            struct stat st;
            if(!lstat(reserved.fileSystemRepresentation,&st) || errno!=ENOENT ||
               !manage(p,@"/Library/Displays",NO,NO))
                NSLog(@"External override preserved, no automatic change.");
            else notify_post("org.erhai.external-hidpi.ready");
            fflush(stdout);
            last=now;
        }
        sleep(1);
    }}while(!check);
    return 0;
}}
