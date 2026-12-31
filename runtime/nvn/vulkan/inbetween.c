// In-between frames for the VR mode (LARECOMP_XR_INBETWEEN=0|1|2, the VR tab's In-between Frames row: Off / On = 1; off
// by default; docs/af/STEREO.md "In-between frames").
//
// At 60 FPS on a 120 Hz display each set of eye images is shown on two refreshes (four at 120 Hz in the 30 FPS hold,
// three at 90 Hz). The second shows the same images for a head that has moved on: the world steps with the head every
// other refresh (the doubling). Here each refresh after a set's first gets eye images of its own: the game frame's
// command lists, as logged by frame interpolation (runtime/nvn/interp.c: its draws and every uniform copy), run again
// through the stereo executor (per-eye cameras or multiview, the Table Edge pass, foveation, dynamic resolution, the
// culls with the new views) for views located for that refresh. Things that move in the world step at 60 (the frame's
// own uniforms); the HUD panel keeps the set's image.
//
// When. The doubling that is left is the change of the head pose's prediction error from one refresh to the next: an
// image predicted further ahead of its display next to one predicted less far is a jump between them. So every
// refresh's image is predicted the same time ahead of its display:
//   1 (On) the set's own images stay its first refresh's. Its views are located for that refresh on the display's grid
//          and the XR thread holds a set finished early (xr_set_grid, as for LARECOMP_XR_REPROJ rot / pos / follow); the
//          in-between for refresh k is located k periods after the set's own views were. As far ahead as the frame's
//          own latch to display (the Steam Frame ~48 ms, the desktop profile ~33 ms).
//   2      every refresh gets an in-between, its first too (the set's own images only where one is missing), each
//          located a lead L before its display: L shorter than the frame's own latch to display. L adapts each half
//          second: down 1 ms when the render thread came to over a tenth of them after their time (L longer than the
//          frame's latch to its present), else up 1 ms when an image was not finished for its refresh (the XR thread's
//          count), else down 0.1 ms (LARECOMP_XR_INBETWEEN_LEAD_MS=<ms>: fixed). One image more a frame.
// They are drawn on the render thread right after the set went to the XR thread (device.c vk_frame_end), the images
// acquired first, each in-between in a submission of its own, and go to the set where it is then, pending or shown
// (xr.h xr_ib_*); the XR thread picks among finished images by display time (xr_loop.c end_frame). The waits for their
// times and the replays count as replay time: the pacer and the game's GPU time leave them out.
//
// Where. Only where they fit, decided from measured times each half second (a [inbetween] line at each change): the
// game frame's GPU time, the in-betweens' (measured while made, else the game frame's times their ratio to it, averaged
// over the half seconds measured) and the compositor's (LARECOMP_XR_INBETWEEN_RESERVE_MS a refresh, 1.5) against the
// frame's refreshes; the render thread's own time for the frame (its CPU time between two sets, the replays left out:
// its waits for the game's lists, the GPU and the display are not work, and counted as such they put the in-betweens
// aside in the Field once on a PC, docs/af/STEREO.md), its wait for the refresh and the
// replays against the same (the half second's median: a stall is not what an area costs; a half second is in one area,
// begun again at a change). Whether the thread really is on time shows in the images: when the XR thread finds more than
// half of a half second's in-betweens unfinished at their refresh, they do not fit either. With VR Dynamic Resolution
// the game frame's GPU time counts as what it can bring it to (at least IB_LEAST_WIDTH pixels an eye): it lowers
// the eyes to the in-betweens' share once they are made, and before that it aims at a budget they never fit in beside
// it. Over in two half seconds in a row: stepped aside, and the area (the
// level and the camera's zone box) noted; back there only once the estimate is under 85% (95% where dynamic resolution
// holds the time) for two seconds and a hold has
// passed: 3 s, doubled for each step aside within 10 s of the last return, 60 s at most. A stall that put them aside
// where they fit (a load, another program) costs only the hold. In an area not noted they come back as soon as it fits. While they are made, dynamic resolution gives each image of the
// frame its share of the frame's refreshes less the compositor's (inbetween_dynres_ms). Stepped aside is the same as
// off: no logging, no grid, no replays; Reprojection (LARECOMP_XR_REPROJ) acts there as set, and nowhere else (exec.c
// stereo_eyes). A frame also gets none when its log is not whole (an overflow, a freed texture), the storage its draws
// read changed, an object it used was freed, its render scale's allocation changed, or a Surroundings capture is under
// way (scene.c).
//   Frames without a new picture of the world (the pause menu, a load) count neither for nor against. After a change of the display's rate,
//   the game's, Table Edge, Surroundings or the In-between Frames row the first half second of the world decides alone, the holds
//   and the areas noted before it forgotten; the same when the game goes to 30 or back by a hold (the pacer's, the FPS target's),
//   whose two rates keep their noted areas apart (`changed`). LARECOMP_XR_INBETWEEN_RULE=old: none of this, as before.
//   LARECOMP_XR_INBETWEEN_HOLD30=1 (off): at 90 Hz with the game set to 60 they have the game held at 30 where they fit only there
//   (vr_fit.h vr_hold_next, pace.c pace_xr_ib_hold). It gains little: at 30 a frame may be a twentieth heavier than at 60 where
//   an in-between costs 0.85 of a frame, no heavier where it costs a whole one.
//   Where the GPU's clock is known (the Steam Frame) vr_fit.h has its say: level loads left out, times at the top clock,
//   eyes no narrower than IB_LEAST_WIDTH_FIT while they are made, a frame a little over given longer before they step aside.
//   Where the GPU has no time for them at that width, the eyes go as narrow as it takes to keep them, LARECOMP_XR_INBETWEEN_LEAST
//   pixels at the least (1152; 1400: they step aside there, as before); only for the GPU's time, not the render thread's.
//   LARECOMP_XR_INBETWEEN_TEST_MS=<ms>[,<from>,<to>[,<share>]] (a test) adds ms to the game frame's measured GPU time and that
//   share of it (1) to each in-between's (from game frame `from` to `to`, present counts; else always): to see it step aside and come back
//   LARECOMP_XR_INBETWEEN_LOG=1: a [inbetween] line every 5 s with the counts and the times
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../platform.h"
#include "../../rt.h"
#include "../cam_override.h"
#include "../gpu_clock.h"
#include "../interp.h"
#include "../output_scale.h"
#include "../pace.h"
#include "../vr_fit.h"
#include "edge.h"
#include "record.h"
#include "stereo.h"
#include "vk.h"
#ifdef LARECOMP_HAVE_XR
#include "../../xr/xr.h"
#endif

