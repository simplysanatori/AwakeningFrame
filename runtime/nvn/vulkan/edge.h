// Edge treatment of the VR diorama (docs/af/EDGE.md).
//
// The loaded world ends at the zone edge and beyond it the eye output is cleared black. This pass runs on each eye
// output on its way into the XR eye image: it reads the eye output's colour and the scene depth once, and writes
//   - void pixels (no geometry: the depth is still cleared) -> a backdrop, a vertical gradient tinted from the scene
//   - geometry -> blended toward that backdrop by a soft fade: a distance fog from the eye, and a fade where the loaded
//     world meets the void (a blurred coverage mask, so no hard straight edge), dithered against banding
//   - LARECOMP_VR_EDGE=passthrough: the same weights as alpha (the void is transparent; premultiplied)
// The backdrop colours are the average colours of the top and bottom bands of the scene's geometry, smoothed over time
// on the GPU (no read-back).
//
// Modes (LARECOMP_VR_EDGE): fog, gradient, black (the default: off; edge_eye returns false and the caller's present runs
// as before), passthrough, fade. fog / gradient / passthrough run on the overworld only: in an interior or a dungeon
// edge_eye returns false too (LARECOMP_VR_EDGE_INDOORS=1 lifts it). fade (the round fade to black around the table's
// centre, LARECOMP_VR_EDGE_RADIUS / _WIDTH) runs everywhere in play: one pass, no mask. Everything else is in docs/af/EDGE.md.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

typedef enum { EDGE_BLACK = 0, EDGE_FOG, EDGE_GRADIENT, EDGE_PASSTHROUGH, EDGE_FADE } EdgeMode;

// The mode (LARECOMP_VR_EDGE at the start; then the VR tab's, edge_set_mode).
EdgeMode edge_mode(void);
// The VR tab's Table Edge while the game runs (runtime/vr_settings.c): 0 black, 1 fade, 2 passthrough (VRS_EDGE_*).
// The next eye is drawn in the new mode; the XR thread's blend mode follows with the set those eyes go in.
void edge_set_mode(int vrs);
// Table Edge is Fade now; the VR tab's Fade Distance (percent of nvn/vr_cull.h VR_FADE_NORMAL; 0: not set).
bool edge_fade_on(void);
void edge_set_fade_distance(int pct);
// Passthrough wanted (mode passthrough): xr_loop.c's xrEndFrame then needs environmentBlendMode ALPHA_BLEND (when the
// runtime offers it) and XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT on the projection layer (edge_layer_flags).
bool edge_passthrough_wanted(void);

// The eye post hook (stereo.h stereo_eye_post, defined in edge.c): once per new eye output it notes that eye's colour
// image, scene depth, matrices and depth range. Nothing is drawn there: the eye output is a B10G11R11 image (no alpha,
// 5-6 mantissa bits: a smooth gradient written back into it would band), so the result goes straight into the XR eye
// image instead.
//
// edge_eye: records the passes for eye `eye` from the latest noted inputs into the frame's command buffer outside any
// rendering, then draws the result into the XR eye image `target` (extent w x h, format fmt; COLOR_ATTACHMENT_OPTIMAL
// in and out) in place of the present draw (exec.c vk_stereo_eyes, one line). false: mode black, no depth noted, or a
// failure (logged once): the caller draws the eye as before and nothing was recorded.
bool edge_eye(VkCommandBuffer cb, int eye, VkImageView target, VkFormat fmt, uint32_t w, uint32_t h);
// (exec.c, before edge_eye) the eye's colour to read in place of its output, with its own filled part (the eyes'
// anti-aliasing / upscale, LARECOMP_VR_AA / LARECOMP_VR_UPSCALE); VK_NULL_HANDLE: the eye output itself. aa: anti-aliased
void edge_color_override(int eye, VkImageView view, float fx, float fy, bool aa);
// (exec.c, render thread: the draws the eyes cannot see, docs/af/EDGE.md "What the fade leaves to draw") the round fade
// of the latest eye-0 pass in the overworld: its centre's offset from the table's centre (world x, z) and the radius past
// which it is black (units). false: no such pass in the last quarter second (Table Edge not Fade, not the overworld), or
// the fade not round (LARECOMP_VR_EDGE_ROUND=0: its rows are mirrored, edge.c fade_k, and it lights draws past that radius).
bool edge_fade_disc(float off[2], float *black);

// The Mysterious Woods' fog (fragment shader hashes), made for the stock camera and wrong from the diorama, so the VR
// eyes leave them out (exec.c) unless LARECOMP_VR_WOODS_FOG=1: the dome round the game camera, drawn without a depth test
// (a big translucent disc with a hard rim over the table), and the blue mist curtain at the woods' edge, seen from the
// fields beside them (a camera-facing sheet that fades against the scene's depth: a hard-edged blue slab from the side).
// The woods keep their mist sheets and light shafts.
#define FS_FOG_DOME 0xffad3b2d795231a7ull
#define FS_WOODS_CURTAIN 0x39ae199ddc1701dcull
bool edge_woods_fog_hidden(void);
