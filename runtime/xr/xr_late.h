// The head correction (LARECOMP_XR_LATE; docs/af/STEREO.md "Head correction"): every refresh gets a picture of its own,
// the newest finished one moved to where the head is, right before the refresh, on a device of its own whose queue goes
// before the game's. xr_late.c is the display's side, runtime/nvn/vulkan/late.c the game's.
#pragma once
#include "xr_internal.h"

// The session runs on the second device (then g_xr.vdev / g_xr.queue are its, the game's are its own). Decided once,
// when the game's device is made
bool xr_late_on(void);
// Wanted, but not to be had here (no high priority, no shared images): xr_reproj_mode is off then, for the tab's row
// means this correction
bool xr_late_failed(void);
// Makes both devices: the session's through the runtime (session_device), the game's (from its own create info) without
// it. false: not wanted or not to be had, nothing made: the caller makes the one device as ever. *r: the game's result
bool xr_late_devices(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci,
                     VkResult (*session_device)(VkPhysicalDevice, const VkDeviceCreateInfo *, VkDevice *), VkDevice *game, VkResult *r);
// The pairs' images (g_xr.hud, g_xr.eyes), shared by both devices, and the layers' own (out: xr_chain_create'd by the
// caller, the eyes in one of two layers or in two). fmt: their view format
bool xr_late_images(VkFormat fmt, uint32_t w, uint32_t h, uint32_t hud_w, uint32_t hud_h);
XrChain *xr_late_out(void);  // the eyes' (xr_eye_chain)
XrChain *xr_late_hud(void);
void xr_late_destroy(void);         // the images and what draws them (both queues idle)
void xr_late_destroy_device(void);  // the session's device (the session gone)
// (XR thread) set s for the refresh shown at t: its HUD taken over when it is new, and with `eyes` its pictures moved to
// the head at t. at / space: the views the layer has to name with xr_late_out's images (the last ones, when nothing
// could be drawn now). false: there are none yet
bool xr_late_draw(const XrSet *s, bool eyes, XrTime t, XrView at[2], XrSpace *space);
// (XR thread) the reads of the sets' images are done, waited for at most `ns`: another set may take their place
bool xr_late_idle(uint64_t ns);
void xr_late_log(void);  // (every 5 s)
// xr_loop.c: XR_REPROJ_OFF (the pictures as they are, with the poses they were drawn for), _ROT or _POS
int xr_late_mode(void);