bool inbetween_logging(void);
bool inbetween_takes_set(void);
void inbetween_frame_scale(float sx, float sy, float ax, float ay);
void inbetween_after_submit(void);
void inbetween_set(int on);
double inbetween_dynres_ms(double ms);
bool inbetween_width_in(VrWidthIn *in);
double inbetween_load(bool *made);

#ifndef LARECOMP_HAVE_XR
bool inbetween_logging(void) { return false; }
bool inbetween_takes_set(void) { return false; }
void inbetween_frame_scale(float sx, float sy, float ax, float ay) { (void)sx, (void)sy, (void)ax, (void)ay; }
void inbetween_after_submit(void) {}
void inbetween_set(int on) { (void)on; }
double inbetween_dynres_ms(double ms) { return ms; }
bool inbetween_width_in(VrWidthIn *in) { (void)in; return false; }
double inbetween_load(bool *made) { return *made = false, 0; }
#else
void stereo_replay_views(const XrEyeView ev[2], uint64_t id);
void stereo_replay_views_off(void);
int stereo_inbetween(bool (*eye_target)(int, VkImage *, VkImageView *, VkFormat *, VkExtent2D *), uint64_t *seq, uint32_t filled[2][2]);
void inbetween_gpu_read(double ms);
void renderer_get_scale(float *sx, float *sy);
void renderer_set_scale(float sx, float sy);
void renderer_get_alloc_scale(float *ax, float *ay);
int scene_ring_phase(void);
uint64_t renderer_exec_frame(void);
uint64_t renderer_present_count(void);
bool vk_gpu_split_ns(uint64_t out[4]);
double output_scale_vr_least(double G, double least);
double output_scale_vr_width(void);
double output_scale_vr_floor(double least);
#define IB_LEAST_WIDTH 1728  // (pixels: the eye width dynamic resolution may be counted on to go down to, to fit them; more than the Steam Frame's eyes have)
#define IB_LEAST_WIDTH_FIT 1400  // (the same where the GPU's clock is known, vr_fit.h: the Steam Frame, 1680 at full size; dynamic resolution keeps to it while they are made)

static struct {
    bool init;
    int mode;  // what on is: 1, or 2 (LARECOMP_XR_INBETWEEN=2)
    double reserve_ms, test_ms, test_share, lead_ms, least;
    long test_from, test_to;
    bool old, hold30;  // (LARECOMP_XR_INBETWEEN_RULE=old, LARECOMP_XR_INBETWEEN_HOLD30=1)
    bool log, force;  // (force: LARECOMP_XR_INBETWEEN_TEST_FORCE=1, a desktop test: made wherever they are wanted, fit or not)
} cfg;
static _Atomic int g_want = -1;  // 0 off, else the mode (-1: the environment's, read once)

static void cfg_init(void) {
    cfg.init = true;
    const char *e = getenv("LARECOMP_XR_INBETWEEN");
    int w = e && !xr_late_on() ? atoi(e) : 0;  // (the head correction gives every refresh its picture)
    w = w < 0 ? 0 : w > 2 ? 2 : w;
    cfg.mode = w == 2 ? 2 : 1;
    int none = -1;
    atomic_compare_exchange_strong(&g_want, &none, w);  // (the VR tab may have set it already)
    e = getenv("LARECOMP_XR_INBETWEEN_RESERVE_MS");
    cfg.reserve_ms = e ? atof(e) : 1.5;
    e = getenv("LARECOMP_XR_INBETWEEN_TEST_MS");
    cfg.test_from = 0, cfg.test_to = -1, cfg.test_share = 1;
    if (e) sscanf(e, "%lf,%ld,%ld,%lf", &cfg.test_ms, &cfg.test_from, &cfg.test_to, &cfg.test_share);
    e = getenv("LARECOMP_XR_INBETWEEN_RULE");
    cfg.old = e && !strcmp(e, "old");
    cfg.hold30 = getenv("LARECOMP_XR_INBETWEEN_HOLD30") && atoi(getenv("LARECOMP_XR_INBETWEEN_HOLD30")) > 0;
    e = getenv("LARECOMP_XR_INBETWEEN_LEAD_MS");
    cfg.lead_ms = e ? atof(e) : 0;
    e = getenv("LARECOMP_XR_INBETWEEN_LEAST");
    cfg.least = cfg.old ? IB_LEAST_WIDTH_FIT : fmin(IB_LEAST_WIDTH_FIT, fmax(256, e ? atof(e) : 1152));
    cfg.log = getenv("LARECOMP_XR_INBETWEEN_LOG") != NULL;
    cfg.force = getenv("LARECOMP_XR_INBETWEEN_TEST_FORCE") && atoi(getenv("LARECOMP_XR_INBETWEEN_TEST_FORCE")) > 0;
    if (atomic_load(&g_want) > 0 || cfg.test_ms)
        LOG("[inbetween] %s; compositor's GPU %.1f ms a refresh; test %.1f ms\n",
            atomic_load(&g_want) == 2 ? "every refresh" : atomic_load(&g_want) ? "after the set's first refresh" : "off now", cfg.reserve_ms, cfg.test_ms);
    if (cfg.old) LOG("[inbetween] the old rule (LARECOMP_XR_INBETWEEN_RULE=old)\n");
    if (cfg.hold30) LOG("[inbetween] at 90 Hz with the game at 60: held at 30 where they fit only there (LARECOMP_XR_INBETWEEN_HOLD30)\n");
}

