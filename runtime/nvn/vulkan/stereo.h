// Stereo executor (docs/af/STEREO.md).
// VR mode (LARECOMP_XR=1): each game frame's command lists run once per eye (exec.c backend_execute), with the
// camera substituted per eye in the host-side copies of the constant blocks (runtime/nvn/cam_override.c), the 16:9
// render targets twinned per eye (textures.c vk_stereo_swap), passes into other targets (shadow maps, cube maps,
// small offscreen targets) run once and shared, the scene's composite drawn into a per-eye output, and the window
// image (now transparent) keeping only the HUD / layout / menus for the quad layer. Docs: docs/af/STEREO.md.
//
// This file: the switches, and the eye cameras of the v1 diorama (a fixed world-to-table transform; the rig,
// runtime/xr/xr_rig.c, replaces it). The executor itself is in exec.c (it needs the translation's state).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// LARECOMP_XR=1 and LARECOMP_STEREO not 0 (read once).
bool stereo_wanted(void);
// stereo_wanted() and the XR session runs (eye swapchains exist): the executor runs each list per eye.
bool stereo_active(void);
// The render size of each eye (the eye swapchain's; LARECOMP_STEREO_SIZE=WxH overrides). false: not active.
bool stereo_eye_size(uint32_t *w, uint32_t *h);
// Turns the per-eye cameras on in cam_override (once, from the executor when it first runs).
void stereo_cameras_init(void);
// Stats: per-eye GPU ms of a finished game frame (exec.c's timestamps), for the log and xr_timing.log.
void stereo_note_gpu(uint64_t frame, double ms0, double ms1, int lists);

// ---- poses (the layer carries what the eyes were rendered with; docs/af/STEREO.md "Pose")
// (exec.c, at each eye's composite) that eye's output now holds an image rendered with the latest latch's cameras.
void stereo_note_composite(int eye);
// (exec.c vk_stereo_eyes, after drawing the eye outputs into the set's eye images) the set's projection layer gets the
// poses of the latches those outputs were rendered with (xr_set_views). Returns its result (-1: no latch known).
int stereo_set_views(void);
// (exec.c and edge.c, each eye's present into its XR image) the brightness lift for the screen filter's pf.z while Motion
// Clarity flashes (LARECOMP_XR_BFI_GAIN; 0: none)
float stereo_eye_gain(void);
// The view and projection (game units, the game's conventions: row-major, clip = P * V * x) eye `eye`'s current output
// was rendered with. false: none (the game's own camera, or no output yet).
bool stereo_eye_matrices(int eye, float V[16], float P[16]);
// (reproj.c) The same output's V and P for another pose of that eye (orientation x y z w, position, fov as xr.h's
// XrEyeView, in the app space of the output's latch): the rig's table as at the latch, or with follow_s > 0 carried on
// that many seconds at the rate it moved from the latch before (*followed: it was; not over a cut, a snap or a blink).
// false: no output with eye cameras (or a LARECOMP_STEREO_TEST camera).
bool stereo_eye_view_at(int eye, const float q[4], const float pos[3], const float fov[4], float follow_s, float V[16], float P[16],
                        bool *followed);
// The rig's size when that eye's current output was rendered: metres a game unit. 0: none (no eye cameras, or a test camera)
float stereo_eye_scale(int eye);
// The rig's table at the latest latch (render thread): its anchor (world, game units: the table's centre on the floor),
// whether the area is a room or a side view (the rig anchors to the camera zone there) and that zone's box (zone: one
// was known). false: no latch with eye cameras yet. (The edge pass's round fade centres on the anchor.)
bool stereo_table(float anchor[3], bool *room, bool *zone, float lo[3], float hi[3]);

// ---- the eye post hook (the table edge's fog / backdrop pass)
// exec.c vk_stereo_eyes calls stereo_eye_post once per NEW eye output (a composite that was not shown before), before
// it is drawn into the XR eye image, outside any rendering, on the render thread. The default is an empty weak
// definition in exec.c: define a strong one elsewhere to use it. It may record commands into e->cb that change
// e->color in place (layout GENERAL; it must leave it GENERAL with its writes made visible to fragment reads: a full
// barrier is fine). e->depth is that eye's scene depth (GENERAL; read only), or NULL when the frame had none.
// Images are the executor's TexBackend (textures.c: ->image, ->view; raw_view() for the colour's plain view);
// e->ax / e->ay is the part of the colour image the frame filled (the scalable targets' top-left part, 0..1); the depth
// is another image with its own size and its own filled part, e->dax / e->day (the game's quarter-size copy of the scene
// depth, which is always whole, while dynamic resolution fills less of the colour).
typedef struct {
    int eye;
    void *cb;                  // VkCommandBuffer
    void *color, *depth;       // TexBackend *
    uint32_t width, height;    // the eye output's image size (pixels)
    float ax, ay;              // the filled part of color (0..1 of width / height)
    float dax, day;            // the filled part of depth (0..1 of its own width / height)
    float V[16], P[16];        // stereo_eye_matrices (identity when none)
    bool have_matrices;
    float zn, zf;              // the scene pass's depth range (st.depth_range of its viewport 0)
    uint32_t layer, depth_layer;  // (LARECOMP_MV) the image layer of color / depth that is this eye's (0 otherwise)
    void *depth_full;          // TexBackend *: the scene's own depth at the eye output's size (GENERAL; read only), or NULL
    uint32_t depth_full_layer; // (LARECOMP_MV) its layer that is this eye's
    float fax, fay;            // its filled part (0..1 of its own width / height)
    float fzn, fzf;            // its depth range
    bool capture;              // (Backdrop, scene.c) the output of a capture frame: it holds the draws past the table too
    uint32_t added;            // (Backdrop) the draws the wide culling added to this output's frame (drawn only in a capture frame)
} StereoEyePost;
void stereo_eye_post(const StereoEyePost *e);
