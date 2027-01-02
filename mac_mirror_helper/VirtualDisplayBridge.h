#ifndef MAC_MIRROR_VIRTUAL_DISPLAY_BRIDGE_H
#define MAC_MIRROR_VIRTUAL_DISPLAY_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MMVirtualDisplayHandle MMVirtualDisplayHandle;

// Creates a macOS CGVirtualDisplay with the requested logical dimensions and HiDPI flag.
// When hi_dpi is true, backing pixels are (logical_w * 2) x (logical_h * 2).
// Returns NULL if CGVirtualDisplay is unavailable or creation fails.
MMVirtualDisplayHandle *mm_vd_create(uint32_t logical_w,
                                     uint32_t logical_h,
                                     bool hi_dpi,
                                     uint32_t max_pixel_w,
                                     uint32_t max_pixel_h,
                                     const char *name);

// Updates the active display mode of an existing virtual display handle.
bool mm_vd_apply(MMVirtualDisplayHandle *handle,
                 uint32_t logical_w,
                 uint32_t logical_h,
                 bool hi_dpi);

// Returns the CoreGraphics CGDirectDisplayID for the virtual display, or 0 if invalid.
uint32_t mm_vd_display_id(const MMVirtualDisplayHandle *handle);

// Promotes display_id to be the macOS main display (origin 0,0) for the current session.
bool mm_vd_set_main_display(uint32_t display_id);

// Destroys the virtual display and releases all associated CoreGraphics resources.
void mm_vd_destroy(MMVirtualDisplayHandle *handle);

#ifdef __cplusplus
}
#endif

#endif  // MAC_MIRROR_VIRTUAL_DISPLAY_BRIDGE_H
