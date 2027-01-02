#import "VirtualDisplayBridge.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <stdlib.h>

@interface MMCGVirtualDisplayMode : NSObject
@property(readonly, nonatomic) CGFloat refreshRate;
@property(readonly, nonatomic) NSUInteger width;
@property(readonly, nonatomic) NSUInteger height;
- (instancetype)initWithWidth:(NSUInteger)width height:(NSUInteger)height refreshRate:(CGFloat)refreshRate;
@end

@interface MMCGVirtualDisplaySettings : NSObject
@property(nonatomic) unsigned int hiDPI;
@property(retain, nonatomic) NSArray<MMCGVirtualDisplayMode *> *modes;
@end

@interface MMCGVirtualDisplayDescriptor : NSObject
@property(retain, nonatomic) dispatch_queue_t queue;
@property(retain, nonatomic) NSString *name;
@property(nonatomic) unsigned int maxPixelsWide;
@property(nonatomic) unsigned int maxPixelsHigh;
@property(nonatomic) CGSize sizeInMillimeters;
@property(nonatomic) unsigned int productID;
@property(nonatomic) unsigned int vendorID;
@property(nonatomic) unsigned int serialNum;
@property(copy, nonatomic) void (^terminationHandler)(id, id);
@end

@interface MMCGVirtualDisplay : NSObject
@property(readonly, nonatomic) CGDirectDisplayID displayID;
- (instancetype)initWithDescriptor:(MMCGVirtualDisplayDescriptor *)descriptor;
- (BOOL)applySettings:(MMCGVirtualDisplaySettings *)settings;
@end

struct MMVirtualDisplayHandle {
    CFTypeRef display_ref;  // Retained CGVirtualDisplay*
    uint32_t display_id;
};

static dispatch_queue_t mm_vd_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        q = dispatch_queue_create("com.macmirror.virtualdisplay", DISPATCH_QUEUE_SERIAL);
    });
    return q;
}

static BOOL mm_vd_apply_internal(MMCGVirtualDisplay *vd,
                                 uint32_t logical_w,
                                 uint32_t logical_h,
                                 bool hi_dpi) {
    Class setCls = NSClassFromString(@"CGVirtualDisplaySettings");
    Class modeCls = NSClassFromString(@"CGVirtualDisplayMode");
    if (!vd || !setCls || !modeCls) {
        return NO;
    }
    MMCGVirtualDisplayMode *mode =
        [[modeCls alloc] initWithWidth:logical_w height:logical_h refreshRate:60.0];
    if (!mode) {
        return NO;
    }
    MMCGVirtualDisplaySettings *settings = [[setCls alloc] init];
    settings.hiDPI = hi_dpi ? 1u : 0u;
    settings.modes = @[mode];
    return [vd applySettings:settings];
}

MMVirtualDisplayHandle *mm_vd_create(uint32_t logical_w,
                                     uint32_t logical_h,
                                     bool hi_dpi,
                                     uint32_t max_pixel_w,
                                     uint32_t max_pixel_h,
                                     const char *name) {
    @autoreleasepool {
        Class descCls = NSClassFromString(@"CGVirtualDisplayDescriptor");
        Class vdCls = NSClassFromString(@"CGVirtualDisplay");
        if (!descCls || !vdCls) {
            return NULL;
        }
        uint32_t req_pw = hi_dpi ? (logical_w * 2u) : logical_w;
        uint32_t req_ph = hi_dpi ? (logical_h * 2u) : logical_h;
        uint32_t max_w = (max_pixel_w >= req_pw) ? max_pixel_w : req_pw;
        uint32_t max_h = (max_pixel_h >= req_ph) ? max_pixel_h : req_ph;

        MMCGVirtualDisplayDescriptor *desc = [[descCls alloc] init];
        desc.queue = mm_vd_queue();
        desc.name = name ? [NSString stringWithUTF8String:name] : @"Mac Mirror Display";
        desc.maxPixelsWide = max_w;
        desc.maxPixelsHigh = max_h;
        // 96 DPI physical size approximation so macOS UI sizing looks natural.
        desc.sizeInMillimeters = CGSizeMake((CGFloat)logical_w * 25.4 / 96.0,
                                            (CGFloat)logical_h * 25.4 / 96.0);
        desc.vendorID = 0x4D4Du;  // 'MM'
        desc.productID = 0x0001u;
        desc.serialNum = 1u;

        MMCGVirtualDisplay *vd = [[vdCls alloc] initWithDescriptor:desc];
        if (!vd || vd.displayID == kCGNullDirectDisplay) {
            return NULL;
        }
        if (!mm_vd_apply_internal(vd, logical_w, logical_h, hi_dpi)) {
            return NULL;
        }

        MMVirtualDisplayHandle *handle =
            (MMVirtualDisplayHandle *)calloc(1, sizeof(MMVirtualDisplayHandle));
        if (!handle) {
            return NULL;
        }
        handle->display_id = vd.displayID;
        handle->display_ref = CFBridgingRetain(vd);
        return handle;
    }
}

bool mm_vd_apply(MMVirtualDisplayHandle *handle,
                 uint32_t logical_w,
                 uint32_t logical_h,
                 bool hi_dpi) {
    if (!handle || !handle->display_ref) {
        return false;
    }
    @autoreleasepool {
        MMCGVirtualDisplay *vd = (__bridge MMCGVirtualDisplay *)handle->display_ref;
        return mm_vd_apply_internal(vd, logical_w, logical_h, hi_dpi) ? true : false;
    }
}

uint32_t mm_vd_display_id(const MMVirtualDisplayHandle *handle) {
    if (!handle) {
        return 0u;
    }
    return handle->display_id;
}

bool mm_vd_set_main_display(uint32_t display_id) {
    if (display_id == kCGNullDirectDisplay) {
        return false;
    }
    if (CGMainDisplayID() == display_id) {
        return true;
    }
    CGDisplayConfigRef config = NULL;
    if (CGBeginDisplayConfiguration(&config) != kCGErrorSuccess || !config) {
        return false;
    }
    CGError err = CGConfigureDisplayOrigin(config, (CGDirectDisplayID)display_id, 0, 0);
    if (err != kCGErrorSuccess) {
        CGCancelDisplayConfiguration(config);
        return false;
    }
    err = CGCompleteDisplayConfiguration(config, kCGConfigureForSession);
    return (err == kCGErrorSuccess);
}

void mm_vd_destroy(MMVirtualDisplayHandle *handle) {
    if (!handle) {
        return;
    }
    @autoreleasepool {
        if (handle->display_ref) {
            CFRelease(handle->display_ref);
            handle->display_ref = NULL;
        }
        handle->display_id = 0u;
        free(handle);
    }
}