void inbetween_set(int on) {
    if (!cfg.init) cfg_init();
    if (xr_late_on()) on = 0;
    atomic_store(&g_want, on ? cfg.mode : 0);
    LOG("[inbetween] %s (VR settings)\n", on ? "on" : "off");
}

// ---- the rule (once a game frame, at its set's submission)
#define WIN VR_IB_WIN
static struct {
    VrIb ib;                   // (vr_fit.h) .made: in-betweens being made; else stepped aside (or off): as off
    uint64_t frames;           // game frames seen (the test's count)
    uint64_t prev_gpu;
    bool have_prev;
    // this window's (WIN game frames in one area): sums, and the render thread's times a frame (their median counts: a
    // stall, a level's load, is not what the area costs)
    int wn, wib, wimg;         // frames, frames with in-betweens made, those in-betweens
    int w_read;                // the in-betweens w_ib_gpu is the time of
    double w_from;             // when it began (s)
    VrIbDrawn drawn;
    int skip;                  // frames still to leave out (vr_ib_changed)
    double w_gpu, w_ib_gpu, w_test;
    double w_cpu[WIN], w_ib_cpu[WIN];  // the render thread's CPU time: the frame's, one of its in-betweens'
    uint64_t cpu_mark, prev_ns;        // its CPU time and the clock at the end of the last frame's in-betweens
    double refr, per;          // refreshes a frame, on average (1.5 at 90 Hz with the game at 60), and one's length, ms
    int mode;                  // the mode they are made in (engaged)
    double lead_ms;            // (mode 2) L
    uint64_t fell_prev, w_fell;  // (xr_ib_fell at the last window's end)
    int w_gone;                // in-betweens drawn for a set already replaced
    int w_late;                // in-betweens the render thread came to after their time
    double ratio_gpu, ratio_cpu;  // one in-between's time over the game frame's (measured, averaged over windows; 1 until then)
    unsigned area_frames;      // game frames since the area began
    VrSettle settle;           // (vr_fit.h) level loads
    bool settled, new_level;   // this level's frames count / it began since dynamic resolution last asked
    uint64_t level;            // the last one on screen
    uint64_t area;             // (with held30, not the place alone)
    uint64_t place, waited_area;  // (the place alone; the last one said to be waited in)
    uint64_t setting;          // what the player set (setting_now)
    double fresh_s, last;      // (the log's) since that or a hold changed: seconds and game frames of the world; the last frame's time
    int fresh_n;
    bool held30;               // the game at 30 by a hold that can end
    VrHold hold;               // (LARECOMP_XR_INBETWEEN_HOLD30)
    VrIbLeast least;           // (vr_fit.h) the narrowest eyes they are kept with now
    VrIbCost cost;             // the last window's (gpu 0: none since the setting)
    uint64_t steps;            // changes so far
    float sx, sy, ax, ay;      // the render scale the frame was drawn at (inbetween_frame_scale)
    bool scale_ok;
} S = {.ratio_gpu = 1, .ratio_cpu = 1, .ib.hold = 3, .lead_ms = 30};
static struct { uint64_t sets, made, gone, no_times, no_log, no_storage, freed, scale, capture, failed, late, ahead, stale, again; double wait_ms, cpu_ms, acq_ms, lock_ms; } st;
#define AREAS 64
static uint64_t g_no_fit[AREAS];  // the areas they stepped aside in (this session)
static int g_no_fit_n;
static _Atomic int g_load;  // (inbetween_load) in thousandths; below 0: wanted, not made
bool inbetween_logging(void) { return S.ib.made; }

// The area: the level and the zone box the camera keeps to (a dungeon's room, an overworld screen's area)
static uint64_t area_now(void) {
    extern const char *game_level_name(void);  // (hle/warp.c)
    extern bool cam_override_zone(float lo[3], float hi[3]);
    const char *lv = game_level_name();
    uint64_t h = 1469598103934665603ull;
    for (const char *c = lv ? lv : ""; *c; c++) h = (h ^ (uint8_t)*c) * 1099511628211ull;
    float lo[3], hi[3];
    if (cam_override_zone(lo, hi))
        for (int i = 0; i < 3; i++) h = (h ^ (uint64_t)(int64_t)lroundf(lo[i]) ^ (uint64_t)(int64_t)lroundf(hi[i]) << 20) * 1099511628211ull;
    return h | 1;
}
// The level on screen (vr_settled), 0 while there is none
static uint64_t level_now(void) {
    extern const char *game_level_name(void);
    extern int game_in_play(void);      // (hle/warp.c)
    extern bool world_on_screen(void);  // (hle/mirror.c)
    if (!game_in_play() || !world_on_screen()) return 0;
    uint64_t h = 1469598103934665603ull;
    for (const char *c = game_level_name(); *c; c++) h = (h ^ (uint8_t)*c) * 1099511628211ull;
    return h | 1;
}
static bool fit_on(void) {  // (vr_fit.h decides)
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_VR_FIT") || atoi(getenv("LARECOMP_VR_FIT")) != 0;
    return on && gpu_clock_mhz() > 0;
}
static int area_no_fit(uint64_t a) {  // (its index + 1; 0: not noted)
    for (int i = 0; i < g_no_fit_n && i < AREAS; i++) if (g_no_fit[i] == a) return i + 1;
    return 0;
}

// What the player set that changes what a frame costs or how long it is shown: the display's rate and the game's at it, Table
// Edge, Surroundings, the In-between Frames row
static uint64_t setting_now(void) {
    extern int vr_scene_mode(void);  // (nvn/vr_cull.c)
    uint64_t v[] = {(uint64_t)lroundf(xr_display_hz()), (uint64_t)lroundf(xr_refreshes_unheld() * 100), (uint64_t)edge_mode(), (uint64_t)vr_scene_mode(),
                    (uint64_t)atomic_load(&g_want)}, h = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof v / sizeof *v; i++) h = (h ^ v[i]) * 1099511628211ull;
    return h | 1;
}

