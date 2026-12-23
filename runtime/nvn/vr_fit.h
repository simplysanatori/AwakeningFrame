// What the VR mode goes by when it fits its images into the GPU's time, as plain functions (tools/test_vr_fit.c): the
// eyes' width (output_scale.c output_scale_vr_factor) and the in-between frames' rule (vulkan/inbetween.c rule). Used where the
// GPU's clock is known (gpu_clock.h: the Steam Frame; LARECOMP_VR_FIT=0: not there either); elsewhere both decide as they
// did before it.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// ---- the clock: a time measured at `mhz`, times this, is about what it is at `max` (the shaders' part follows the clock,
// the memory's less). 1: not known
static inline double vr_clock_scale(double mhz, double max) { return mhz > 0 && max > mhz ? fmax(mhz / max, 0.2) : 1; }

// ---- level loads. The frames of a load are light, the first ones of the new level heavy (its textures, its shaders):
// neither is what the level costs. scene: the level shown, 0 while no world is on screen; now: seconds. True once the
// level has been on screen for VR_SETTLE_S; without a world (the title, the pause menu) after VR_SETTLE_NONE_S, longer
// than a load.
#define VR_SETTLE_S 0.5
#define VR_SETTLE_NONE_S 4
typedef struct { uint64_t scene; double since; } VrSettle;
static inline bool vr_settled(VrSettle *s, double now, uint64_t scene) {
    if (scene != s->scene) s->scene = scene, s->since = now;
    return now - s->since >= (scene ? VR_SETTLE_S : VR_SETTLE_NONE_S);
}

// ---- a half second's GPU time a game frame, from its frames' in order. With in-between frames at 90 Hz every second
// frame has one, and the frames' times are read as 2 and 16 ms in turn where each takes 9: the median of the averages of
// two neighbours (a spike is left out of it).
static inline double vr_window_ms(const double *ms, int n) {
    double t[64];
    int m = n > 64 ? 63 : n - 1;
    if (n < 1) return 0;
    if (n == 1) return ms[0];
    for (int i = 0; i < m; i++) t[i] = (ms[i] + ms[i + 1]) / 2;
    for (int i = 1; i < m; i++)
        for (int j = i; j > 0 && t[j] < t[j - 1]; j--) { double x = t[j]; t[j] = t[j - 1], t[j - 1] = x; }
    return m & 1 ? t[m / 2] : (t[m / 2 - 1] + t[m / 2]) / 2;
}

// ---- the eyes' width
#define VR_WIDTH_STEP 32
#define VR_WIDTH_UP 4
// A frame that takes G ms with eyes `from` pixels wide: its time at `to`. 70% of it counts as fixed, 30% as area: on the
// Frame Mabe Village takes 8.5, 9.2, 9.4 and 10.7 ms at 1152, 1344, 1376 and 1680 px, the forest 8.1, 8.7, 8.8 and 10.3 at
// 1184, 1344, 1376 and 1680.
#define VR_WIDTH_FIXED 0.7
static inline double vr_width_ms(double G, double from, double to) { double r = to / from; return G * (VR_WIDTH_FIXED + (1 - VR_WIDTH_FIXED) * r * r); }
// The width at which a frame that takes G ms at width p takes `ms` (0: at none)
static inline double vr_width_for(double G, double p, double ms) {
    double r2 = G > 0 ? (ms / G - VR_WIDTH_FIXED) / (1 - VR_WIDTH_FIXED) : 0;
    return r2 > 0 ? floor(p * sqrt(r2) / VR_WIDTH_STEP) * VR_WIDTH_STEP : 0;
}

typedef struct {
    unsigned over;          // the last half seconds over the budget, a bit each
    int under;              // those in a row with room for wider eyes
    double raised;          // when the width went up, while it may prove too much yet (s; 0: not so)
    double wait, hold;      // no going up until then, and how long that was (s): it went up and that was too much
} VrWidth;

