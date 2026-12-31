# Stereo executor

VR mode (`LARECOMP_XR=1`) draws the real game into both eye swapchains with a camera per eye. The HUD goes on the quad
layer. Code: `runtime/nvn/vulkan/stereo.c/.h` (switches, v1 diorama cameras), `exec.c` (the executor), `textures.c`
(eye twins), `runtime/nvn/cam_override.c` (per-eye substitution), and small hooks in `device.c` and `runtime/xr`.

Stereo is multiview: a list runs once and each pass draws both eyes (see "Multiview" below). `LARECOMP_MV` switches it
(1 on, 0 off). Without multiview the executor runs each list once
per eye, which is what the first section describes; multiview keeps the same camera, twin, HUD and pose machinery and
falls back to it for the lists it can't do in one run.

## Per-eye execution (the first version, and the fallback)

- **Each list runs once per eye** (`exec.c stereo_execute`). Before eye 1, the bound state is restored. The game's
  memory writes from eye 0 (uniform updates, buffer-to-buffer copies) are undone, and eye 1 then redoes them.
- **The frame's camera is latched before eye 0 runs a list** (`stereo_prelatch`): the list's records are walked for the
  vertex slot-5 binding up to its first draw with a 320-byte camera there. The latch used to happen inside eye 0, at that
  draw: eye 0's draws before it (the level's geometry, which reads the view-projection from the pass's own 1 KB scene
  blocks) were patched against the previous frame's latch, which their blocks no longer matched once the camera moved.
  Eye 0 then drew them with the game's own camera while eye 1 (after the latch) had its eye camera: one eye flat and
  squashed whenever Link or the camera moved. `LARECOMP_STEREO_PRELATCH=0` turns it off (the old behaviour).
- **Camera check** (`st_cc_*`, exec.c): per draw into a twinned target, the uniform slots that got the eye's camera.
  Eye 1 compares each of its draws with eye 0's run of the same draw record (both eyes run the same list memory): a
  slot only one eye substituted, or a main camera that changed since the latch, means that eye drew with the game's own
  camera. Every 10 s: `[stereo] camera check (10 s): F frames, D draws compared ...; game's own camera: eye 0 N draws,
  eye 1 M; K draws before the frame's camera was latched` and, when there were any, `[stereo] eye N drew M draws with the
  game's own camera in K of F frames (10 s)` (the tour's BROKEN). `LARECOMP_STEREO_CAMCHECK=0` off, `=2` also the
  first mismatches in detail and where each frame's latch happened.
- **Fences after both eyes:** in the executor without the render thread (`LARECOMP_RENDER_THREAD=0`) a list's fence
  syncs are signalled once both eyes ran. With the render thread (the default) the game's SyncWait already waits for
  the whole list's translation, both eyes (`rq_wait_item`; `nvn_sync_set_seq` is a no-op there), so the deferred GPU
  wait of the overlap cannot let the game overwrite memory translation still reads.
- **Eye 1 runs a draw, clear or copy only when a target is twinned.** Twinned targets are the 16:9 render targets
  (the scalable ones) and the guest-sized AO targets. Shadow maps, cube maps and small offscreen targets are drawn
  once, in eye 0, and shared. Compute, counters and read-backs run in eye 0 only.
- **Twins** (`vk_stereo_swap`): while eye 1 runs, each twinned texture's `backend` is its eye-1 image. Each swap bumps
  `vk_view_gen`, because the texture memo and cached descriptor sets would otherwise hand eye 1 the views of eye 0.
  Copy aliases are made only in a multiview run, on layered textures (`LARECOMP_VR_COPY_ALIAS`, on by default; [PASSES](PASSES.md) "Clears and copies").
- **Camera:** this is the free-camera probe's substitution, done once per eye. Kind `CAM_STEREO` rewrites the 320-byte
  camera: floats 0-47, the rotation block 48-63, back (64-67) and eye position (68-71). It finds them by matching the
  game's own axes at the latch. Every other block that holds the camera's matrices or eye position is rewritten too
  (`cam_override_patch`). Culling is widened (3.2:1.5) unless `LARECOMP_FREECAM_CULL` is set.
- **Composite:** the scene's composite into the window image goes into a per-eye "eye output" instead. That output is
  a clone of the window texture, twinned.
- **HUD:** the window image is B10G11R11 (NVN 0x3F), which has no alpha. After eye 0's composite, the game's draws
  into the window go to a clone in RGBA16F (`g_hud`, never twinned) that is cleared transparent. Blended draws into
  it get alpha factors ONE / ONE_MINUS_SRC_ALPHA. Unblended full-screen fills after the composite leave alpha alone.
  The present draws the clone into the HUD image and keeps alpha (no SMAA/FSR on that path). The quad layer blends
  with source alpha. Frames with no composite (menus) present the window image as it is, opaque.
- **Copies from a twin:** when eye 0 copies a twinned texture into a shared one, the destination is twinned from then
  on (`vk_stereo_twin_add`). Its twin starts as a copy of eye 0's image, and eye 1 runs the copy into it.
- **Render scale:** scalable targets are allocated at the eye size. The scale is anisotropic (0.9 x 1.6 for 1728²).
- **UI size:** the window image, the texture it is copied into for the present and the HUD clone (`TexBackend.ui`) are
  1920x1080, the HUD image's size, whatever size the eyes have or are drawn at (`textures.c tex_ui`,
  `device.c vr_ui_scale`). They are never twinned, no foveation map goes into their passes, and the present copies them
  1:1. The scene's depth has the eyes' size, so a UI pass over it gets a cleared depth of its own (`vk_ui_depth_view`).
  Pictures with the eyes' shape drawn over the whole window (a scene copy, the pause screen's backdrop, fades) are
  stretched so that the panel shows their centre 16:9 part.
  - The scene's last image has the `presented` mark too, because on the title and the file select the game copies it into
    the window image. It keeps the eyes' size and its twin: in play the eye composite reads it. That copy takes its
    centre 16:9 part.
  - `LARECOMP_VR_UI_SCALE=<f>`: another size, 1.5 is 2880x1620. `LARECOMP_VR_UI_SCALE=0`: these images have the eyes'
    size and scale too, the UI is a 16:9 box in their middle and the present crops it: 1152x648 with the eyes at
    1152 px, 1728x972 at 1728.