static void window_begin(double now, uint64_t fell) {
    S.wn = S.wib = S.wimg = S.w_read = S.w_gone = S.w_late = 0, S.w_gpu = S.w_ib_gpu = S.w_test = 0, S.w_fell = fell, S.w_from = now;
}

static void note_change(bool on, const char *why, double gpu, double ib_gpu, double cpu, double ib_cpu, double budget, double refr) {
    S.ib.made = on;
    if (on) S.mode = atomic_load(&g_want);
    xr_set_grid(on ? S.mode : 0);
    S.steps++;
    LOG("[inbetween] %s: %s (game frame GPU %.2f ms, in-betweens %.2f ms, render thread %.2f + %.2f ms; %.2f ms for %.3g refreshes)\n",
        on ? "made" : "stepped aside", why, gpu, ib_gpu, cpu, ib_cpu, budget, refr);
}

static double median(double *v, int n) {
    double t[WIN];
    if (n <= 0) return 0;
    if (n > WIN) n = WIN;
    memcpy(t, v, n * sizeof *t);
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && t[j - 1] > t[j]; j--) { double x = t[j]; t[j] = t[j - 1], t[j - 1] = x; }
    return n & 1 ? t[n / 2] : (t[n / 2 - 1] + t[n / 2]) / 2;
}

// one image's share of the game frame's refreshes, less the compositor's
static double image_ms(double refr, double per, int mode) { return refr * (per - cfg.reserve_ms) / (refr + (mode == 2)); }

// The frame's cost as the rule counts it at `refr` refreshes a frame: G, ib, cpu, ib_cpu as measured, the GPU's with dynamic
// resolution's part (it brings a frame over an image's share down to it, or as far as it may)
static double least_at(double refr, double per, int mode, double G, double ib) {  // (0: they fit at none)
    return vr_ib_least(G, ib, output_scale_vr_width(), 0.92 * image_ms(refr, per, mode), refr, per, mode, cfg.reserve_ms,
                       output_scale_vr_floor(IB_LEAST_WIDTH_FIT), output_scale_vr_floor(cfg.least), S.ib.made ? VR_IB_ROOM : VR_IB_ROOM_BACK);
}
static VrIbCost cost_at(double refr, double per, int mode, bool fit, double G, double ib, double cpu, double ib_cpu) {
    double img = 0.92 * image_ms(refr, per, mode), at = G > img ? fmin(G, fmax(img, output_scale_vr_least(G, IB_LEAST_WIDTH))) : G;
    if (fit) {
        double w = least_at(refr, per, mode, G, ib);
        at = vr_ib_frame_ms(G, output_scale_vr_width(), img, w > 0 ? w : output_scale_vr_floor(cfg.least));
    }
    return (VrIbCost){at, ib * (G > 0 ? at / G : 1), cpu, ib_cpu};
}

// (LARECOMP_XR_INBETWEEN_HOLD30) whether a hold for them can be asked for: 90 Hz, the game set to 60, and images to draw them into
static bool hold30_here(void) {
    return cfg.hold30 && !cfg.old && atomic_load(&g_want) > 0 && xr_ib_room() && fabsf(xr_display_hz() - 90) < 2 && fabsf(xr_refreshes_unheld() - 1.5f) < 0.05f;
}

// The player or a hold at 30 changed what a frame costs or how long it is shown: decided afresh, on the first half second of
// the world after it (vr_ib_changed). The places they stepped aside in are forgotten where the player did it; the two rates of a hold
// keep theirs apart (S.area). What they cost is known when only the rate changed: where that is over the time there is
// now, they step aside at once, or the first frames at 60 would come late and the pacer hold 30 again. True: this frame doesn't count.
static bool changed(double now, uint64_t fell, bool held30) {
    uint64_t set = setting_now();
    if (set == S.setting && held30 == S.held30) return false;
    bool first = !S.setting, player = set != S.setting;
    S.setting = set, S.held30 = held30;
    if (first) return false;
    window_begin(now, fell);
    S.skip = VR_IB_SKIP, S.fresh_s = 0, S.fresh_n = 0;
    vr_ib_changed(&S.ib, now);
    const VrIbCost known = S.cost, *c = &known;
    if (player) g_no_fit_n = 0, S.waited_area = 0, S.cost.gpu = 0, atomic_store(&g_load, 0);
    double nib = vr_ib_count(S.refr, S.mode);
    if (S.ib.made && atomic_load(&g_want) <= 0)
        note_change(false, "turned off", c->gpu, nib * c->ib_gpu, c->cpu, c->ib_cpu, S.refr * S.per, S.refr);
    else if (S.ib.made && !player && c->gpu > 0 && !cfg.force &&
             (vr_ib_gpu_share(c, S.refr, S.per, S.mode, cfg.reserve_ms) > 1 || vr_ib_cpu_share(c, S.refr, S.per, S.mode) > 1))
        note_change(false, "no time for them at the game's rate now", c->gpu, nib * c->ib_gpu, c->cpu, c->ib_cpu, S.refr * S.per, S.refr);
    return true;
}