// The eyes' width for the next half second: G the last one's GPU time a game frame (vr_window_ms) at width p, lo .. hi what
// it may be. Down when 2 of the last 3 were over the budget, to where the time is predicted at 92% of it. Up to the same
// place, all the way at once, when that is two steps or more for VR_WIDTH_UP half seconds (step by step a heavy corner would
// leave the eyes soft for most of a minute; a level's fade-out is light too and lasts one second). world: false while no
// world is on screen, a long load or a menu: never up then. Where going up proves too much within 5 s it stays down for 10 s, the next time 20, 40, 60; a new
// level starts with none of that (vr_width_level).
static inline void vr_width_level(VrWidth *w) { w->over = 0, w->under = 0, w->raised = w->wait = w->hold = 0; }
static inline double vr_width_next(VrWidth *w, double now, double G, double budget, double p, double lo, double hi, bool world) {
    double np = p;
    if (lo > hi) lo = hi;
    if (p < lo || p > hi) {  // (the limits moved: the in-between frames' floor)
        w->over = 0, w->under = 0;
        return p < lo ? lo : hi;
    }
    if (w->raised > 0 && now - w->raised >= 5) w->raised = w->hold = 0;  // (it held)
    w->over = (w->over << 1 | (G > budget)) & 7;
    int over = (w->over & 1) + (w->over >> 1 & 1) + (w->over >> 2 & 1);
    double fit = fmin(vr_width_for(G, p, 0.92 * budget), hi);
    w->under = world && (fit >= p + 2 * VR_WIDTH_STEP || (fit > p && fit == hi)) ? w->under + 1 : 0;
    if (over >= 2 && p > lo) {
        np = fmax(lo, fmin(vr_width_for(G, p, 0.92 * budget), p - VR_WIDTH_STEP));
        if (w->raised > 0) {
            w->hold = w->hold > 0 ? fmin(60, w->hold * 2) : 10;
            w->wait = now + w->hold, w->raised = 0;
        }
    } else if (w->under >= VR_WIDTH_UP && now >= w->wait) w->raised = now, np = fit;
    if (np != p) w->over = 0, w->under = 0;
    return np;
}

// ---- the in-between frames' rule: the game frame's GPU time as dynamic resolution will have it while they are made, from G at
// width p. img: the time it steers for then; least: the narrowest eyes they may cost (0: dynamic resolution is off)
static inline double vr_ib_frame_ms(double G, double p, double img, double least) {
    if (!(least > 0) || !(p > 0)) return G;
    double floor_ms = vr_width_ms(G, p, least);
    if (p < least) return floor_ms;  // (narrower now, without them: it goes up to `least` for them)
    return G > img ? fmin(G, fmax(img, floor_ms)) : G;
}
// Half seconds over the budget until they step aside: `over` so far, need / budget of this one; aside at 4. A twentieth
// over or more counts twice (a second in all), less once (two seconds: a corner of the area that is a little too heavy).
#define VR_IB_OVER 4
static inline int vr_ib_over(int over, double ratio) { return ratio > 1.05 ? over + 2 : ratio > 1 ? over + 1 : 0; }

// ---- one in-between's GPU time. Its timestamps are read VK_SUBS submissions later, a few frames, so the time read in a half second
// is not that of the in-betweens made in it, nor of those that went to a set alone: one drawn for a set already replaced, or that
// the runtime had no image for, took the GPU as long. So they are counted when their time is read, whatever became of them.
// (A headset session at 90 Hz had one in-between at 1.18, 1.49 and 1.16 times a frame, a third of them drawn for nothing; 0.85 on
// the bench, where none was.)
typedef struct { uint64_t seq[64]; unsigned in, out; } VrIbDrawn;
static inline void vr_ib_drew(VrIbDrawn *d, uint64_t seq) {  // (seq: its last submission)
    if (d->in - d->out == 64) d->out++;
    d->seq[d->in++ % 64] = seq;
}
static inline int vr_ib_read(VrIbDrawn *d, uint64_t upto) {  // how many had their times read since the last call: those up to `upto`
    int n = 0;
    while (d->out != d->in && d->seq[d->out % 64] <= upto) d->out++, n++;
    return n;
}
