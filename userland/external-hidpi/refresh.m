// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run in Aqua only. The daemon has no input channel from the agent.
#import "probe.m"
#import <notify.h>
#import <sys/xattr.h>
#import <sys/stat.h>
#import <sys/wait.h>
#import <spawn.h>
#import <dlfcn.h>
#import <unistd.h>
#import <crt_externs.h>

static CGDirectDisplayID secondary(void) {
    CGDirectDisplayID ids[2],ext=0;
    uint32_t n=0;
    if(CGGetOnlineDisplayList(0,NULL,&n) || n!=2 ||
       CGGetOnlineDisplayList(2,ids,&n) || n!=2)return 0;
    for(unsigned i=0;i<n;i++){
        if(!CGDisplayIsActive(ids[i]) || CGDisplayIsInMirrorSet(ids[i]) || CGDisplayIsAsleep(ids[i]))return 0;
        if(CGDisplayIsBuiltin(ids[i])){if(!CGDisplayIsMain(ids[i]))return 0;}
        else if(!CGDisplayIsMain(ids[i]))ext=ids[i];
        else return 0;
    }
    return ext;
}
static BOOL published(NSDictionary *p) {
    NSString *path=[NSString stringWithFormat:@"/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-%x/DisplayProductID-%x",
          number(p[@"DisplayVendorID"]),number(p[@"DisplayProductID"])];
    struct stat st;
    const char *f=path.fileSystemRepresentation;
    if(lstat(f,&st) || !S_ISREG(st.st_mode) || st.st_uid || (st.st_mode & 0022) ||
       st.st_nlink!=1 || st.st_size<1 || st.st_size>16384)return NO;
    NSMutableData *xml=[NSMutableData dataWithLength:(NSUInteger)st.st_size];
    if(getxattr(f,"org.erhai.hidpi.generated",xml.mutableBytes,xml.length,0,XATTR_NOFOLLOW)!=st.st_size ||
       ![xml isEqual:[NSData dataWithContentsOfFile:path]])return NO;
    NSDictionary *saved=dictionary([NSPropertyListSerialization propertyListWithData:xml options:0 format:NULL error:nil]);
    for(NSString *key in p)if(![saved[key] isEqual:p[key]])return NO;
    return YES;
}
static BOOL loaded(CGDirectDisplayID d,NSDictionary *p) {
    NSDictionary *opts=@{(__bridge NSString*)kCGDisplayShowDuplicateLowResolutionModes:@YES};
    NSArray *modes=CFBridgingRelease(CGDisplayCopyAllDisplayModes(d,(__bridge CFDictionaryRef)opts));
    if(!modes.count)return YES; // Not ready for configuration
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
        if(!found)return NO;
    }
    return YES;
}
static NSDictionary *needed(CGDirectDisplayID d) {
    if(!d)return nil;
    unsigned scale=0;
    NSDictionary *p=live(&scale,NO);
    if(!p || scale!=2 || !published(p) || loaded(d,p) || secondary()!=d ||
       CGDisplayVendorNumber(d)!=number(p[@"DisplayVendorID"]) ||
       CGDisplayModelNumber(d)!=number(p[@"DisplayProductID"]))return nil;
    return p;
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
static int reload(void) {
    CGDirectDisplayID ext=secondary();
    NSDictionary *p=needed(ext);
    if(!p)return 0;
    void *sky=dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",RTLD_LAZY);
    Enable fn=sky?dlsym(sky,"SLSConfigureDisplayEnabled"):NULL;
    if(!fn || secondary()!=ext || apply(fn,ext,false))return 1;
    usleep(600000);
    if(CGDisplayIsBuiltin(ext) || CGDisplayVendorNumber(ext)!=number(p[@"DisplayVendorID"]) ||
       CGDisplayModelNumber(ext)!=number(p[@"DisplayProductID"]))return 2;
    return apply(fn,ext,true)?3:0;
}

static void schedule(void);
static void evaluate(void) {
    static NSMutableSet *tried;
    static NSString *identity;
    CGDirectDisplayID ext=secondary();
    if(!ext){
        io_service_t dp=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("Sm8750Dp"));
        if(dp){
            NSString *wire=property(dp,@"sm8750-dp");
            if([wire isKindOfClass:NSString.class] && ![wire hasPrefix:@"active: "])identity=nil;
            IOObjectRelease(dp);
        }
        return;
    }
    NSDictionary *p=needed(ext);
    if(!p)return;
    NSString *key=[NSString stringWithFormat:@"%@/%@",p[@"DisplayVendorID"],p[@"DisplayProductID"]];
    if(![identity isEqual:key]){identity=key;tried=[NSMutableSet set];}
    // A restored physical timing can change the shape once. Never repeat a
    // profile or enter a feedback loop when the OS filters a candidate.
    if(tried.count>=2 || [tried containsObject:p])return;
    [tried addObject:p];
    char *cmd[]={"/opt/erhai/libexec/erhai-external-refresh","--reload",NULL};
    pid_t pid;
    if(posix_spawn(&pid,cmd[0],NULL,NULL,cmd,*_NSGetEnviron()))return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
        int status;
        while(waitpid(pid,&status,0)<0 && errno==EINTR){}
        dispatch_async(dispatch_get_main_queue(),^{schedule();});
    });
}
static void schedule(void){
    static unsigned revision;
    unsigned current=++revision;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,900*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
        @autoreleasepool {if(current==revision)evaluate();}
    });
}
static void changed(CGDirectDisplayID d,CGDisplayChangeSummaryFlags flags,void *context){
    if(!(flags&kCGDisplayBeginConfigurationFlag))dispatch_async(dispatch_get_main_queue(),^{schedule();});
}
int main(int argc,char **argv){@autoreleasepool{
    if(!geteuid())return 1;
    if(argc==2 && !strcmp(argv[1],"--reload"))return reload();
    if(argc==2 && !strcmp(argv[1],"--check")){
        unsigned s=0;NSDictionary *p=live(&s,NO);
        CGDirectDisplayID d=secondary();
        printf("secondary=%u managed=%d loaded=%d refresh=%d\n",d,p && published(p),d && p && loaded(d,p),needed(d)!=nil);
        return 0;
    }
    if(argc!=1)return 2;
    int token=0;
    if(notify_register_dispatch("org.erhai.external-hidpi.ready",&token,dispatch_get_main_queue(),^(int t){schedule();}) ||
       CGDisplayRegisterReconfigurationCallback(changed,NULL))return 3;
    schedule();
    CFRunLoopRun();
    return 0;
}}