// The frame's measured times into the window; at its end, the rule (vr_fit.h vr_ib_next)
static void rule(void) {
    uint64_t sp[4], now = plat_now_ns(), cpu = plat_thread_cpu_ns();
    uint64_t gpu = vk_gpu_split_ns(sp) ? sp[0] + sp[1] : 0;
    double t = now / 1e9;
    S.frames++;
    gpu_clock_frame();
    bool fit = fit_on(), timed = S.have_prev && gpu >= S.prev_gpu && cpu >= S.cpu_mark && now - S.prev_ns < 200000000ull;
    double clk_game = S.have_prev && gpu >= S.prev_gpu ? (gpu - S.prev_gpu) / 1e6 : 0, top = fit ? gpu_clock_scale() : 1;
    S.prev_gpu = gpu, S.have_prev = true;
    double ib_all = interp_replay_gpu_take(), ib_done;  // (read since the last frame: the in-betweens' of a few frames before)
    uint64_t seq = vk_pending_seq();
    if (seq > VK_SUBS + 1) vr_ib_upto(&S.drawn, seq - VK_SUBS - 1);
    float ib_one[VR_IB_READ];
    int ib_read = vr_ib_take(&S.drawn, ib_one, &ib_done);
    if (cfg.old) ib_done = ib_all;
    uint64_t area = area_now(), fell_now = xr_ib_fell(), level = level_now(), place = area;
    S.area_frames = area == S.place ? S.area_frames + 1 : 0, S.place = area;
    gpu_clock_note(output_scale_vr_width(), clk_game, ib_one, ib_read, fell_now, S.area_frames);
    bool held30 = !cfg.old && xr_refreshes_avg() > xr_refreshes_unheld() + 0.01f;
    if (held30) area ^= 0x9e3779b97f4a7c15ull;
    if (S.hold.on && !hold30_here()) S.hold = (VrHold){0}, pace_xr_ib_hold(false);
    if (!cfg.old && changed(t, fell_now, held30)) return;
    if (area != S.area) {  // (the window's frames were the area left: a window of the new one decides for it)
        S.area = area;
        window_begin(t, fell_now), S.ib.over = S.ib.under = 0;
        return;
    }
    if (fit) {
        S.new_level |= level && level != S.level;
        S.settled = vr_settled(&S.settle, t, level);
    }
    if (level) S.fresh_s += t - S.last, S.fresh_n++;
    S.last = t;
    bool same = !level || level == S.level;
    if (level) S.level = level;
    if (cfg.old) {
        if (fit && !S.settled && atomic_load(&g_want) > 0) {  // (a load, or the first frames after it: they say nothing about the level)
            window_begin(t, fell_now), S.ib.over = S.ib.under = 0;
            return;
        }
    } else {
        // Without a new picture of the world (the pause menu, a load) a frame says nothing about it, for or against, nor do the
        // first ones after that: the half second begins again, what was learned before it stays, but for another level
        if (!same) S.ib.over = S.ib.under = 0;
        if (!level) S.skip = VR_IB_SKIP;
        if (!level || (fit && !S.settled) || S.skip > 0) {
            if (level && S.skip > 0) S.skip--;
            window_begin(t, fell_now);
            return;
        }
    }
    if (timed) {
        double test = cfg.test_ms && (long)S.frames >= cfg.test_from && (cfg.test_to < 0 || (long)S.frames < cfg.test_to) ? cfg.test_ms : 0;
        S.w_gpu += clk_game * top + test, S.w_test += test, S.w_cpu[S.wn++] = (cpu - S.cpu_mark) / 1e6;
    }
    S.w_ib_gpu += ib_done * top, S.w_read += ib_read;
    bool fresh = S.ib.fresh;
    if (!vr_ib_window_done(S.wn, t - S.w_from, fresh)) return;
    double n = S.wn, gpu_f = S.w_gpu / n, cpu_f = median(S.w_cpu, S.wn);
    double refr = S.refr, per = S.per, budget = refr * per;
    int mode = S.ib.made ? S.mode : atomic_load(&g_want);
    double nib = vr_ib_count(refr, mode);  // (in-betweens a frame)
    // (enough of them to judge by: a quarter of the frames, or at the rates with fewer, 72 Hz, half of what those give)
    int tried = S.wimg + S.w_gone, read = cfg.old ? S.wimg : S.w_read;
    bool unfinished = S.ib.made && t - S.ib.back_at > 1.5 && tried >= fmax(3, fmin(WIN / 4, 0.5 * nib * n)) &&
                      fell_now - S.w_fell > (uint64_t)tried / 2;
    double ib_gpu = S.ratio_gpu * gpu_f, ib_cpu = S.ratio_cpu * cpu_f;  // (one in-between)
    if (S.ib.made && read > 0 && read >= 0.5 * nib * S.wn && S.wib > 0) {
        // (the test's time stands for a heavier frame, which each in-between repeats; the ratios are averaged so that
        // one slow window, a stall, does not keep them out of an area afterwards)
        ib_gpu = S.w_ib_gpu / read + S.w_test / n * cfg.test_share, ib_cpu = median(S.w_ib_cpu, S.wib);
        if (gpu_f > 0.5) S.ratio_gpu = 0.75 * S.ratio_gpu + 0.25 * ib_gpu / gpu_f;
        if (cpu_f > 0.2) S.ratio_cpu = 0.75 * S.ratio_cpu + 0.25 * ib_cpu / cpu_f;
    }
    VrIbCost cost = cost_at(refr, per, mode, fit, gpu_f, ib_gpu, cpu_f, ib_cpu);
    double gpu_share = vr_ib_gpu_share(&cost, refr, per, mode, cfg.reserve_ms), cpu_share = vr_ib_cpu_share(&cost, refr, per, mode);
    double back = cost.gpu < gpu_f || (fit && output_scale_vr_floor(0) > 0) ? 0.95 : 0.85;
    if (S.ib.made && S.mode == 2 && !cfg.lead_ms) {  // (L: see the top)
        uint64_t fell = xr_ib_fell();
        if (S.w_late > S.wn / 10) S.lead_ms -= 1;  // (its time came before the frame's present: none earlier than that)
        else if (fell > S.fell_prev) S.lead_ms += 1;
        else S.lead_ms -= 0.1;
        S.lead_ms = S.lead_ms < 8 ? 8 : S.lead_ms > 60 ? 60 : S.lead_ms;
        S.fell_prev = fell;
    }
    bool want = atomic_load(&g_want) > 0 && nib > 0.01;
    if (!want) {
        if (S.ib.made) note_change(false, "turned off", gpu_f, nib * ib_gpu, cpu_f, ib_cpu, budget, refr);
        S.ib.over = S.ib.under = 0, S.ib.fresh = false;
    } else {
        // In an area they stepped aside in they come back only once the estimate is under 85% (and a hold has passed); in
        // another area, as soon as it is under the budget
        double g = cfg.force ? 0 : gpu_share, c = cfg.force ? 0 : cpu_share;
        int d = vr_ib_next(&S.ib, t, g, c, unfinished && !cfg.force, back, area_no_fit(area), fit);
        const char *over = gpu_share > 1 ? "the GPU has no time for them here" : cpu_share > 1 ? "the render thread has no time for them here"
                                                                                               : "most were not finished for their refresh here";
        if (d == VR_IB_ASIDE) {
            if (!area_no_fit(area)) g_no_fit[g_no_fit_n++ % AREAS] = area;
            note_change(false, over, gpu_f, nib * ib_gpu, cpu_f, ib_cpu, budget, refr);
        } else if (d != VR_IB_AS_IT_IS) {
            S.fell_prev = xr_ib_fell();
            note_change(true, d == VR_IB_AGAIN ? "they fit here again" : S.steps ? "they fit here" : "they fit", gpu_f, nib * ib_gpu, cpu_f, ib_cpu,
                        budget, refr);
        } else if (!S.ib.made && (g > 1 || c > 1) && !area_no_fit(area) && S.waited_area != area) {
            // (wanted, never made in this area yet: one line per area, so a session where they never fit says so; the
            // headset session of 2026-11-20 had none at all in the overworld and no line to tell)
            S.waited_area = area;
            LOG("[inbetween] waiting: %s (game frame GPU %.2f ms, in-betweens %.2f ms, render thread %.2f + %.2f ms; %.2f ms for %.3g refreshes)\n",
                over, gpu_f, nib * ib_gpu, cpu_f, ib_cpu, budget, refr);
        }
    }
    if (!S.ib.made) S.least = (VrIbLeast){0};
    if (fit && S.ib.made && cfg.least < IB_LEAST_WIDTH_FIT) {
        double was = S.least.least, w = vr_ib_least_next(&S.least, t, least_at(refr, per, mode, gpu_f, ib_gpu), IB_LEAST_WIDTH_FIT);
        if (was > 0 ? w != was : w < IB_LEAST_WIDTH_FIT)
            LOG("[inbetween] the eyes at %.0f px or more to keep them (game frame GPU %.2f ms, one in-between %.2f ms at %.0f px)\n", w, gpu_f, ib_gpu,
                output_scale_vr_width());
    }
    if (fresh)
        LOG("[inbetween] decided afresh after %.2f s, %d frames: %s; GPU %.0f%%, render thread %.0f%% of their time for %.3g refreshes\n",
            S.fresh_s, S.fresh_n, S.ib.made ? "made" : want ? "aside" : "off", 100 * gpu_share, 100 * cpu_share, refr);
    S.cost = cost;
    // (the GPU's share only where dynamic resolution can't bring them in: until then it stands at what that aims for)
    double load = fmax(cpu_share, gpu_share > (S.ib.made ? 0.97 : back - 0.02) ? gpu_share : 0);
    atomic_store(&g_load, !want || cfg.force ? 0 : S.ib.made ? (int)(1000 * load) + 1 : -(int)(1000 * load * 0.9 / 0.85) - 1);
    if (hold30_here()) {
        double share[2], r[2] = {xr_refreshes_unheld(), xr_display_hz() / 30};
        for (int i = 0; i < 2; i++) {
            VrIbCost c = cost_at(r[i], per, mode, fit, gpu_f, ib_gpu, cpu_f, ib_cpu);
            share[i] = fmax(vr_ib_gpu_share(&c, r[i], per, mode, cfg.reserve_ms), vr_ib_cpu_share(&c, r[i], per, mode));
        }
        if (unfinished) share[held30] = fmax(share[held30], 1.01);
        bool was = S.hold.on, on = vr_hold_next(&S.hold, t, place, share[0], share[1]);
        if (on != was) {
            pace_xr_ib_hold(on);
            LOG("[inbetween] the game %s: they take %.0f%% of the time at 60, %.0f%% at 30\n", on ? "held at 30 for them" : "at 60 again", 100 * share[0], 100 * share[1]);
        }
    }
    static uint64_t t_log;
    if (cfg.log && now - t_log > 5000000000ull) {
        double secs = t_log ? (now - t_log) / 1e9 : 0;
        t_log = now;
        extern void interp_replay_counts_take(uint64_t *draws, uint64_t *misses, uint64_t *cb_misses);
        uint64_t rd, rm, rc;
        interp_replay_counts_take(&rd, &rm, &rc);
        extern void inbetween_shared_counts_take(uint64_t out[3]);
        uint64_t sk[3];
        inbetween_shared_counts_take(sk);
        static uint64_t fell_log;
        uint64_t shown, own;
        double ahead, spread;
        own = xr_own_images_take(&shown, &ahead, &spread);
        LOG("[inbetween] %.0f s: %s; sets %llu, in-betweens made %llu, set gone %llu; none: no times %llu, log %llu, storage %llu, "
            "freed %llu, scale %llu, capture %llu, game ahead %llu, failed %llu, old picture %llu; late %llu, not finished for their refresh %llu; "
            "own image on %.1f%% of %llu refreshes, predicted %.1f ms ahead (+-%.1f); camera changed %llu; game frame GPU %.2f ms, in-between %.2f ms (x%.2f), "
            "render thread %.2f ms, in-between %.2f ms; need %.2f of %.2f / %.2f of %.2f ms; waits %.1f ms, replays %.1f ms (images %.1f, "
            "lock %.1f); lead %.1f ms; replayed draws %llu, not found in the frame's log %llu, uniform copies not found %llu; left out (shared targets): draws %llu, clears %llu, copies %llu\n",
            secs, S.ib.made ? "made" : want ? "stepped aside" : "off", (unsigned long long)st.sets, (unsigned long long)st.made,
            (unsigned long long)st.gone, (unsigned long long)st.no_times, (unsigned long long)st.no_log, (unsigned long long)st.no_storage,
            (unsigned long long)st.freed, (unsigned long long)st.scale, (unsigned long long)st.capture, (unsigned long long)st.ahead,
            (unsigned long long)st.failed, (unsigned long long)st.again, (unsigned long long)st.late, (unsigned long long)(fell_now - fell_log),
            shown ? 100.0 * own / shown : 0.0, (unsigned long long)shown, ahead, spread, (unsigned long long)st.stale, gpu_f, ib_gpu, S.ratio_gpu, cpu_f, ib_cpu,
            gpu_share * budget, budget, cpu_share * ceil(refr - 0.01) * per, ceil(refr - 0.01) * per, st.wait_ms, st.cpu_ms,
            st.acq_ms, st.lock_ms, S.mode == 2 ? (cfg.lead_ms ? cfg.lead_ms : S.lead_ms) : 0.0, (unsigned long long)rd,
            (unsigned long long)rm, (unsigned long long)rc, (unsigned long long)sk[0], (unsigned long long)sk[1], (unsigned long long)sk[2]);
        memset(&st, 0, sizeof st);
        fell_log = fell_now;
    }
    window_begin(t, fell_now);
}

