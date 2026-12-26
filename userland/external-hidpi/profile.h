// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#include <arpa/inet.h>

static NSDictionary *dictionary(id a) { return [a isKindOfClass:NSDictionary.class] ? a : nil; }
static NSArray *array(id a) { return [a isKindOfClass:NSArray.class] ? a : nil; }
static unsigned number(id a) {
    if (![a isKindOfClass:NSNumber.class] || [a unsignedLongLongValue]>UINT32_MAX) return 0;
    unsigned n=[a unsignedIntValue];
    return [a isEqual:@(n)] ? n : 0;
}

// Agree on the timing ID, the actual DP stream and the monitor identity.
// The name in Sm8750Dp::publish may contain spaces. Match the last raster before the clock.
static NSDictionary *profileFor(NSDictionary *fb, NSString *port, unsigned vendor, unsigned product) {
    NSDictionary *attrs=dictionary(fb[@"DisplayAttributes"]);
    NSDictionary *props=dictionary(attrs[@"ProductAttributes"]);
    unsigned idn=number(fb[@"DPTimingModeId"]);
    if(!vendor || vendor>0x7fff || !product || product>UINT16_MAX ||
       number(props[@"LegacyManufacturerID"])!=vendor || number(props[@"ProductID"])!=product || !idn)return nil;
    NSString *manufacturer=props[@"ManufacturerID"];
    if(![manufacturer isKindOfClass:NSString.class] || manufacturer.length!=3)return nil;
    unsigned v=0;
    for(int i=0;i<3;i++) {
        unichar ch=[manufacturer characterAtIndex:i];
        if(ch<'A' || ch>'Z')return nil;
        v=(v<<5)+(ch-'A'+1);
    }
    if(v!=vendor)return nil;
    unsigned w=0,h=0,count=0;
    for(id x in array(fb[@"TimingElements"])) {
        NSDictionary *t=dictionary(x);
        if(number(t[@"ID"])!=idn)continue;
        count++;
        w=number(dictionary(t[@"HorizontalAttributes"])[@"Active"]);
        h=number(dictionary(t[@"VerticalAttributes"])[@"Active"]);
    }
    if(count!=1 || !w || !h || w>UINT16_MAX || h>UINT16_MAX ||
       ![port isKindOfClass:NSString.class] || ![port hasPrefix:@"active: "])return nil;
    NSRange clock=[port rangeOfString:@" kHz" options:NSBackwardsSearch];
    if(clock.location==NSNotFound)return nil;
    NSString *before=[port substringToIndex:clock.location];
    NSRange sep=[before rangeOfString:@", " options:NSBackwardsSearch];
    if(sep.location==NSNotFound || ![[before substringToIndex:sep.location] hasSuffix:
        [NSString stringWithFormat:@" %ux%u",w,h]])return nil;
    NSDictionary *limit=dictionary(fb[@"IOMFBMaxSrcPixels"]);
    unsigned maxW=number(array(limit[@"MaxSrcRectWidthForPipe"]).firstObject);
    unsigned maxH=number(array(limit[@"MaxSrcRectHeightForPipe"]).firstObject);
    unsigned maxArea=number(limit[@"MaxSrcRectTotal"]);
    // NativeGopDisplay publishes the first EDID timing as the native raster.
    // CoreDisplay needs that panel size even when the active stream differs.
    NSDictionary *first=dictionary(array(fb[@"TimingElements"]).firstObject);
    unsigned nw=number(attrs[@"NativeFormatHorizontalPixels"]);
    unsigned nh=number(attrs[@"NativeFormatVerticalPixels"]);
    if(!nw || !nh || nw>maxW || nh>maxH || (uint64_t)nw*nh>maxArea ||
       nw!=number(dictionary(first[@"HorizontalAttributes"])[@"Active"]) ||
       nh!=number(dictionary(first[@"VerticalAttributes"])[@"Active"]))return nil;
    uint32_t native[2]={htonl(nw),htonl(nh)};
    // MonitorPanel trims the extremes on dense displays. Keep the wide
    // range and supply the intermediate 7/8 and 3/4 steps for its five tiles.
    const unsigned factors[][2]={{5,4},{9,8},{1,1},{7,8},{4,5},{3,4},{5,8}};
    NSMutableArray *sizes=[NSMutableArray array];
    for(size_t i=0;i<sizeof factors/sizeof factors[0];i++) {
        unsigned a=factors[i][0],b=factors[i][1];
        unsigned x=(w*a+b)/(2*b)*2,y=(h*a+b)/(2*b)*2;
        if(!x || !y || x>maxW || y>maxH || (uint64_t)x*y>maxArea)continue;
        uint32_t pair[2]={htonl(x),htonl(y)};
        NSData *size=[NSData dataWithBytes:pair length:sizeof pair];
        if([sizes containsObject:size])return nil;
        [sizes addObject:size];
    }
    if(sizes.count<5 || w>maxW || h>maxH || (uint64_t)w*h>maxArea)return nil;
    return @{@"DisplayVendorID":@(vendor),@"DisplayProductID":@(product),
             @"DisplayPixelDimensions":[NSData dataWithBytes:native length:sizeof native],
             @"IOGFlags":@4,@"scale-resolutions":sizes};
}
static inline NSDictionary *externalProfile(NSDictionary *fb,NSString *port) {
    if(![fb[@"NativeGopDisplayRole"] isEqual:@"external"] ||
       number(dictionary(fb[@"IOMFBScalingLimits"])[@"RGBLayer_MaxScale"])!=2)return nil;
    NSString *uid=fb[@"IOMFBUUID"];
    if(![uid isKindOfClass:NSString.class] || ![[NSUUID alloc] initWithUUIDString:uid])return nil;
    NSDictionary *p=dictionary(dictionary(fb[@"DisplayAttributes"])[@"ProductAttributes"]);
    unsigned v=number(p[@"LegacyManufacturerID"]),m=number(p[@"ProductID"]);
    if(![uid.uppercaseString hasPrefix:[NSString stringWithFormat:@"%04X%04X-",v,m]])return nil;
    return profileFor(fb,port,v,m);
}