- **Pose:** one `xrLocateViews` per game frame, at the frame's first camera draw (`xr_latch_views_id`). Each eye
  output keeps the latch it was rendered with (`stereo_note_composite`). When the outputs are drawn into a set's eye
  images, the set's projection layer gets those latches' poses (`stereo_set_views` -> `xr_set_views`), so a set that
  shows an older output (a present without a new composite) carries the older poses. The poses are located for the
  time the frame is expected on the display: now plus the measured time from a latch to its set's first refresh
  (`LARECOMP_XR_PREDICT=vsync`: the latest vsync's display time, as before).
- **Pose check:** the `[xr]` 5 s line counts the refreshes whose layer pose is not the one the eye images were rendered
  with ("pose mismatches ... of ... refreshes with the executor's eyes"), sets whose eyes come from two latches, the
  latch-to-display time and how far the poses' time was from the display time.
- **Eye images:** at the present, both eye outputs are drawn into the XR eye images (`vk_stereo_eyes`).
- **Eye post hook (for the fog / backdrop pass):** `stereo_eye_post(const StereoEyePost *)` (stereo.h) is called once
  per new eye output, in `vk_stereo_eyes`, before that output is drawn into the XR eye image. It runs on the render
  thread, outside any rendering, with the command buffer, the eye output (GENERAL; change it in place), that eye's
  scene depth (the latest twinned depth target drawn before its composite; read only), the filled part of the images
  (`ax`, `ay`), the eye's V and P in game units (`stereo_eye_matrices`) and the scene pass's depth range. exec.c has an
  empty weak definition; a strong one elsewhere replaces it.
- **Timing:** each eye run of a list is wrapped in timestamps. Results are summed per game frame. `[stereo] GPU per
  game frame` is logged every 2 s, and `xr_timing.log` gets `gpu0` / `gpu1`. Eye 0 includes the shared passes.

## Foveation (eye-tracked; `runtime/nvn/vulkan/foveation.c`)

`LARECOMP_VR_FOVEATION=off|low|medium|high` (the code's default is medium in VR; the VR tab always sets it, default High; flat mode is unchanged). Foveation is eye-tracked
only. The UI's images ("UI size" above) never get a map. Each eye pass whose attachments are all twinned and scalable, and at least `LARECOMP_VR_FOVEATION_MIN` (0.75) of
the eye size, gets a per-eye shading-rate attachment (VK_KHR_fragment_shading_rate, 8 px texels). Away from the focus,
pixels are shaded at a coarser rate (2x1 up to 4x4). Rasterisation, depth and geometry edges stay at full resolution,
and it works in both of Turnip's modes (sysmem and GMEM).

- **Focus:** the eye gaze (XR_EXT_eye_gaze_interaction: a pose action in its own set, `xr_input.c`), located in the
  latch's app space at the latch's display time (`xr_latch_gaze`). It is projected through each eye's fov and smoothed
  (40 ms; a jump over 0.25 NDC snaps).
- **No gaze, no foveation:** with no gaze (no extension, no permission, not tracked) for 200 ms, no map is attached and
  everything renders at full density. There is no fixed or centred fallback. When the gaze comes back, the rings ramp in
  over 0.5 s, starting 4 x wider. `[fov] eye gaze lost: ...` / `[fov] eye gaze back: ...` log each change.
- **Mock (xrmock has no eye tracker):** `LARECOMP_VR_GAZE_MOCK=tx,ty` (tangents in the eye's frame) or `sweep` (a
  circle) stands in for the gaze. `LARECOMP_VR_GAZE_MOCK_DROP=on,off` (seconds) drops it in a cycle, to test the lost
  and ramp-in path.
- **Rings** (NDC radius from the focus; density per axis): low: 1 inside 0.6, 2x1 to 0.95, then 2x2. medium: 1 inside
  0.45, 2x2 to 0.8, then 4x2. high: 1 inside 0.35, 2x2 to 0.65, then 4x4. Tests (off by default):
  `LARECOMP_VR_FOVEATION_CAP=2` shades no block coarser than 2x2, `LARECOMP_VR_FOVEATION_RINGS=<f>` multiplies the radii
  (the edge pass's block smoothing follows both).
- **Maps:** R8_UINT, optimal tiling (Turnip has no linear shading-rate images), one per eye and pass size. A change (a
  focus move of 8 px or more, the ramp) is copied in from transient memory at the start of the pending submission, at
  most once per submission. Every game pipeline gets `VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR`
  and combiner ops KEEP / REPLACE. Passes without an attachment shade at 1x1.
- **`LARECOMP_VR_FOVEATION_MODE=fdm`:** VK_EXT_fragment_density_map instead (non-subsampled). On Turnip 26.3 it draws
  whole bins black in a checkerboard whenever one map holds more than one density. A uniform map is fine, and hw
  binning, bin merging and concurrent binning are not the cause. It is kept for later drivers. Turnip reads density maps
  on the CPU when the pass is recorded, one density per bin, and forces those passes into GMEM.
- **VR tab:** `fov_set_level` changes the level live, from Off too. Only `LARECOMP_VR_FOVEATION=off` in the launch
  environment leaves the extension out, and then there is nothing to turn on.
- **Log:** `[fov] eye gaze in N of M game frames ... ; X of Y eye passes foveated` every 10 s.
  `LARECOMP_VR_FOVEATION_LOG=1` logs each pass decision (the first 400).

## Anti-aliasing of the eyes (off by default)

The game has no anti-aliasing of its own, and the runtime's SMAA runs on the window image, which in VR holds the HUD
only (and the VR diet leaves it out there: PASSES.md). Silhouettes, the table's cut and the fade's outline are drawn
with one sample a pixel (with Table Edge on Fade its pass blends them itself: EDGE.md "The outlines' stairs"). `LARECOMP_VR_AA` and `LARECOMP_VR_UPSCALE` (the VR tab's Anti-aliasing and Upscaler rows, live)
run a pass or more on each eye's output in `vk_stereo_eyes` (exec.c `vr_eye_post`), before it is drawn into the XR eye
image by the present or by the edge pass (which reads the processed colour: `edge_color_override`):

| Value | Passes per eye | Reads per pixel |
|---|---|---|
| `LARECOMP_VR_AA=fxaa` | 1 full-size (`vr_fxaa.frag`: an FXAA-style edge search, written for this) | 5 where flat, up to about 25 on an edge |
| `LARECOMP_VR_AA=smaa` | 3 full-size (SMAA 1x, High preset; colour edges, where the flat present uses luma; no stencil) | edges 7; weights 1 off an edge, searches on it; blending 2 to 3 |
| `LARECOMP_VR_UPSCALE=fsr` | 2 at the XR image's size (EASU, RCAS), only below full eye size | 12, then 5 |

SMAA looks for edges by colour: the cut against the black void is often a saturated blue sea, 0.08 in luma against
the High preset's threshold of 0.1, so luma edges left it untouched (Field_16E, 2026-11-18). FXAA's luma is the usual
weighted sum and finds that edge (0.08 is over its 0.031 floor) but blends it weakly.

Under foveation the passes that draw the eye output shade 4 x 4 blocks in the outer ring, so an outline there,
the table's cut included, is a stair of 4-pixel steps in the output itself. Neither FXAA nor SMAA undoes steps that
large (Field_16E at 1728 px: SMAA blends the cut with foveation off, not with High). The edge pass's block smoothing
does (Fade, or `LARECOMP_VR_EDGE_SMOOTH=all` with Table Edge off; EDGE.md).

Each pass writes an RGBA8 image (gamma-encoded, like the eye output) and the eye's draw reads it instead of the
output. The images are the flat post passes' (`post_image`), used one eye after the other in the same command buffer.
With multiview the eye's layer is read through a 2D view of it. The HUD is a layer of its own and is untouched. The
foveated passes' blocks keep their mapping in the edge pass (its `fz`: the eye output's filled part in the foveated
passes' pixels), so the block smoothing still works with FSR's full-size image.

Cost: a full-size pass is about 0.25 to 0.3 ms an eye on the Frame (PASSES.md: AO apply 0.29, tonemap 0.29, bloom
composite 0.26). FXAA is one such pass, SMAA three (its weights pass costs more on edges), FSR two. Measured on the
headset 2026-11-18 (Valve's foveation layer off): the eyes took 14.2 ms of a 14.5 ms budget, so any of them makes the
dynamic resolution step down.
On an RTX 3080 (1728 x 1728, Mabe, 2026-12-22, `LARECOMP_GPUPROF_AT`, a busy machine): SMAA 0.16 ms an eye, FXAA 0.19 to
0.24 with the GPU clocked lower; either is about twice the Fade pass of the same run.

Limits: Passthrough turns void pixels transparent after the anti-aliasing, so the ramp on the void's side of an outline
is dropped and the geometry's side keeps its blend toward black (a dark rim against the room). In the foveated rings the
edge pass's block smoothing replaces the anti-aliased colour with block-centre interpolation. The alpha Passthrough
gives is 0 or 1 per pixel from the depth, so the outline against the room is not anti-aliased either way.

## Tiled lights (interiors and caves)

Rooms are lit through the game's tile lists: a compute program (once per frame, eye 0 only) lists, for each 64-pixel
tile of the 1920x1080 image, the lights whose spheres reach the tile's frustum, and the lit draws read the list of the
tile their pixel falls in. The game builds the tiles' frustums from its own vertical fov and aspect (plain numbers in
the scene block, which the camera substitution leaves alone) around eye 0's view; the eyes look their tiles up through
their own projections, much wider and off-centre on the headset. So a pixel got the lights of another part of the view,
and a light ended along a tile row or column: a translucent dark box with straight edges in every room as soon as the
table was turned (Tail Cave 04B at a 40-degree turn: a step along tile row 13, eye row 1320 of 1728; at the game's own
angle the same row lies in the void below the room).

In the VR mode the program gives every tile one frustum, 70 degrees each way around eye 0's view (wider than any eye's
field), keeping the game's sphere / plane and near / far tests (`translate.c light_tiles_fix`, signature-checked; the
flag `maxwell_vr_light_tiles` is set in `vk_exec_init`). Every tile then lists every light that can reach either eye,
so what a pixel is lit by no longer depends on its tile. The lists keep the game's limit of 16 lights; a room has a
few. `LARECOMP_VR_LIGHT_TILES=0`: the game's tiles (the boxes come back).

## Diorama placement

The rig (`runtime/xr/xr_rig.c`, docs/af/RIG.md) places the table: per-area anchoring, the player's turn,
tilt, height, size and recentre, and the blink. What follows is the v1 placement it grew from; the switches below
still apply (`LARECOMP_VR_FOLLOW` set: the comfort follow instead of the rig's per-area anchoring).

`app = A + s * Ry(yaw) * (world - pivot)`:

- **pivot:** the table's anchor. The raw value is the screen centre of the game's camera at Link's height, once per
  game frame. `LARECOMP_VR_FOLLOW` says how the anchor follows it, on new game frames only:
  - `smooth` (default): filtered, time constant `LARECOMP_VR_FOLLOW_TAU` (0.5 s; height twice that, for Link's jumps).
  - `room`: held. When the camera zone changes it glides (as smooth) until the game's camera has settled, then holds.
  - `fixed`: held.
  - In every mode a cut snaps it: the raw pivot more than 24 units away (a level change, a teleport, a camera cut).
- **A:** the point the pivot sits on. It is the player's Distance (default 0.8 m, `LARECOMP_VR_DIST`) from the head's
  start, at `LARECOMP_VR_PITCH` degrees down (default 15, so Link is near the forward view; the table is then tilted 30
  degrees to be seen at the game camera's 45), or `LARECOMP_VR_TABLE=x,y,z`. See RIG.md, Default placement.
- **s:** `LARECOMP_VR_SCALE` (0.067 m per unit). `LARECOMP_VR_YAW` sets the yaw.
- **Depth:** the eye projections keep the game's depth terms. `LARECOMP_VR_NEAR=<units>` overrides them.

## Multiview (on where the device has multiview; `LARECOMP_MV=0`: off)

One run of a list draws both eyes (VK_KHR_multiview, `viewMask` 3) instead of running the list once per eye.

- **Twins are layer 1** (`textures.c`). A twin candidate (16:9 scalable target, guest-sized AO target) is made with
  two array layers (`TexBackend.mv2`). `b->layers` still says 1 because that is the guest's view. It becomes a twin
  (`mv_tw`) like a v1 twin does: when an eye-1 run or a multiview run starts and the texture has not been presented,
  or when eye 0 copies a twin into it (`vk_stereo_twin_add`). That case re-creates a one-layer image with two layers,
  both holding the old contents. A texture presented after it became a twin stays one. Single-layer views of a
  layered image take layer `vk_eye_layer`. `vk_view_mv` gives the 2D_ARRAY view of both layers.
- **Passes** (`exec.c begin_pass`, `mv_rt_kind`):
  - If every attachment is layered, the pass is multiview: 2D_ARRAY views, and the view mask goes into the pipeline
    keys and the clear pipeline.
  - If the only shared attachments are presented images (the HUD clone, the window image over the scene's twinned
    depth), eye 0's view is drawn alone. Eye 1's draws into those images are never shown. (With the UI at its own size
    the depth is the UI's own; above.)
  - Any other mix of layered and shared attachments makes eye 1 run the list again, as in v1. That run skips the
    multiview passes and the copies and clears into layered images. These lists are counted in the `[mv] 5 s` line.
  - A list with no such pass is done in one run, and its fences are signalled after it.
- **Per-eye camera** (`mv_program`, `cbuf_info`, `cam_pair`):
  - A multiview pass's draw uses the base program unless a vertex or fragment constant buffer (k >= 3) is a camera
    block (the 320-byte main camera, or a block `cam_override_patch` rewrites) or it samples a layered texture.
  - Otherwise it uses the variant whose `ShaderKey.mv` is the stage's mask of those buffers (bit i: cbuf i + 3, cbufs
    3-10). Each masked buffer is bound as an [eye 0 | eye 1] copy, with eye 1 `cbuf_mv_rows[k]` rows (16 bytes each)
    after eye 0. The translator declares it with twice the rows and reads `gl_ViewIndex == 0 ? cb[r] : cb[r + rows]`.
    Both indices stay constant, so the driver can still keep the block in constant registers. Other buffers are read as
    in the base program.
  - The first version took the masks from a push constant and offset every buffer's row by
    `gl_ViewIndex * bit * rows`. With every index non-constant, Turnip's GPU time went up by about 2.8 ms a frame at
    Mabe.
  - Sampled layered textures are bound as 2D arrays and read at layer `gl_ViewIndex` (`ShaderKey.tex_amask`).
  - The shader prep records carry `SR_MV` / `SR_MVP` / `v=`, so these variants are prepared before the game starts.
- **Copies and clears** into a layered image are done for both layers by eye 0's run. Feedback snapshots of a layered
  attachment have both layers.
- **Eye outputs:** the composite into the eye output is one multiview pass. `vk_stereo_eyes` presents layer `eye`.
  The eye post hook gets `layer` / `depth_layer` (`StereoEyePost`).
- **Foveation:** Turnip has no layered shading-rate attachments (`layeredShadingRateAttachments` false). A multiview
  pass gets one map (`fov_pass` eye 2): each texel takes the finer rate of the two eyes' foci. The density-map mode
  (`LARECOMP_VR_FOVEATION_MODE=fdm`) gives multiview passes no map.
- **Camera check:** the `[mv] 5 s` line counts the per-eye camera bindings ([eye 0 | eye 1] copies) and the camera
  blocks bound alike to both views of a multiview pass ("with eye 0's in both views", logged). Those would give eye 1
  eye 0's camera, so the count should be 0. The double-execution check (`[stereo] camera check`) runs only for lists
  that still have an eye-1 run.
- **Measured** (xrmock 1728², 90 Hz unless noted, foveation medium, gaze mock 0,0, dynres off; v1 → MV):
  - **GPU, both eyes:** Mabe 19.5-20.0 → 18.1-18.4 ms, forest 18.7 → 17.3, beach 20.5 → 18.2, Tail Cave 04B
    9.0 → 8.1, house 7.8-8.0 → 7.6-7.7.
  - **Render CPU:** Mabe 12.9-13.2 → 8.0-8.6 ms, forest 11.3 → 7.3. Every list is one run.
  - **At 120 Hz:** Mabe 53 → 60.0 fps, forest 30 → 59.9 fps. MV's GPU is 15.2 ms there.
  - **Eye dumps:** within v1's run-to-run noise at Mabe, the forest, the house, Tail Cave 04B and Field_09B (worst
    2.1% of pixels over 24/255; two v1 runs differ by up to 2.8%).
  - **Pose:** 0 pose mismatches, 0 sets with eyes of two frames.
- **Debugging:** `LARECOMP_DEBUG_FRAME` pass dumps are named by eye (`_e0` / `_e1`, `m`: a multiview pass, one PNG
  per layer). `LARECOMP_MV_PASSES=0` keeps the layered storage and runs each list per eye (stage 1: the storage
  checked against v1 alone).
- **Limits:**
  - Twins other than single-sample 2D images with one layer stay shared under MV (logged "[mv] candidate ... has no
    eye-1 layer", or "twin add ... refused"); v1 could twin any image.
  - A camera block in cbuf 11-17 can't be per eye (logged; none seen).
  - Turnip applies the shading-rate map to both views alike, so a multiview pass is foveated by the union of the two
    foci.
  - Turnip's multipos (`TU_DEBUG=nomultipos` changes nothing), so the vertex work is still done per view.

## Frame end

The doubling seen while turning the head in the first headset session (120 Hz, 60 fps, 2026-11-06) is not a pose or
content error. With xrmock's image probe (`MOCK_XR_SHIFT`, docs/af/TOOLING.md), after 5-degree head steps each eye
image matches the pose of its own layer to 0.001 degrees rms, from the first set after the step, in v1 and in multiview.
The cause is the compositor's frame end. SteamVR's `xrEndFrame` waits behind the app's GPU work on the one Turnip
queue. When the game's GPU time per frame nears the 16.7 ms frame, the wait reaches up to 17 ms. The frame misses its
vsync, and SteamVR shows the previous one again (reused) and the late one off its time (mispresented): the doubled
image. In the session, the slow frame ends per second track SteamVR's reused + mispresented count (r = 0.89, against
0.63 for GPU time alone).

The fix is headroom. `LARECOMP_VR_HEADROOM` (default on; `=0` for the old values) sets the dynamic resolution budget
to 10 ms (from 14.5) and its floor to 1152 px (from 1536). On SteamVR at 120 Hz in the Field, reused + mispresented
falls from 85 a second to 5. That only applies with Dynamic Resolution on: with it off, the eyes stay full size and
the Field doubles as before. 90 Hz does not help there: the Field holds 30 fps.

`xr_loop.c` logs the frame end every 5 s: `xrEndFrame avg / max`, the frame ends over 2 ms and those that waited over
1 ms for the queue lock. `LARECOMP_XR_INFLIGHT=<n>` (stereo, off by default) waits after each submission until at
most n older ones are on the GPU. It also stops the doubling, but at 30 fps, so it stays an experiment.

## Head correction (`LARECOMP_XR_LATE`; `runtime/xr/xr_late.c`, `runtime/nvn/vulkan/late.c`; on on the Steam Frame, off elsewhere)

The game makes 60 pictures a second, the display shows 90 or 120. A picture shown again sits where the head was when it was
made: with the head turning, each edge is seen twice. The head correction gives every refresh a picture of its own. Just
before a refresh the XR thread asks for the head's place at that refresh and draws the newest finished picture moved there,
near things further than far ones. The game's speed does not matter to it: 60 into 120, 60 into 90, a dip to 30 and a
paused game all get a picture a refresh. What moves in the game still moves at the game's rate.

- **Two devices.** The move has to be done within a refresh, whatever the game has on the GPU. The session, its swapchains
  and the move belong to a second `VkDevice` with one queue of global priority HIGH (made through the runtime, so the
  session accepts it). The game keeps its own device, made without the runtime, and draws into images of its own that both
  devices share (`VK_KHR_external_memory_fd`, opaque fd, dedicated memory). Measured on the Frame with the game's queue
  full: done 1.3 ms after the submission (a tenth over 2.6), 110 ms on a second device of normal priority. A driver that
  refuses the priority (NVIDIA's, on the desktop) leaves the correction off; `LARECOMP_XR_LATE=force` takes what there is,
  for tests.
- **The hand-over** needs no shared semaphore: the XR thread takes a set once the game's GPU work for it is done, as it
  always did. The images change queue family to `VK_QUEUE_FAMILY_EXTERNAL` at the end of the game's frame. A set is replaced
  only when no move still reads it (`xr_late_idle`).
- **Three sets of images**: one shown, two on their way. With two, a frame had one game frame's time from its submission to
  the refresh that took it, and at 14 ms of GPU it came late. A finished set waits until the one before has had its
  refreshes (two at 120 Hz, `even_early`), so what moves in the game moves evenly; two that wait for 16 refreshes in a row
  are one too many, and one is shown shorter. The log counts them: "game pictures shown for 1, 2, 3, 4 and more refreshes".
- **The depth** (`late_eyes`) is kept as 1 / distance along the view, in 1/m, at half the eye's size, R16F: it can be read
  between pixels, and 0 is infinitely far. Of the four depths under a pixel the nearest counts, so the edge pixels of a near
  thing, which carry some of its colour, move with it. Where nothing was drawn it is the table's floor.
- **The move** searches along the head's sideways step for the point that lands on each pixel
  (`LARECOMP_XR_LATE_ITER` reads, 2), then reads the picture with a Catmull-Rom filter (`LARECOMP_XR_LATE_SHARP=0`: the
  plain bilinear one). `LARECOMP_XR_LATE_ROUND=<r>` uses the filter only within r picture heights of where the
  eye looks (0.3 saves about 0.2 ms a refresh on the Steam Frame; not looked at in a headset, so off). What the head uncovers at the picture's border fades out over a twentieth of its width. What it
  uncovers behind a near thing was never drawn: the neighbour's colour stands there, a few pixels wide at 60 FPS.
- **Everything else** keeps its place. The HUD is a quad layer, copied into a swapchain of its own when a new set comes. The
  re-shown refreshes' redraws and the in-between frames are off while the correction is on: every refresh has a picture
  already, and the GPU time goes to the game.
- **Its cost** on the Frame at 120 Hz with eyes of 1680 x 1760: 1.5 ms of GPU a refresh (1.1 with the bilinear read), done
  2.0 ms after the submission, 3.4 at most, while the game's frame of 9 ms runs. No refresh of 601 was late in any 5 s. The
  draws interrupt the game's frame and count in its measured time, so Dynamic Resolution's budget is 11.5 ms with it, not 10.
- **The menu.** The VR tab's Reprojection row switches it live: Off shows the picture as it is, Rotation corrects the head's
  turn alone, Full and Full + Follow the head's place as well. The setting is `vr_head_correction` on the Frame.

The log, every 5 s: `[late]` how many refreshes were moved, by how much, the GPU time and those not done in time; `[xr] off
the head when shown` compares the pose each picture was moved to with where the head turned out to be ("moved to the head").
`LARECOMP_XR_LATE_WAIT=1` adds the time from submission to done. It makes the XR thread wait, so never in a run that
measures pace.

Measured under xrmock in the house (120 Hz, game 60, a steady 30 degrees a second or 0.4 m/s, from the pixels of consecutive
refreshes): the double image is 0.263 degrees rms off without it and 0.011 with it for a turn, 0.255 and 0.006 for a sideways
move. `LARECOMP_XR_LATE_SHOW=1` shows the depth instead of the picture (half of 1 / metres, as grey).

## Re-shown refreshes (`LARECOMP_XR_REPROJ`; `runtime/nvn/vulkan/reproj.c`, off by default)

At 60 FPS on a 120 Hz display each set of eye images is shown on two refreshes (three at 90 Hz in the 30 FPS hold,
four at 120 Hz). By default every refresh's projection layer carries the poses the images were rendered with, the
second one too: the layer is truthful. A compositor that reprojects an on-time layer by its pose corrects the second
refresh's rotation; one that puts it up as it is shows the same picture at the same place in the view while the head
has moved one refresh on: under a steady 30 degrees a second turn the world steps 0.25 degrees with the head every other
refresh, and a sideways step of the head at 0.4 m/s moves the near table 0.14 to 0.16 degrees (two runs) off where
it belongs (xrmock, `tools/xrmock/reproj-report.py`, below). Whether SteamVR on the Frame does either can only be seen
in the headset:
`LARECOMP_XR_REPROJ=fresh` (a test) submits, on the set's own images, a pose located for that refresh. A compositor
that reprojects by the pose then pins those images to the head (worse than off); one that does not, shows no change.
No depth is submitted (`XR_KHR_composition_layer_depth` is not enabled), so SteamVR has nothing to correct the head's
position by.

`rot`, `pos` and `follow` draw the refreshes after a set's first again, for their own head pose, and their layers
carry that pose:

- At the present (`vk_stereo_eyes`, exec.c), once both eyes are drawn, `reproj_eyes` asks for the refreshes this set
  is due on (`xr_reshow_times`: its first, on the display's grid, then one a period, as many as the cadence gives: 2
  at 120 Hz / 60 FPS, 3 at 90 Hz / 30 FPS, 4 in the 30 FPS hold at 120 Hz). For each later one it locates the views
  at that display time (`xr_reshow_views`, one `xrLocateViews` for both eyes) and draws each eye from the set's
  finished XR eye image into a swapchain of its own (`xr_reshow_target`: one a pair, made at first use, 137 MB
  at 1728 x 1728 for one re-shown refresh; "Swapchains" below). The views are located there; the passes are recorded once the set's own
  submission is made (`reproj_submit`, from `vk_frame_end`), each refresh's in a submission of its own after it, so
  the set's images finish, and are released, without waiting for its redraws (in the set's own submission they
  delayed its release by their GPU time, and on the Frame with every set held to its grid line moved the lead a
  refresh out). Everything already in the XR image comes along (the Table Edge, Surroundings, anti-aliasing, the
  upscale, the blink, Passthrough's alpha), and dynamic resolution and foveation are behind it (the pass reads the
  finished image). Multiview and v1 give the same XR images, so the pass is the same.
- The XR thread picks, at each refresh, the image drawn for the display time nearest its own (`end_frame`), among
  those of the set shown whose submission has finished (`xr_release_completed` releases each refresh's images once
  `vk_completed_seq` has passed it); it never waits for or records GPU work. A refresh whose own image is not finished
  shows the newest finished one (an image drawn for an earlier refresh, or the set's own), counted in the `[xr]` line.
  The set's own images are released only once its redraws are done too: they read the set's images and move them to
  a sampled layout and back, and a released image must be left alone in the layout the runtime asks for.
  `LARECOMP_XR_REPROJ_JOINT=0` (a test) releases the set once its own submission is done and the driver has its
  redraws (`rec_submitted`), 1 to 4 ms sooner on the Steam Frame: the compositor may then show an image the redraws
  still read. On Turnip a colour image's layouts are the same memory, so it is expected to be harmless there; on
  other drivers it is not safe.
- Why not later, with a fresher pose: on the one Turnip queue a pass submitted when its refresh comes runs after the
  next game frame's chunks already queued (on the Frame its main pass alone is about 4.5 ms an eye), so it could not
  be bounded under a refresh; and by then the set's XR images belong to the compositor (released at its first
  refresh) and the depth is the next frame's. Keeping copies of both for later would cost about a `rot` redraw's GPU
  time a set and 96 MB. The poses are located for each refresh's own display time at the present, 1 to 4 refreshes
  ahead; the prediction to that time is the runtime's.
- One fullscreen pass per eye and re-shown refresh (`LARECOMP_XR_REPROJ_MV=1`: one multiview pass for both eyes, into
  the two layers of their swapchain; needs the device's multiview, else one an eye). `rot`: the image as a plane at infinity, one colour read per
  pixel. `pos`: the source pixel whose scene point lands on this pixel, by a fixed-point search over the scene's depth
  (the eye post hook's: full size where the frame had it, else the quarter-size copy), `LARECOMP_XR_REPROJ_ITER` depth
  reads (3), then one colour read: 4 reads a pixel. Pixels without depth (the void, glows, the Backdrop) are taken on
  the table's floor plane, as the fade takes them, and infinitely far above its horizon. Where a nearer surface
  uncovers a farther one the search settles on one side of the edge, so the uncovered strip repeats the pixels beside
  it (a stretch); past the image's edge, its edge pixels repeat (clamp). A set showing an older output again (no new
  composite) is drawn by rotation only: the depth noted is no longer its own.
- `follow`: `pos`, with the table's follow motion carried on for the refresh (stereo.c `rig_ahead`: the rate from the
  latch before to the output's, not over a cut, a snap, a blink, or a step no follow makes in a frame). Outdoors while
  Link walks the world then moves at every refresh instead of every game frame; Link and other moving things step
  with it instead, at 60 Hz, as they are drawn (only in-between game frames would fix those).
- The HUD is a layer of its own and is not touched.
- `LARECOMP_XR_REPROJ_RECT=1`: the pass draws only as many pixels as the eye was rendered at (the eye output's filled
  part under dynamic resolution; the whole image where the frame upscaled into it), into the top left of its image,
  and the layer names that part (`subImage.imageRect`); the compositor scales it to the view. At 1536 of 1728 that is
  79 % of the pixels; the set's own image stays full size.
- A refresh whose change of pose moves no pixel by more than `LARECOMP_XR_REPROJ_SKIP` (0.25 px) gets no images: it
  shows the set's own with their poses, exactly as off (a still head costs nothing).
- The prediction is on the grid in these modes (`predict_time`): a set's poses are located for the refresh it will
  first be shown at, the latest vsync's target plus a lead in whole periods. The lead is the latest first refresh
  the last 8 sets could have had (the XR thread notes it when it finds a set finished); a set finished earlier than
  its refresh waits for it (`xr_release_completed`, at most 4 refreshes), the set before having its own image for that
  refresh. Off the grid the first refresh was up to half a period away from its poses (0.24 degrees at 30 degrees a
  second), and the measured latency's mean lies between the two refreshes a set lands on, by whether its GPU work
  finishes just before one of them. The wait has a cost: a held set keeps its pair, so with two pairs the next
  frame's `xr_set_begin` can wait for it (the mock: `presenting:` 217 to 362 waits in 40 s against 0 to 11 off,
  no frames skipped). On the Frame that is latency, and it could cost frames where the game is near its budget.
- A late game frame: the set shown has images for the refreshes it was due on. Past them (the next set late)
  the last one stays up, a refresh or more old, as off shows the set's own; the XR thread does not wait for the
  game's GPU work, and the late set's own images are released only once its submission has finished.

`LARECOMP_XR_REPROJ_LOG=1`: a `[reproj]` line every 5 s (sets, re-shown refreshes due, drawn, skipped, eye images
and passes, the share of their pixels drawn, reads a pixel, submissions, GPU time of a refresh's passes and of a set's
by timestamps). The `[xr] re-shown refreshes:` line (every 5 s in these modes) counts the refreshes with images drawn
for them, those past the last drawn for (a late set), those that showed an older one because their own was not
finished, the sets whose first refresh was on their grid line, later or earlier, the refreshes a finished set waited
for its own, and how many refreshes before their own the drawn images were found finished (2 or more, 1, 0, after).

Measured under xrmock (2026-11-18; the house, 1728 x 1728 eyes, the head 25 degrees down; `reproj-report.py`, 6 s
of steady motion, 710-720 refreshes; the measure's own floor about 0.02 degrees). Steady 30 degrees a second turn at
120 Hz: off, 3 of 718 refreshes within 0.1 degrees of the head at their display time (the re-shown ones 0.27 rms, the
first ones 0.13 off the grid); `rot` and `pos`, 694 of 713 and 697 of 714 (every refresh with images drawn for its
time within 0.046; the others had the next set late on the desktop and showed an image drawn for the refresh before:
up to 0.50, against 0.385 at most off). 90 Hz / 30 FPS: 174 of 538 against 540 of 540. The 30
FPS hold at 120 Hz: 683 of 702 (within 0.075 where drawn). Sideways at 0.4 m/s, the near table: off 0.157 degrees rms
on the re-shown refreshes, `rot` 0.180 (nothing to turn: skipped), `pos` 0.065 (0.002 where drawn for its time).
Outdoors, Link walking with Smooth follow and a still head: the re-shown refreshes' world shift 0.066 rms off, 0.024
with `follow`. A still head: the drawn images are byte for byte the set's own (`LARECOMP_XR_REPROJ_SKIP=0`), and by
default none are drawn.

## In-between frames (`LARECOMP_XR_INBETWEEN`; `runtime/nvn/vulkan/inbetween.c`, off by default, on in the PC VR packages)

The other way to give the re-shown refreshes images of their own: the game frame's command lists run again through
the stereo executor for each, with views located for that refresh. Frame interpolation's log of the frame
(`runtime/nvn/interp.c`: its draws and every uniform copy, the geometry it reads) is replayed after the frame's
present (`interp_replay_last`: the frame rotated out), through `stereo_execute` (per-eye cameras or multiview; eye 1's
run starts at eye 0's place in the log), then the eye post (Surroundings Backdrop, the Table Edge pass,
anti-aliasing, the upscale) into the re-shown refreshes' swapchains, each in a submission of its own made after the set
went to the XR thread (`xr_ib_*`, xr_vk.c: the images go to the set where it is then, pending or shown, and the XR
thread picks them by display time as for Reprojection). The replay's latch takes the located views on the table as
the frame drew it (stereo.c `stereo_replay_views`: no rig, follow or blink step, and the culling fit is left alone,
cam_override.c); the culls run with the new views. Foveation follows the gaze at each in-between's own time. Moving
things step at 60 (the frame's own uniforms); the HUD panel keeps the set's image. The render scale is the frame's
(dynamic resolution has set the next frame's by then).

What decides how much doubling is left is when the views are located. The doubling is the change of the pose
prediction's error from one refresh to the next: an image predicted further ahead of its display next to one
predicted less far ahead is a jump between them. So each refresh's image is predicted the same time ahead:

- `1` (the VR tab's On): the set's own images stay its first refresh's. Its views are located for that refresh on the
  display's grid and a set finished early is held for it (as for Reprojection rot / pos / follow); the in-between for
  refresh k is located k periods after the set's own views were. They are then all predicted as far ahead as the
  frame's own latch to display.
- `2`: every refresh gets an in-between, the set's first too (its own images only where one is missing: its grid0 is
  then a refresh before its first, never shown), each located a lead L before its display. L adapts each half second
  (down 1 ms when the render thread came to over a tenth of them after their time: L is longer than the frame's latch
  to its present; else up 1 ms when an image was not finished in time, the XR thread's count; else down 0.1 ms); `LARECOMP_XR_INBETWEEN_LEAD_MS=<ms>` fixes it. One image more a frame than `1`.

How many refreshes a frame is shown for is not the same for every frame at 72, 80, 90 (with the game at 60 FPS) and
144 Hz. The XR thread knows it at the game's vsync (`hz_cadence_next`, hz_filter.h; tested by `tools/test_hz_filter.c`)
and each set gets that many (`xr_refreshes_of`): at 90 Hz one in-between, then none, in turn. A frame shown once has
its own images there and costs nothing more, so `1` draws one image a refresh at every rate, and the time a frame has is
counted with the average (1.5 refreshes at 90 Hz).

At those rates two sets may wait for their refresh, not one (xr_loop.c `set_depth`). The game's vsyncs at 90 Hz come 22.2
and 11.1 ms apart, and a set is held for its refresh, two after its vsync and later with a longer lead. With one waiting
set, the set of a frame shown once was still held when the next frame's was done, a refresh after it, and that frame's
`xr_set_begin` waited for it. At a lead of 0 it was submitted 11 ms after its vsync and its in-between was just on time. At
a lead of 1 it was submitted 22 ms after it and nearly every in-between was drawn 11 ms after its time (the log's "late").
On the desktop those were still finished for their refresh, but predicted 11 ms less far ahead than the set's own image,
which is the jump described above. With two waiting sets all are predicted equally far ahead.

The double image at 90 Hz with the game at 60, at the house with the recorded head track played forward and back, poses
predicted from the head's velocity (`MOCK_XR_PREDICT=extrap`), the lead held at 1 or more, deg rms:

| | off | one waiting set | two |
|---|---|---|---|
| poses, 6 windows | 0.37 to 0.52 | 0.33 to 0.39 | 0.29 to 0.31 |
| pixels, forward / back | 0.26 / 1.06 | 0.18 / 0.74 | 0.15 / 0.65 |

At the lead the desktop comes to by itself (-1 or 0) both give 0.16: there the wait made no difference, and the lead
matters more than the second set. With `tools/xrmock/headpose.py`'s made-up track (turns to 120 degrees a second) at a
lead of 1 it goes the other way, 1.55 with one and 1.8 with two: that head turns so hard that 11 ms less prediction is worth
more than an equal one. With the mock's own poses (no prediction error) both are near 0 where no refresh is lost.

Two waiting sets and the one shown need a third pair of swapchains (HUD, eyes, in-betweens), made the first time
in-betweens are made at such a rate: at 1680 x 1760 about 170 MB. If it can't be made, or would leave the in-betweens too
few swapchains ("Swapchains" below), one set waits as at the other rates.
When both waiting sets are due at the same refresh the older one is passed over (`passed over` in the `[xr]` 5 s line).
At 120 Hz, at 90 Hz with the game at 30, and without in-betweens one set waits.

How far ahead the views are located is the lead: the refresh the sets are finished for, counted from their vsync
(xr_loop.c `lead_note`). While in-betweens are made it is the latest one the sets and in-betweens of the last two
seconds or so needed, hitches left out, because each change of it is itself one doubled image. The time a present waited
for the set before it is taken off: a set held for its refresh makes the next present wait, and with that wait counted
a hitch can leave the lead refreshes too long (seen once: Mabe with the game at 30 FPS, 122 ms latch to display against 91).

Executions of the eye passes per game frame at 120 Hz: `1` two (the set and one in-between), `2` three (the set, never shown, and
two). On is `1`: on the desktop at the house (xrmock, the owner's recorded head track, the double image measured from
the pixels of consecutive refreshes, `tools/xrmock/reproj-report.py`) the double image is 0.74 deg rms off, 0.29 with
`1` and 0.25 with `2`; on a steady 30 deg/s turn 0.25, 0.042 and 0.032. `2` takes off a further seventh for half as
much again GPU and render-thread time, which the Steam Frame has nowhere (by estimate not even at the house at 1728 px).

Where they are made: only where they fit. Every half second these are checked:

- the GPU: the game frame's time, the in-betweens' (measured while made; else the game frame's times their ratio to it,
  averaged over the half seconds measured) and the compositor's (`LARECOMP_XR_INBETWEEN_RESERVE_MS` a refresh, 1.5)
  against the frame's refreshes. With Dynamic Resolution on, the game frame counts as what it can be brought down to
  with eyes at least 1728 pixels wide (`output_scale_vr_least`), or 1400 on the Steam Frame, whose eyes are 1680 at full
  size ("On the Steam Frame" below);
- the render thread: its own CPU time for the frame, the wait for the refresh and the replays, against the longest
  frame's refreshes. Up to 0.3.0 this was the time from the views' latch to the set's submission, waits included, and
  that put them aside in the Field once on a PC (0.2.0, RTX 3080: 12.2 ms by that count; about 5 ms of work in Mabe
  with the mock headset);
- the images: more than half of a half second's in-betweens not finished for their refresh (the XR thread's count).

Over in two half seconds in a row: they step aside (an `[inbetween]` line at each change) and the area (the level and
the camera's zone box) is noted. They come back there once the estimate is under 85% (95% where Dynamic Resolution holds
the time) for two seconds and a hold has passed (3 s, doubled for each step aside within 10 s of the last return, 60 s
at most). In an area not noted they come back as soon as it fits. While they are made, dynamic resolution gives each image of
the frame its share of the refreshes less the compositor's. Stepped aside is the same as off: the frame is not logged,
the sets are not on the grid, nothing is replayed, and Reprojection (`LARECOMP_XR_REPROJ`) acts as set; while they are
made it does not run. A frame gets none when its log is not whole, the storage its draws read changed since, an object
it used was freed, the game thread is two frames on, its render scale's allocation changed, or a Surroundings capture
is under way. With the 30 FPS hold at 120 Hz (four refreshes), and while Black Frame Insertion is armed, `2` makes the
in-betweens of `1`.

**Menus and changes.** A frame with no new picture of the world (the pause menu, a load) counts neither for nor against. In the
session of 2026-12-22 they stepped aside in Mabe Village at 90 Hz with the game at 60, the player went to 30, and in the
8 s before a menu they never came back: the area was noted, which takes four half seconds (4 s at 30) under 95%, and one in-between
was taken for 1.17 of a frame. The `they fit here again` 7 s later was judged on the menu's light frames. So after a change of the
display's rate, the game's rate, Table Edge, Surroundings or the In-between Frames row the first half second of the world decides
alone (`[inbetween] decided afresh after 0.55 s, 18 frames: made; ...`), with the holds and the noted areas forgotten.
`LARECOMP_XR_INBETWEEN_RULE=old` judges as before.

**What one costs.** Each has the time of its own submissions summed up, and counts when its last timestamp is read, a few frames
later, whatever became of it. Before, the time read was divided by the in-betweens that went to a set. In that session the runtime had refused the
third pair's images and every third one was drawn for nothing, so the ratio read 1.18, 1.49 and 1.16; the 120 Hz session of the same day,
where nothing was refused, had 0.93 and the bench 0.82 to 0.88. Whether SteamVR's compositor runs inside some of them on the
Frame, which their timestamps can't tell, is not known: the `[gpuclk]` line below has the numbers for it.

**The game held at 30.** Where the pacer holds the game at 30 at a rate that gives 60, or the FPS target does (`pace_held_30`), a
frame is shown for four refreshes at 120 Hz and three at 90, and the in-betweens, the budget and the cadence follow
(`[xr] the game held at 30 fps: 4 refreshes a frame`, `at 60 fps again`). It used to count as 60: one in-between, then two
refreshes with an older picture. `LARECOMP_XR_REPROJ` draws for those refreshes too, three redraws a set in the pacer's hold at 120 Hz where it was one. The pacer is not told, its budgets stay those of 60. Both rates decide afresh and keep their own
noted areas. When a hold ends, in-betweens that don't fit at 60 are left out at once, by what they cost at 30, and one
whose refresh is now the next frame's is not drawn. `LARECOMP_XR_HOLD_CADENCE=0`: a hold counts as 60 again.

**Held at 30 for them** (`LARECOMP_XR_INBETWEEN_HOLD30=1`, off). At 90 Hz with the game set to 60, where they don't fit at 60 but do
at 30, the game is held at 30 (`pace_xr_ib_hold`), three refreshes a frame with a picture each, and goes back to 60 where they
take at most 85% of the time there. It gains little. A frame at 60 has 16.7 ms for itself and half an in-between, at 30 it has 33.3 for itself and
two, and the compositor takes 1.5 ms a refresh of both. The heaviest frame that fits:

| one in-between costs | at 60 | at 30 |
|---|---|---|
| 0.7 of a frame | 10.7 ms | 12.0 ms |
| 0.85 | 10.1 ms | 10.7 ms |
| a whole frame | 9.6 ms | 9.6 ms |

Changes are few (`vr_fit.h` `vr_hold_next`): four half seconds in a row for either, 10 s at 30 at least (doubled, up to a minute, when it
follows a return within half a minute), and in one area neither again within 20 s of the last time. Until in-betweens have been made
once in a session one is taken for a whole frame, so a session that starts in a heavy place is not held.

While logging, the ring and view culls of depth-only passes stay on (`ring_early`): a skipped draw's key is logged, so
a replay's place in the log follows the frame's draws whichever of them its own views skip.

**Moving things (`LARECOMP_XR_INBETWEEN_MOTION=1`, a prototype, off by default; `runtime/nvn/interp.c`,
`vulkan/ib_motion.c`).** An in-between shows the head's place at its refresh, but Link, the enemies and the table's follow
motion only move once a game frame: at 90 Hz with the game at 60, for 2, 1, 2, 1 refreshes. With this on, the game
frame's own images are drawn between the frame before and this one: at 1/3 of the way when the frame is shown for two
refreshes, at 2/3 when for one. The in-between of a frame shown twice is the frame as it is. So every refresh moves on by 2/3
of a game frame, and no more images are drawn than without it. Motion is shown up to 2/3 of a game frame later (11 ms),
5.6 ms on average; the head is not.

- The blend is made while the frame is executed (`motion_cb`): a per-object uniform buffer sits at the address it had two
  frames before, so a table made at the end of the last frame names its partner. The eye cameras never get there and stay
  the headset's. The camera and light blocks (slots 0 and 1) are never blended. The table's place is taken between the
  last frame's and this one's (stereo.c `rig_drawn`). A buffer without a partner, one that jumped and one holding addresses
  show this frame's values.
- An in-between draws the shadow map again (`LARECOMP_XR_INBETWEEN_SHARED=draw`, unless set): the one left by the frame has
  its casters at another time, which put Link's lit side in his own shadow.
- 90 Hz with the game at 60 only (120 Hz has a rule, own images at 1/2, never run). At 72, 80 and 144 Hz, with the game held at 30, over a skipped vsync, a cut,
  and where in-betweens step aside, the images are as they were. `LARECOMP_XR_INBETWEEN=2` was not looked at.
- Not measured on the Frame yet.

With Black Frame Insertion (below) on as well: a refresh with an in-between drawn for it is lit (xr_loop.c `end_frame`,
`inbetween_for`): what Black Frame Insertion leaves dark is an image shown again, and an in-between is a new one. So
where they are made they win, every refresh shows an image of its own and none is dark (`[xr] black frame insertion:
in-between frames made ...`, its 5 s line counts the refreshes lit by an in-between; the VR tab's row "In-between Frames
fill the black refreshes here."), a refresh whose in-between is missing is dark rather than a repeat, and where they
step aside Black Frame Insertion flashes as set. Nor is a refresh lit with the image lit on the one before (`image_for`;
the 5 s line's "dark (n of them the image lit before)"): a set late for its flash, its in-between lit on the refresh
after its own, would have that in-between again. The sets' prediction, grid line and hold are Black Frame Insertion's
(its lit phase): the set's own image is lit on its refresh and the in-between on the next. With `1` the prediction's
lead also counts each in-between's (xr_loop.c `lead_note`): its views are located as long after the set's as its refresh
is after the set's first, so it needs the set's lead; from the sets' alone (Black Frame Insertion takes the waits for a
held set off theirs) the lead came down a refresh where the frame is light and no in-between was finished for its
refresh.

### On the Steam Frame: the clock, level loads, the least width

Where the GPU's clock can be read (`runtime/nvn/gpu_clock.c`: Linux devfreq, `/sys/class/devfreq/*gpu*`, once a game frame,
no root needed) the rule and dynamic resolution go by `runtime/nvn/vr_fit.h` (`tools/test_vr_fit.c`). Without it, on a PC,
macOS and Android, both decide as above and as in PASSES.md. `LARECOMP_VR_FIT=0` turns it off on the Frame too.

- **Level loads don't count.** The frames without the world and the level's first half second are left out of both. They
  used to raise the eyes a step (light frames) and then drop them a big one (the first second is heavy).
- **A half second's time** is the median of the averages of neighbouring frames. With an in-between for every second frame
  (90 Hz, the game at 60) the frames are read as 2 and 16 ms in turn, and the plain median took one or the other.
- **The width.** 70% of a frame counts as fixed, 30% as area. Mabe Village takes 8.5, 9.2, 9.4 and 10.7 ms at 1152, 1344, 1376
  and 1680 px (0.3.0, simulated headset, steady frames, no in-betweens): less than half the pixels saves a fifth. Down when 2 of
  the last 3 half seconds were over the budget, to 92% of it; up to the same place in one go after two seconds with room for
  two steps or more (it was 32 px every 3 s; a level's fade-out is light too and lasts one second), never without the world on screen. Where going up was too much within 5 s it waits 10 s, then 20, 40, 60, until the next level.
- **The least width** while in-betweens are made is 1400 px: the rule counts on it and dynamic resolution keeps to it.
  Where the GPU has no time for them at that, it goes as low as it takes to keep them (to 97% of the time there is), in one go
  and to `LARECOMP_XR_INBETWEEN_LEAST` pixels at the least (1152; `1400`: they step aside there). Up again after two
  seconds with room for two steps, later each time that was too much. Only for the GPU's time: where the render thread has none
  for them they step aside, as narrower eyes would not help it. The log has `[inbetween] the eyes at <n> px or more to keep them`.
  Stepped aside it is `LARECOMP_VR_DYNRES_MIN` (1152) again.
- **Stepping aside** takes a second when the estimate is over the time by more than a twentieth, two when by less.
- **The clock** follows the load. GPU times are taken to the most it may run at now (time x clock / top). In Mabe that changes
  nothing by the old logs: the same 9.1 ms at 1152 px with the GPU busy 72% and 100% of the time. In the house it does: 8.6 ms
  at 1680 px with the GPU busy a quarter of the time, 5.6 at 1504 px with a third. `LARECOMP_GPU_CLOCK=0`: the times as measured. Not checked against the clock itself on the Frame yet.

The `[gpuclk]` line (every 5 s, or every `LARECOMP_GPU_CLOCK_LOG=<n>` game frames) has the clock's average, least and most, the most it may run
at and the frames spent there, the eyes' width, the game frame's and its in-betweens' GPU time as measured and at the top
clock, the frames' and the in-betweens' times next to each other (what a tenth of them are under, the middle, what a tenth are over),
how many in-betweens were drawn and how many of those for nothing, the in-betweens not finished for their refresh, and what a read of the clock took. In a
place that doesn't change, the two times a tenth are under are the frame and the in-between with the least of anything else on the GPU in them.
If their ratio is the bench's 0.85 or so and the middles' is well over it, SteamVR's compositor runs inside the in-betweens more than inside
the frame, and the 1.5 ms a refresh kept for it is counted twice there. If both are near the same, one costs that much. On the desktop
the spread is wide without a compositor, from the other programs on the GPU (1.1 to 3 ms around 1.7).

## Swapchains (`runtime/xr/xr_vk.c`, `xr_chain_plan.h`)

SteamVR on the Steam Frame gave a session 16 swapchains at a time: in the session of 2026-12-22 the 17th
`xrCreateSwapchain` returned `XR_ERROR_LIMIT_REACHED`. It was the first in-between image of the third pair, so at 90 Hz with
the game at 60 one set in three had none. A swapchain destroyed made room for another in an Azahar VR log from the Frame.

Both eyes are the two layers of one swapchain, and Black Frame Insertion's black image and the laser's beam and dot are
parts of one of 128 x 512 (`xr_pointer.c`). What there is:

| | both eyes in one | one an eye | before |
|---|---|---|---|
| at the start: two pairs of HUD and eyes, the small images | 5 | 7 | 9 |
| 120 Hz, game at 60 | 7 | 11 | 13 |
| 90 Hz, game at 60 | 10 | 11, no third pair | 18 wanted |
| 90 Hz, game at 30 | 9 | 15 | 17 wanted |
| 90 Hz, 60 then 30 or 30 then 60 in one session | 12, or 13 | 15 | 24 wanted |
| 120 Hz, game at 30 | 11 | 15, one pair with 1 in-between of 3 | 21 wanted |

13 is when a set at 30 comes to use the third pair, which then gets its second in-between. All three pairs with three
in-betweens each, the most there can be with both eyes in one, are 16.

- Each eye is drawn through a 2D view of its own layer (`XrEyeTarget.view`, `.layer` for barriers), at 0,0 of an image of the
  size it always had, so the present, the edge pass and the redraws are the same as with an image an eye, nothing bleeds
  over a seam, and Valve's foveation layer finds the width it was told of. One double-wide image would have needed an
  offset in every pass that ends in it.
- A runtime that makes no swapchain of two layers gets one an eye (`[xr] the runtime makes no swapchains of two layers`).
  `LARECOMP_XR_EYE_LAYERS=0` asks for that. Only the making of them is checked: if `xrEndFrame` refused the layers, the log
  would be full of `xrEndFrame failed` and that switch is the way out.
- SteamVR on the Frame gives a colour swapchain of exactly two layers a depth image of its own while Valve's render pass layer
  (`VK_LAYER_VALVE_rpo`, which Steam puts in `VK_INSTANCE_LAYERS`) is loaded: `Created rpo depth images for Vulkan swapchain N` in its
  `xrclient_lasrecomp.txt`, three images of 24 bit depth each. A swapchain of one layer gets none. The game submits no depth, so
  what is in there isn't the picture's, and SteamVR's compositor can move a picture by its depth. Whether it does was not seen
  directly; in the headset sessions of 2026-12-23 and 25, which had those images, the world doubled with every head movement at a
  picture of its own for every refresh. So the launcher takes the layer out (`AF_RPO=1` leaves it), and with the layer there all the
  same the game makes one swapchain an eye (`LARECOMP_XR_EYE_LAYERS=1`: two layers even so).
- The in-between images of the two pairs come first. The third pair is made only if it leaves them room for 90 Hz at 60 and
  at 30, within 16 or what the runtime refused at, and whole or not at all.
- A refusal is not for good. The runtime is asked again after 10 s, then 20, 40, up to 160, and at once when there are fewer
  than when it refused. An in-between without a swapchain isn't drawn. With none at all in-betweens are off until the next
  try: no set is held and the eyes keep their size.
- The log, every 5 s: `[xr] repeated refreshes: 150, 149 of them (99%) with a picture of their own ...; 10 swapchains`, and
  `[xr] IN-BETWEEN PICTURES MISSING: the runtime refuses more swapchains (...)` while it does.

`tools/test_xr_chains.sh` (in `tools/desk_tests.sh`) runs xr_vk.c, xr_loop.c and xr_pointer.c over a made-up runtime with
the limit, at each rate; xrmock has the same limit (`MOCK_XR_MAX_SWAPCHAINS`).

## Black Frame Insertion (`LARECOMP_XR_BFI`, off by default)

At 120 Hz with the game at 60 FPS each set of eye images is shown on one refresh and the other refresh is black: the
frame is ended without a projection layer. The eyes see each image once, as a 60 Hz flash, so a turn of the head cannot
show the same image at two places (the second refresh's double image, "Re-shown refreshes" above). The images get half
the light. The VR tab's Black Frame Insertion row (Picture), `LARECOMP_XR_BFI=0|1`; live.

- **Which refresh is lit** (`xr_loop.c` `bfi_step`). A set is lit once, on the refresh its poses were located for. While it
  is armed (below) the prediction is on the display's grid as in Reprojection's `rot` (`predict_time`: the latest vsync's
  target plus the lead, the latest first refresh the last 8 sets could have had), the set's grid line is noted at
  `xr_set_submit`, and a set finished early waits for it (`xr_release_completed`, up to 8 refreshes, so a lead grown by
  a hitch does not let a set replace the one before it is lit). The prediction is also on the lit refreshes' phase
  (`g_xr.bfi_phase`, first taken from the lead, then the latest flash on it): every second refresh, the same one each
  frame. A grid line off the phase moves the prediction one refresh later: those sets' poses are predicted a refresh
  further ahead than needed and they wait a refresh longer, and so does the next set's present (`xr_set_begin`). The
  lead here is less that wait: without it the extra refresh grows the next lead to match and never goes (on the mock
  every present then waited about 7 ms, 41.5 to 44 ms from the latch to the display against 27.7 off, and in Mabe
  Village the waits grew until the pacer held 30). A lead that grows onto the other phase moves the phase one refresh
  later at once (counted; one gap of three refreshes between two flashes), so the sets are not late on every refresh
  after a slowdown. A lead that shrinks onto the other phase moves it only after 32 sets there
  (`LARECOMP_XR_BFI_PHASE_DOWN=<sets>`, a test; 0: never): the move puts one set's refresh right after a flash, so that
  set is lit a refresh late or not at all. A lead that sits on the edge between two refreshes moves it up and down
  every few seconds, each time with one irregular gap (on the mock, 30 s to the end: 6 gaps of three or four
  refreshes in 37 s on a steady turn, 12 with a recorded head; 33.2 to 35.5 ms from the latch to the display). A set
  is never lit sooner than two refreshes after the last flash.
- **A late set** (its GPU work not done by the refresh its poses were located for) is lit on the next refresh of the
  phase, two refreshes after its poses; the lit refresh it missed stays dark: one flash skipped, three dark refreshes.
  Lighting the set before again there would show its image on two flashes 16.7 ms apart: the double image, once.
  `LARECOMP_XR_BFI_LATE=relight` (a test) does that instead. A second lit refresh in a row without a new set is a stall
  (a load, a hitch): the set before is lit again from then on, so the view never goes black for longer than three
  refreshes.
- **When it waits.** Armed only at a rate that shows a 60 FPS frame on two refreshes evenly (120 Hz, 119.88): at 90 Hz,
  in the 30 FPS lock (`LARECOMP_XR_FPS=30`), at 72, 80 or 144 Hz and at other PC headsets' rates it is not armed and every
  refresh shows the set, as off (a change of rate disarms it once the display's filtered rate has followed: on the
  mock about 20 refreshes at 90 Hz still flash, unevenly). Armed, it flashes only while the game gives 60: the pacer's 30 FPS hold and the FPS
  target's 30 (`pace_is_slow`, `pace_target_30`, noted with each set) show every refresh too (a 30 Hz flash is no use),
  and so do sets missing on 6 of the last 16 lit refreshes (a watchdog for a 30 FPS game the pacer does not report),
  until no more than one of the last 16 was. Each change is logged once (`[xr] black frame insertion: ...`) and the VR
  tab's row says "Waiting ...". Where in-between frames are made (`LARECOMP_XR_INBETWEEN`, "In-between frames" above)
  the refreshes with one are lit too.
- **The dark refresh's projection layer** (`LARECOMP_XR_BFI_DARK=black|none`, 2026-11-20). With SteamVR the projection
  layer is the scene's submit, so a refresh without one leaves the compositor to show what it has behind the app; in
  the headset (2026-11-20, dark refreshes without one) the picture flashed and jumped. `black` (default): a dark refresh
  has a projection layer with a 16x16 opaque black image (a corner of the laser's, made once, `xr_pointer.c` `xr_black_chain`)
  and the set's views, so the layer list has the same shape on every refresh. `none`: no projection layer (as before).
  Passthrough's dark refresh keeps none (the room, below). The mock counts a projection layer of 16 px or less as
  `black=N` on its end line, not as a picture.
- **The other layers.** The HUD / menu panel and the controller laser are quad layers and stay on every refresh: the
  compositor places them for each refresh's own head pose, so they do not double, and their text keeps its brightness.
  Surroundings, the Table Edge's fade and the blink are in the eye images and flash with them. Table Edge Passthrough:
  a dark refresh keeps `ALPHA_BLEND`, so it shows the room with nothing over it. The table is then on half the refreshes
  and the room on all of them: the room shows through the table at about half strength, and the table looks
  see-through. `LARECOMP_XR_BFI_ROOM=0` (a test) makes the dark refreshes opaque: black, the room flashing with the
  table. Only the headset can say which looks better (the mock offers no `ALPHA_BLEND`).
- **Reprojection.** While it is armed `xr_reproj_mode` is off: the refreshes a redraw would be for show nothing, so none
  is made and its swapchains are never created (the VR tab's Reprojection row says "Off while Black Frame Insertion is
  on"). At 90 Hz, where Black Frame Insertion is not armed, Reprojection works as set.
- **Brightness.** `LARECOMP_XR_BFI_GAIN=<g>` (off; 1 to 2) lifts the eye images while it flashes, in the screen filter
  step of the eye present and the edge pass (`screen_filter.h`, pf.z): each pixel times g / (1 + (g - 1) m), m its
  brightest channel (sRGB-encoded): g at black, falling to 1 at m = 1, the same factor for the three channels, so
  nothing clips and the hue stays. Half the light is about 0.73 of the sRGB value in the mid tones, so g near 1.35 gives
  the darks and mid tones back; the highlights stay where they were (they cannot go higher). The HUD panel is not lifted.
- **Cost.** The dark refresh has no projection layer: the compositor's work for it is the quads alone. The game's own
  GPU work is the same; the early sets' wait costs `xr_set_begin` waits, as in Reprojection's modes.

The `[xr] black frame insertion (...)` line (every 5 s while it is on) counts the refreshes lit and dark; the sets lit
on the refresh their poses were located for, later, and never (replaced before their refresh); the lit refreshes without
a new set, left dark or lit with the set before (and those of them in a stall); the gaps between flashes (1 to 5+
refreshes) and the phase moves.

## Switches and tests

| Variable | Meaning |
|---|---|
| `LARECOMP_STEREO=0` | VR mode without the executor (the flat image on the HUD quad, stub eyes) |
| `LARECOMP_STEREO_SIZE=WxH` | eye render size (default: the eye swapchain's) |
| `LARECOMP_STEREO_TEST=identity` | the game's own camera bytes in both eyes (eye 0 == eye 1 == flat, stretched) |
| `LARECOMP_STEREO_TEST=gamecam / gameP / gamerot / gamepos` | bisect aids: the game's V+P / P / rotation / position in the eye cameras |
| `LARECOMP_STEREO_NOAXIS=1` | floats 48-79 left as the game has them |
| `LARECOMP_STEREO_DUMP_AT=<frame>,...`, `LARECOMP_STEREO_DUMP_DIR` | eye outputs, the HUD clone and the window image as PNG |
| `LARECOMP_STEREO_PRELATCH=0` | latch the frame's camera at its first draw inside eye 0 (as before the fix; one eye flat while moving) |
| `LARECOMP_STEREO_CAMCHECK=0\|1\|2` | the per-draw camera check between the eyes (default 1; 2: details) |
| `LARECOMP_VR_FOLLOW=smooth\|room\|fixed`, `LARECOMP_VR_FOLLOW_TAU=<s>` | how the table follows the game camera (above) |
| `LARECOMP_XR_PREDICT=measured\|vsync` | the display time the eye poses are located for |
| `LARECOMP_VR_DIET=0\|dof,merge,smaa` | the VR pass diet (default all; docs/af/PASSES.md) |
| `LARECOMP_VR_DYNRES=1`, `_MIN` / `_MAX` / `_MS` | dynamic eye resolution (off by default; docs/af/PASSES.md) |
| `LARECOMP_VR_UI_SCALE=<f>` | the game's UI at f times 1920x1080 (default 1, whatever the eyes' size); 0: at the eyes' scale (above) |
| `LARECOMP_VR_HEADROOM=0` | the dynamic resolution budget and floor from before the frame end fix (14.5 ms, 1536 px; above) |
| `LARECOMP_VR_FIT=0`, `LARECOMP_GPU_CLOCK=0` | the Steam Frame's fit: off, as elsewhere; its GPU times as measured, not taken to the top clock (above) |
| `LARECOMP_GPU_CLOCK_LOG=<n>`, `LARECOMP_GPU_CLOCK_DIR=<dir>` | the `[gpuclk]` line every n game frames; a test's folder in place of `/sys/class/devfreq` |
| `LARECOMP_XR_INFLIGHT=<n>` | cap the submissions on the GPU behind the newest (off; above) |
| `LARECOMP_XR_LATE=0\|1\|force` | the head correction: off, on where the driver gives a queue of high priority (default on the Steam Frame), on with any queue (tests); above |
| `LARECOMP_XR_LATE_ITER=<n>`, `_SHARP=0`, `_ROUND=<r>`, `_WAIT=1`, `_SHOW=1` | its depth reads (2); the plain bilinear read; how far round the gaze the sharper one is used (picture heights; 0, the default: everywhere); the time from submission to done in the log (slows the XR thread); the depth instead of the picture |
| `LARECOMP_XR_REPROJ=off\|fresh\|rot\|pos\|follow` | the refreshes that show a set again: as rendered (default), a fresh pose on the same images (a test), or drawn again for their own pose (above; the VR tab's Reprojection row) |
| `LARECOMP_XR_REPROJ_SKIP=<px>`, `_ITER=<n>`, `_LOG=1` | no images below that much motion (0.25 px); the depth search's reads (3, at most 8); the `[reproj]` line (above) |
| `LARECOMP_XR_REPROJ_MV=1`, `_RECT=1` | the redraw: both eyes in one multiview pass; only the eye's rendered size drawn, the layer naming that part (both off; above) |
| `LARECOMP_XR_EYE_LAYERS=0` | a swapchain an eye instead of one for both ("Swapchains" above); `1`: one for both even with Valve's render pass layer loaded |
| `LARECOMP_XR_VIEW_LOG=0` | no `[xr] off the head when shown` line. It says every 5 s how far each refresh's picture was from where the head was at its display time (asked for afterwards), for the game's own pictures, in-betweens and those shown again; the same for a pose asked for at the refresh itself; how much that changes from one refresh to the next (the double image); and how often SteamVR gave another view shape by then |
| `LARECOMP_XR_REPROJ_JOINT=0` | a test: a set released before its redraws are done (above); default: only once they are |
| `LARECOMP_XR_INBETWEEN=0\|1\|2` | in-between frames (above; the VR tab's In-between Frames row, On = 1): off (default), the refreshes after a set's first, every refresh |
| `LARECOMP_XR_INBETWEEN_LEAD_MS=<ms>` | with `2`: L fixed (default: adapted, above) |
| `LARECOMP_XR_INBETWEEN_RESERVE_MS=<ms>` | the compositor's GPU time a refresh in the fit (1.5) |
| `LARECOMP_XR_INBETWEEN_TEST_MS=<ms>[,<from>,<to>[,<share>]]` | a test: ms added to the game frame's measured GPU time and that share of it (1) to each in-between's (from present `from` to `to`): stepping aside and back |
| `LARECOMP_XR_INBETWEEN_RULE=old` | in-betweens judged as before: menus count, nothing is decided afresh after a change (above) |
| `LARECOMP_XR_INBETWEEN_HOLD30=1` | at 90 Hz with the game set to 60: the game held at 30 where they fit only there (off; above) |
| `LARECOMP_XR_HOLD_CADENCE=0` | a hold at 30 counts as 60 for the refreshes a frame is shown for, as before (above) |
| `LARECOMP_XR_INBETWEEN_LOG=1` | an `[inbetween]` line every 5 s: sets, in-betweens made, why none, late ones (drawn over half a refresh after their time), those not finished for their refresh, the share of refreshes that showed an image drawn for them, how long before its display an image's views were located (mean and rms spread), times, the fit, L, the replays' draws not found in the frame's log, the draws / clears / copies left out (shared targets). Without it, one `[inbetween] waiting: ...` line per area where they are wanted and have never fitted |
| `LARECOMP_XR_INBETWEEN_SHARED=skip\|draw` | (default skip) an in-between's replay leaves out the draws, clears and copies whose targets are all shared (shadow map, bloom, HUD): their results from the frame are still there, as its compute results are; skipped draws still move the replay's cursor. `draw`: run them again |
| `LARECOMP_XR_INBETWEEN_MOTION=0\|1` | moving things at each refresh's own time (above; off). With `LARECOMP_XR_INBETWEEN_LOG=1` a `[motion]` line every 5 s: the frames by their own images' time, buffers blended, still, jumped and without a partner, the time it took |
| `LARECOMP_XR_INBETWEEN_MOTION_T=<t>` | a test: every frame's own images at t (0 the frame before, 1 the frame) |
| `LARECOMP_XR_INBETWEEN_MOTION_SHOT=<frame>[,<frame>...]:<dir>` | a test: a frame's first in-between drawn as it is, at 0.999999, 0.5, 0 and the own images' t for the same views, as PNGs (`ib_motion.c`) |
| `LARECOMP_XR_INBETWEEN_TEST_FORCE=1` | a desktop test: in-betweens made wherever wanted, fit or not (for image checks where they step aside) |
| `LARECOMP_XR_BFI=0\|1` | Black Frame Insertion: each set on one refresh, black on the other, at 120 Hz with the game at 60 (off; above; the VR tab's Black Frame Insertion row) |
| `LARECOMP_XR_BFI_DARK=black\|none` | the dark refresh's projection layer: the black image (default) or none (above) |
| `LARECOMP_XR_PLANE=<m>` | a headset test, off: each eye's image also as a flat panel <m> metres before the eye it was drawn for, over the projection layer. A compositor that shows an on-time layer as it is but places panels for the newest head pose corrects the head's movement this way. Not with Passthrough. Checked in xrmock (`MOCK_XR_SHOT_VIEW`): from the image's own pose no pixel is more than one off. Whether SteamVR gains by it is not known |
| `LARECOMP_XR_PLANE_AB=<s>` | with it: every <s> seconds in turn with and without the panels, the HUD hidden while without |
| `LARECOMP_XR_TEST_LAYER_YAW=<deg>` | a headset test: every other second the projection layer's views say the eyes were turned <deg> about the vertical, same images. A compositor that reprojects by the layer's pose moves the picture sideways once a second |
| `LARECOMP_XR_BFI_LATE=relight`, `LARECOMP_XR_BFI_ROOM=0`, `LARECOMP_XR_BFI_GAIN=<g>`, `LARECOMP_XR_BFI_PHASE_DOWN=<sets>` | tests: a late set's missed flash lit with the set before; Passthrough's dark refreshes opaque; the eyes' brightness lift; the sets a lead stays below the phase before it moves (off; off; off; 32, 0: never; above) |
| `LARECOMP_GPU_OVERLAP=0\|1` | the CPU / GPU overlap (VR default on, flat off on Turnip; docs/af/PASSES.md) |
| `LARECOMP_VR_FOVEATION=off\|low\|medium\|high` | eye-tracked foveation of the eye passes (above) |
| `LARECOMP_VR_FOVEATION_CAP=2`, `LARECOMP_VR_FOVEATION_RINGS=<f>` | tests: no rate coarser than 2x2; the rings' radii times f (above) |
| `LARECOMP_VR_AA=fxaa\|smaa`, `LARECOMP_VR_UPSCALE=fsr` | anti-aliasing and upscale of the eyes (off; SMAA in the PC VR packages, `VRS_AA_DEFAULT`; above) |
| `LARECOMP_VR_LIGHT_TILES=0` | the game's own light tiles in the VR mode (default: one wide frustum per tile; above) |
| `LARECOMP_MV=0\|1` | multiview stereo (default: on where the device has multiview): twins as layer 1, one run per list (above); 0: stereo v1; 1: the layered twins even without multiview |
| `LARECOMP_MV_PASSES=0` | with `LARECOMP_MV=1`: the layered twins, but each list still runs once per eye |

Mock run: `XR_RUNTIME_JSON=build/xrmock/runtime.json LARECOMP_XR=1 MOCK_XR_EYE_SIZE=1728x1728
MOCK_XR_POSE=static:0,1.6,0,0,-45 SDL_VIDEODRIVER=offscreen ENABLE_GAMESCOPE_WSI=0 ...`. The head looks 45 degrees down
at the table.

## Known limits

- Cost: per-eye execution is draw-bound. At Mabe with widened culling, both eyes take about 29-31 ms of GPU at both
  1728² and 1400². The pixel count barely matters. Multiview exists to cut that.
- Fades go to the HUD quad only. Frames with no scene (menus) keep the last eye images.
- A dispatch that writes a shared target from a twin gives eye 1 eye 0's result. Copies are twinned (above).
- Second perspective cameras (reflection, shadow, light) are not substituted.
- The loaded world ends at the zone edge (black void) unless the Table Edge is on (docs/af/EDGE.md).
