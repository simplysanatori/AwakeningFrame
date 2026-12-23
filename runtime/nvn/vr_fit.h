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

// What a frame and its in-betweens take of its refreshes: gpu, cpu the frame's (the GPU's, the render thread's), ib_gpu, ib_cpu one
// in-between's, ms. refr: refreshes a frame, on average; per: one's length; mode 2: its first refresh has one too; reserve: the
// compositor's a refresh. Each returned as a share of the time there is: over 1 they do not fit
typedef struct { double gpu, ib_gpu, cpu, ib_cpu; } VrIbCost;
static inline double vr_ib_count(double refr, int mode) { return refr - 1 + (mode == 2); }
static inline double vr_ib_gpu_share(const VrIbCost *c, double refr, double per, int mode, double reserve) {
    return (c->gpu + vr_ib_count(refr, mode) * c->ib_gpu + refr * reserve) / (refr * per);
}
// (the frame, then each in-between after its refresh's wait, all before the next frame's lists; mode 2: the first one may follow
// the frame directly. By the longest frame's refreshes)
static inline double vr_ib_cpu_share(const VrIbCost *c, double refr, double per, int mode) {
    double most = ceil(refr - 0.01);
    return (fmax(c->cpu, (most - 1) * per) + (mode == 2 ? 2 : 1) * c->ib_cpu) / (most * per);
}

// ---- how narrow the eyes may get to keep them. `usual` pixels is the least they cost anywhere (vr_ib_frame_ms); where they don't
// fit at that, the widest eyes they do fit at, `low` at the least. G, ib: the frame's GPU time and one in-between's at width p, img
// as in vr_ib_frame_ms, room: the share of the time they may take at a width under `usual`. 0: they don't fit at `low` either
#define VR_IB_ROOM 0.97       // (while they are made)
#define VR_IB_ROOM_BACK 0.94  // (to be made: under the 95% they come back at)
static inline double vr_ib_least(double G, double ib, double p, double img, double refr, double per, int mode, double reserve, double usual,
                                 double low, double room) {
    if (!(p > 0) || !(G > 0) || !(low < usual)) return usual;
    for (double w = usual;; w -= VR_WIDTH_STEP) {
        if (w < low) w = low;
        double at = vr_ib_frame_ms(G, p, img, w);
        VrIbCost c = {at, ib * at / G, 0, 0};
        if (vr_ib_gpu_share(&c, refr, per, mode, reserve) <= (w == usual || w == low ? 1 : room)) return w;
        if (w == low) return 0;
    }
}
// The width kept to from one half second to the next (0: none yet, `usual`): down at once, up again after VR_WIDTH_UP in a row
// with room for two steps or for `usual`; later each time it had to go down again within 5 s of that
typedef struct { double least, raised, wait, hold; int under; } VrIbLeast;
static inline double vr_ib_least_next(VrIbLeast *s, double now, double want, double usual) {
    if (!(s->least > 0)) s->least = usual;
    if (s->raised > 0 && now - s->raised >= 5) s->raised = s->hold = 0;
    if (!(want > 0)) return s->least;  // (they fit at none: vr_ib_next puts them aside)
    if (want < s->least) {
        if (s->raised > 0) s->hold = s->hold > 0 ? fmin(60, s->hold * 2) : 10, s->wait = now + s->hold, s->raised = 0;
        s->least = want, s->under = 0;
        return want;
    }
    s->under = want >= s->least + 2 * VR_WIDTH_STEP || (want > s->least && want == usual) ? s->under + 1 : 0;
    if (s->under >= VR_WIDTH_UP && now >= s->wait) s->least = want, s->raised = now, s->under = 0;
    return s->least;
}

// ---- one in-between's GPU time. It is a few submissions, whose timestamps are read VK_SUBS submissions later, a few frames on, so
// the time read in a half second is not that of the in-betweens made in it, nor of those that went to a set alone: one drawn for a set
// already replaced, or that the runtime had no image for, took the GPU as long. So each has its own submissions' time summed up, and
// counts when its last one is read, whatever became of it.
// (A headset session at 90 Hz had one in-between at 1.18, 1.49 and 1.16 times a frame, a third of them drawn for nothing; 0.85 on
// the bench, where none was.)
#define VR_IB_READ 8
typedef struct {
    uint64_t seq[64];  // the last submissions of those drawn, not read yet
    unsigned in, out;
    double ms;         // the time read so far of the one that is next
    float one[VR_IB_READ];  // those read since vr_ib_take, ms each
    int n;
} VrIbDrawn;
static inline void vr_ib_drew(VrIbDrawn *d, uint64_t seq) {  // (seq: its last submission)
    if (d->in == d->out) d->ms = 0;
    if (d->in - d->out == 64) d->out++;
    d->seq[d->in++ % 64] = seq;
}
// the submissions up to `upto` have been read (one without a time of its own, inside the one before it, is never told)
static inline void vr_ib_upto(VrIbDrawn *d, uint64_t upto) {
    while (d->out != d->in && d->seq[d->out % 64] <= upto) {
        if (d->n < VR_IB_READ) d->one[d->n++] = (float)d->ms;
        d->ms = 0, d->out++;
    }
}
static inline void vr_ib_read(VrIbDrawn *d, uint64_t seq, double ms) {  // an in-between's submission `seq` took ms
    vr_ib_upto(d, seq - 1);
    d->ms += ms;
    vr_ib_upto(d, seq);
}
static inline int vr_ib_take(VrIbDrawn *d, float one[VR_IB_READ], double *sum) {  // those read since the last call
    int n = d->n;
    *sum = d->n = 0;
    for (int i = 0; i < n; i++) *sum += one[i] = d->one[i];
    return n;
}