// (hle/stream.c, the game thread: how far the world is drawn) the share of their time the render thread or the GPU had to work in
// the last half second with the in-betweens: over 0.9 they are about to step aside, or, not made, can't come back. 0: not wanted
double inbetween_load(bool *made) {
    int l = atomic_load(&g_load);
    *made = l > 0;
    return fabs(l / 1000.0);
}

// (device.c, VR dynamic resolution) the game frame's GPU budget: while in-betweens are made each image of the frame
// gets its share of the frame's refreshes, less the compositor's
double inbetween_dynres_ms(double ms) {
    if (!S.ib.made || S.per <= 0) return ms;
    double img = image_ms(S.refr, S.per, S.mode);
    return img < ms ? img : ms;
}

// (device.c) what else dynamic resolution goes by where the GPU's clock is known (vr_fit.h); false: not here
bool inbetween_width_in(VrWidthIn *in) {
    if (!fit_on()) return false;
    *in = (VrWidthIn){.counts = S.settled, .new_level = S.new_level, .world = S.settle.scene != 0, .least = S.ib.made ? S.least.least > 0 ? S.least.least : IB_LEAST_WIDTH_FIT : 0};
    S.new_level = false;
    return true;
}

void inbetween_frame_scale(float sx, float sy, float ax, float ay) {
    S.sx = sx, S.sy = sy, S.ax = ax, S.ay = ay, S.scale_ok = true;
}

// (exec.c stereo_eyes: the set's eyes drawn and its views set) the in-betweens make the set's later refreshes: the set
// placed on the display's grid (its refreshes' times, xr_reshow_times), Reprojection not run for it
bool inbetween_takes_set(void) {
    if (!S.ib.made) return false;
    int64_t t[4];
    xr_reshow_times(t);
    return true;
}

// (interp.c, render thread, as exec.c's sub() reads a ring slot's timestamps before its next use: those of the submission VK_SUBS
// before the one that begins)
void inbetween_gpu_read(double ms) {
    uint64_t seq = vk_pending_seq();
    if (seq > VK_SUBS) vr_ib_read(&S.drawn, seq - VK_SUBS, ms);
}

// ---- the in-betweens of the set just submitted
static int g_k;
static VkExtent2D g_ext;
static bool ib_target(int eye, VkImage *img, VkImageView *view, VkFormat *fmt, VkExtent2D *ext) {
    XrEyeTarget t;
    uint64_t t0 = plat_now_ns();
    bool ok = xr_ib_target(g_k, eye, &t);
    st.acq_ms += (plat_now_ns() - t0) / 1e6;
    if (!ok) return false;
    *img = t.image, *view = t.view, *fmt = t.format, *ext = t.extent;
    g_ext = t.extent;
    return true;
}
// LARECOMP_VR_POST_SHOT=<frame>[,<frame>...]:<dir> (a test of LARECOMP_VR_POST_REUSE; the head turning): that frame's first in-between
// drawn four times for the same views, <dir>/stereo_<n>_eye<e>.png, n = frame * 10 + 1 (the frame's AO and glow, turned), 2 (not turned),
// 3 and 4 (its own: what they should look like, and what differs between two that are the same). The own ones last: they draw over the frame's
static void post_shot(uint64_t frame) {
    extern int vk_post_reuse_test;  // (exec.c)
    extern void vk_stereo_dump(const char *dir, uint64_t frame);
    static const char *at, *dir;
    if (!at) {
        at = getenv("LARECOMP_VR_POST_SHOT"), at = at ? at : "";
        for (const char *p = at; *p && !dir; p++) if (*p == ':') dir = p + 1;
    }
    for (const char *p = at; dir && p < dir;) {
        char *e;
        uint64_t f = strtoull(p, &e, 10), seq;
        if (e == p) break;
        p = e + 1;
        if (f != frame) continue;
        for (int i = 1; i <= 4; i++) {
            uint32_t filled[2][2] = {{0}};
            vk_post_reuse_test = i > 2 ? 0 : i;
            stereo_inbetween(ib_target, &seq, filled);
            vk_stereo_dump(dir, frame * 10 + (uint64_t)i);
        }
        vk_post_reuse_test = -1;
        LOG("[inbetween] frame %llu: LARECOMP_VR_POST_SHOT\n", (unsigned long long)frame);
    }
}


// Whether refresh k of a set is the next frame's as it is now: a hold at 30 can end between the set and its last in-between, and the
// next frame would wait for that one's time
static bool past(int k, bool hidden) { return !cfg.old && k >= (int)ceilf(xr_refreshes_avg() - 0.01f) + hidden; }

// A set that shows the eye outputs of the set before it again (a load: the frame drew no world): its lists have no new picture, so an
// in-between would be the old one under a pose it was not drawn for, and its time is mostly over. The set's own images stay up, with
// their own poses. LARECOMP_VR_IB_AGAIN=0: drawn as before
static bool again(uint64_t latch) {
    static int on = -1;
    static uint64_t last;
    if (on < 0) on = !getenv("LARECOMP_VR_IB_AGAIN") || atoi(getenv("LARECOMP_VR_IB_AGAIN")) != 0;
    bool same = latch && latch == last;
    if (latch) last = latch;
    return on && same;
}