// ---- whether they are made: once a half second (frames of one area with the world on screen), and once on the first frames after
// the player or the pacer changed what a frame costs or how long it is shown (vr_ib_changed): then that one alone decides, and
// nothing learned before the change counts
#define VR_IB_WIN 30     // (game frames)
#define VR_IB_FRESH 12   // (after a change: half a second, at least this many)
#define VR_IB_SKIP 5     // (and the frames before them that are still the old ones': the GPU's times come a few frames late)
static inline bool vr_ib_window_done(int frames, double secs, bool fresh) {
    return frames >= VR_IB_WIN || (fresh && frames >= VR_IB_FRESH && secs >= 0.45);
}
typedef struct {
    bool made, fresh;
    int over, under;           // half seconds in a row over the budget (vr_ib_over) / with room to come back
    double back_at;            // when they were last begun
    double aside_until, hold;  // stepped aside: not before then, and how long that was
} VrIb;
enum { VR_IB_AS_IT_IS, VR_IB_BEGIN, VR_IB_AGAIN, VR_IB_ASIDE };
static inline void vr_ib_changed(VrIb *s, double now) {
    s->fresh = true, s->over = s->under = 0, s->aside_until = s->hold = 0;
    s->back_at = s->made ? now : 0;
}
// gpu, cpu: the shares above; late: most of those made were not finished for their refresh; back: the GPU's share they come back
// at where they stepped aside before (left); clock: the GPU's clock is known (vr_ib_over)
static inline int vr_ib_next(VrIb *s, double now, double gpu, double cpu, bool late, double back, bool left, bool clock) {
    bool fits = gpu <= 1 && cpu <= 1 && !late, fresh = s->fresh;
    s->fresh = false;
    if (s->made) {
        s->over = fits ? 0 : clock && cpu <= 1 && !late ? vr_ib_over(s->over, gpu) : s->over + (clock ? VR_IB_OVER / 2 : 1);
        if (fits || (s->over < (clock ? VR_IB_OVER : 2) && !fresh)) return VR_IB_AS_IT_IS;
        s->hold = s->back_at > 0 && now - s->back_at < 10 ? fmin(60, fmax(3, 2 * s->hold)) : 3;
        s->aside_until = now + s->hold;
        s->made = false, s->over = s->under = 0;
        return VR_IB_ASIDE;
    }
    if (left) s->under = gpu <= back && cpu <= 0.85 ? s->under + 1 : 0;
    if (left ? s->under < 4 || now < s->aside_until : !fits) return VR_IB_AS_IT_IS;
    s->made = true, s->back_at = now, s->over = s->under = 0;
    return left ? VR_IB_AGAIN : VR_IB_BEGIN;
}

// ---- (LARECOMP_XR_INBETWEEN_HOLD30) 90 Hz with the game at 60, where they don't fit: the game held at 30, three refreshes a frame
// each with a picture of its own, and back to 60 where they fit there with room. at60, at30: the larger share of the two above at
// either rate, once a half second of the world (a second at 30). To 30 after four in a row that fit there only; back after four in a
// row at VR_HOLD_ROOM of 60's time, or over 30's. Changes are seen, so there are few: in one area neither comes again within
// VR_HOLD_AREA_S of the last time it did, and 30 lasts VR_HOLD_S at least, twice as long each time it follows a return within
// half a minute (a minute at most).
#define VR_HOLD_ROOM 0.85
#define VR_HOLD_FITS 0.98
#define VR_HOLD_AREA_S 20
#define VR_HOLD_S 10
#define VR_HOLD_AREAS 32
typedef struct {
    bool on;
    int votes;
    double since, least;  // the last change; how long 30 lasts at least
    struct { uint64_t area; double down, up; } at[VR_HOLD_AREAS];
    unsigned n;
    uint64_t area;        // the votes'
} VrHold;
static inline bool vr_hold_next(VrHold *h, double now, uint64_t area, double at60, double at30) {
    int i = 0, n = h->n < VR_HOLD_AREAS ? (int)h->n : VR_HOLD_AREAS;
    while (i < n && h->at[i].area != area) i++;
    if (i == n) i = h->n++ % VR_HOLD_AREAS, h->at[i].area = area, h->at[i].down = h->at[i].up = -1e9;
    if (area != h->area) h->area = area, h->votes = 0;
    bool want = h->on ? at60 <= VR_HOLD_ROOM || at30 > 1 : at60 > 1 && at30 <= VR_HOLD_FITS;
    h->votes = want ? h->votes + 1 : 0;
    if (h->votes < 4) return h->on;
    if (h->on ? now - h->since < h->least || now - h->at[i].up < VR_HOLD_AREA_S : now - h->at[i].down < VR_HOLD_AREA_S) return h->on;
    if (h->on) h->at[i].up = now;
    else h->least = h->since > 0 && now - h->since < 30 ? fmin(60, 2 * h->least) : VR_HOLD_S, h->at[i].down = now;
    h->on = !h->on, h->since = now, h->votes = 0;
    return h->on;
}