static void frame_inbetweens(void);
void inbetween_after_submit(void) {
    if (!cfg.init) cfg_init();
    frame_inbetweens();
    S.cpu_mark = plat_thread_cpu_ns(), S.prev_ns = plat_now_ns();
}
static void frame_inbetweens(void) {
    int64_t times[4];
    uint64_t latch = 0;
    bool hidden = false;
    int n = xr_ib_due(times, &latch, &hidden);  // (refresh k of times gets in-between k, 1 .. n - 1)
    float hz = xr_display_hz();
    S.per = hz > 0 ? 1000.0 / hz : 1000.0 / 120, S.refr = fmaxf(1, xr_refreshes_avg());
    // (the runtime refused their swapchains: a frame has its own images only, and nothing is drawn, held or made smaller
    // for more until it is time to ask again)
    if (atomic_load(&g_want) > 0 && !xr_ib_room()) S.refr = 1;
    bool old_output = again(latch);
    bool made = S.ib.made;  // (the rule's decision applies from the next frame: this one was logged, or not, by the last)
    rule();
    if (!made) return;
    st.sets++;
    if (n == 1) return;  // (shown for one refresh: its own images are that one's)
    if (n < 1) { st.no_times++; return; }  // (no views of the headset's in the set: a load, nothing to wait for)
    if (old_output) { st.again++; return; }
    if (!interp_last_logged()) { st.no_log++; return; }
    if (scene_ring_phase() != 0) { st.capture++; return; }  // (scene.c: a Surroundings capture's frames are its own)
    float sx, sy, ax, ay;
    renderer_get_scale(&sx, &sy);
    renderer_get_alloc_scale(&ax, &ay);
    if (!S.scale_ok || ax != S.ax || ay != S.ay) { st.scale++; return; }
    int64_t per = times[1] - times[0];
    uint64_t frame = renderer_exec_frame();  // (this present's game frame)
    double cpu = 0, own = 0, wait = 0;
    int got = 0;
    bool room[4] = {false};  // (both eyes have an image to draw into)
    interp_replay_last(true);
    int64_t lead = (int64_t)((cfg.lead_ms ? cfg.lead_ms : S.lead_ms) * 1e6);
    // (the images first, before the waits: acquiring takes the queue's lock, which the XR thread's frame end holds while
    // the runtime waits for the GPU)
    {
        uint64_t t0 = plat_now_ns();
        for (int k = 1; k < n; k++) {
            room[k] = true;
            for (int e = 0; e < 2; e++) {
                VkImage i;
                VkImageView v;
                VkFormat f;
                VkExtent2D x;
                g_k = k, room[k] = room[k] && ib_target(e, &i, &v, &f, &x);
            }
        }
        wait += (plat_now_ns() - t0) / 1e6;
    }
    for (int k = 1; k < n; k++) {
        if (!room[k]) continue;  // (no swapchain: nobody would see it)
        if (past(k, hidden)) break;
        // (mode 1: as long after the set's latch as its refresh is after the set's first; 2: L before its display)
        uint64_t at = hidden ? xr_plat_time(times[k] - lead) : latch + (uint64_t)k * (uint64_t)per, t0 = plat_now_ns();
        if (t0 > at + (hidden ? 1000000 : (uint64_t)per / 2)) st.late++, S.w_late++;  // (located later: predicted less far ahead)
        interp_replay_sleep_until(at);
        if (past(k, hidden)) break;
        uint64_t t1 = plat_now_ns(), c1 = plat_thread_cpu_ns();
        wait += (t1 - t0) / 1e6;
        // (the lock for each replay, not over the waits: the game thread's frees wait for it)
        bool locked = interp_replay_lock();
        st.lock_ms += (plat_now_ns() - t1) / 1e6;
        if (!locked) { st.freed++; break; }
        if (!interp_storage_same()) { st.no_storage++, interp_replay_unlock(); break; }
        // (the game thread two frames on: its memory of this frame's parity is being written - the cameras the
        // replay reads, its geometry)
        if (renderer_present_count() >= frame + 2) { st.ahead++, interp_replay_unlock(); break; }
        XrEyeView ev[2];
        uint64_t id;
        if (!xr_ib_views(k, ev, &id)) { st.failed++, interp_replay_unlock(); break; }
        stereo_replay_views(ev, id);
        renderer_set_scale(S.sx, S.sy);
        g_k = k, g_ext = (VkExtent2D){0, 0};
        uint64_t seq;
        uint32_t filled[2][2] = {{0}};
        uint32_t stale = g_cam_stale;
        extern void ib_motion(int k, int n, uint64_t frame, bool (*eye_target)(int, VkImage *, VkImageView *, VkFormat *, VkExtent2D *));
        ib_motion(k, n, frame, ib_target);  // (LARECOMP_XR_INBETWEEN_MOTION: the time its moving things are drawn at)
        if (k == 1) post_shot(frame);
        int drawn = stereo_inbetween(ib_target, &seq, filled);
        vr_ib_drew(&S.drawn, seq);  // (the GPU's work whatever becomes of it)
        st.stale += g_cam_stale != stale;  // (a camera changed since the replay's latch: the game's own drawn there)
        renderer_set_scale(sx, sy);
        stereo_replay_views_off();
        interp_replay_unlock();
        cpu += (plat_now_ns() - t1) / 1e6, own += (plat_thread_cpu_ns() - c1) / 1e6;
        // (both eyes drawn, or what was acquired goes back: a size of 0)
        bool used = xr_ib_ready(k, seq, drawn == 3 ? g_ext.width : 0, g_ext.height);
        gpu_clock_drew(used);
        if (used) st.made++, got++;
        else if (drawn != 3) st.failed++;
        else st.gone++, S.w_gone++;
    }
    for (int k = 1; k < n; k++) xr_ib_ready(k, 0, 0, 0);  // (those not made after a break: their images back)
    interp_replay_last(false);
    st.wait_ms += wait, st.cpu_ms += cpu;
    if (got && S.wib < WIN) S.w_ib_cpu[S.wib++] = own / got, S.wimg += got;
}
#endif
