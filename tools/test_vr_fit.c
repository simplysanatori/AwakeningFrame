// The VR mode's fit into the GPU's time (runtime/nvn/vr_fit.h): level loads left out, a half second's time from frames
// that are read as short and long in turn, and the eyes' width (down, up, staying down after going up was too much) on simulated scenes;
// the in-between frames' rule: what they take of 60 and of 30, their GPU time against the ones it is the time of, the decision
// after a change, and the hold at 30 for them (few changes, whatever the scenes do).
// Build + run: clang -std=gnu11 -O1 -Iruntime tools/test_vr_fit.c -lm -o build/test-vr-fit && build/test-vr-fit
#include <stdio.h>

#include "nvn/vr_fit.h"

static int failed;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

// A scene that takes a + b (width / 1000)^2 ms, run for `secs`; returns the width at its end, counts the changes
typedef struct { double a, b; } Scene;
static double at(Scene s, double p) { return s.a + s.b * p * p / 1e6; }
static double run(VrWidth *w, double *now, double p, Scene s, double budget, double lo, double hi, double secs, int *changes) {
    for (double end = *now + secs; *now < end;) {
        *now += 0.5;
        double np = vr_width_next(w, *now, at(s, p), budget, p, lo, hi, true);
        if (np != p && changes) ++*changes;
        p = np;
    }
    return p;
}

// ---- the in-between frames at 90 Hz: a frame of G ms on the GPU, each in-between r times that
#define PER (1000.0 / 90)
static double share(double G, double r, double refr) {
    VrIbCost c = {G, r * G, 4, 2};
    return fmax(vr_ib_gpu_share(&c, refr, PER, 1, 1.5), vr_ib_cpu_share(&c, refr, PER, 1));
}
// The game for `secs` in areas from `scene` (its G at time t, the area's number): the hold's changes, the most in one area within
// 20 s, and how long 30 lasted; one half second of frames at 60, a second at 30, as the rule's
typedef struct { int changes, in20; double at30, first; } Held;
static Held hold_run(double secs, double r, double (*scene)(double t, uint64_t *area)) {
    VrHold h = {0};
    Held o = {.first = -1};
    static struct { double t; uint64_t area; } c[1000];
    for (double t = 0.5; t < secs; t += h.on ? 1 : 0.5) {
        uint64_t area = 1;
        double G = scene(t, &area);
        bool was = h.on;
        if (was) o.at30 += 1;
        if (vr_hold_next(&h, t, area, share(G, r, 1.5), share(G, r, 3)) == was) continue;
        if (o.first < 0) o.first = t;
        c[o.changes].t = t, c[o.changes++].area = area;
        int n = 0;
        for (int i = 0; i < o.changes; i++) n += c[i].area == area && t - c[i].t < 20;
        if (n > o.in20) o.in20 = n;
    }
    return o;
}
static double in_band(double t, uint64_t *area) { return (void)t, (void)area, 10.4; }                  // (fits at 30 only)
static double heavy(double t, uint64_t *area) { return (void)t, (void)area, 11.5; }                    // (at neither)
static double then_light(double t, uint64_t *area) { return (void)area, t < 30 ? 10.4 : 7; }
static double then_near(double t, uint64_t *area) { return (void)area, t < 30 ? 10.4 : 9.8; }          // (fits at 60, no room)
static double swaps(double t, uint64_t *area) { return (void)area, (int)(t / 5) & 1 ? 7 : 10.4; }      // (one area)
static double walk(double t, uint64_t *area) { return *area = 1 + ((int)(t / 5) & 1), *area == 1 ? 10.4 : 7; }  // (two, back and forth)
static double then_heavier(double t, uint64_t *area) { return (void)area, t < 30 ? 10.4 : 12; }

int main(void) {
    // as measured on the Frame: Mabe Village with in-between frames made, the forest, Marin and Tarin's house, Tail Cave
    const Scene mabe = {7.7, 1.35}, forest = {6.7, 1.6}, house = {2.7, 1.3}, cave = {3.7, 1.6};
    const double lo = 1152, hi = 1680, B = 9.61;  // (B: an image's share at 90 Hz with the game at 60)

    check(vr_clock_scale(903, 903) == 1 && vr_clock_scale(0, 0) == 1 && vr_clock_scale(0, 903) == 1 && vr_clock_scale(903, 0) == 1,
          "the top clock, or none known: the time as measured");
    check(fabs(vr_clock_scale(450, 900) - 0.5) < 1e-9 && vr_clock_scale(900, 680) == 1, "half the clock: half the time; held lower for heat: as measured");

    VrSettle st = {0};
    check(!vr_settled(&st, 10, 7) && !vr_settled(&st, 10.4, 7) && vr_settled(&st, 10.6, 7), "a level counts half a second after it is on screen");
    check(!vr_settled(&st, 11, 0) && !vr_settled(&st, 12, 0), "a load doesn't count");
    VrSettle title = {0};
    check(!vr_settled(&title, 3, 0) && vr_settled(&title, 20, 0), "a title screen does, after a while");
    check(!vr_settled(&st, 12.1, 8) && vr_settled(&st, 12.7, 8), "the next level does, after its first half second");

    double f[30];
    for (int i = 0; i < 30; i++) f[i] = i & 1 ? 16 : 2;
    check(fabs(vr_window_ms(f, 30) - 9) < 1e-9, "2 and 16 ms in turn are 9 ms a frame");
    f[11] = 60;
    check(fabs(vr_window_ms(f, 30) - 9) < 1e-9, "one spike doesn't count");
    for (int i = 0; i < 30; i++) f[i] = 7;
    check(vr_window_ms(f, 30) == 7 && vr_window_ms(f, 1) == 7 && vr_window_ms(f, 0) == 0 && vr_window_ms(f, 2) == 7, "even frames, and very few");

    VrWidth w = {0};
    double now = 100, p;
    int n = 0;
    p = run(&w, &now, hi, forest, B, lo, hi, 1.0, &n);
    check(n == 1 && at(forest, p) < B && at(forest, p) > 0.85 * B, "too heavy: down once, to where it fits and not much further, within a second");
    n = 0, p = run(&w, &now, p, forest, B, lo, hi, 30, &n);
    check(n == 0, "and stays there");
    const Scene fade = {2.5, 1.0};
    double before = p;
    n = 0, p = run(&w, &now, p, fade, B, lo, hi, 1.5, &n);
    for (int i = 0; i < 10; i++) now += 0.5, p = vr_width_next(&w, now, 1.5, B, p, lo, hi, false);  // (a load too long to be left out)
    p = run(&w, &now, p, forest, B, lo, hi, 5, &n);
    check(n == 0 && p == before, "a light second, a load, the next heavy place: the width stays");
    n = 0, p = run(&w, &now, p, house, B, lo, hi, 2, &n);
    check(p == hi && n == 1, "a light room: back to the full width within two seconds, at once");
    n = 0, p = run(&w, &now, 1184, cave, B, lo, hi, 3, &n);
    check(p > 1500 && n <= 2 && at(cave, p) < 0.95 * B, "a room in between: up as far as it is predicted to fit");
    n = 0, p = run(&w, &now, p, cave, B, lo, hi, 60, &n);
    check(n <= 1 && at(cave, p) < B, "and no going up and down there");

    w = (VrWidth){0}, now = 100, n = 0;
    p = run(&w, &now, 1184, mabe, B, 1400, hi, 0.5, &n);
    check(p == 1400 && n == 1, "a floor that went up is taken at once");
    n = 0, p = run(&w, &now, p, mabe, B, 1400, hi, 30, &n);
    check(p == 1400 && n == 0, "over the budget at the floor: it stays there");

    // a scene that costs more with size than the prediction has it: going up again waits
    const Scene steep = {0.3, 5.0};
    w = (VrWidth){0}, now = 100, n = 0;
    p = run(&w, &now, 1152, steep, 9.61, 1024, hi, 60, &n);
    check(n <= 6 && at(steep, p) <= 9.61, "steeper than predicted: few changes in a minute");
    w = (VrWidth){0}, now = 100, n = 0, p = 1152;
    for (int i = 0; i < 20; i++) p = run(&w, &now, p, i & 1 ? house : mabe, B, lo, hi, 3, &n);  // (light and heavy in turn, the worst case)
    printf("     %d changes in a minute of scenes that swap every 3 s\n", n);
    check(n > 0 && n <= 8, "scenes that swap every 3 s: it goes up less and less often");
    vr_width_level(&w), n = 0;
    p = run(&w, &now, p, house, B, lo, hi, 2, &n);
    check(p == hi, "a new level starts afresh");

    // the in-between frames' rule
    double img = 0.92 * B;
    check(vr_ib_frame_ms(7, 1680, img, 1400) == 7, "a frame under its share counts as it is");
    check(fabs(vr_ib_frame_ms(at(forest, 1680), 1680, img, 1400) - at(forest, 1400)) < 0.4, "over it: as it would be at the least width");
    check(vr_ib_frame_ms(9, 1680, img, 1152) == img, "or at its share, where that is wider");
    check(fabs(vr_ib_frame_ms(at(mabe, 1184), 1184, img, 1400) - at(mabe, 1400)) < 0.4, "narrower than the least now: as it will be there");
    check(vr_ib_frame_ms(12, 1680, img, 0) == 12, "dynamic resolution off: as measured");
    int o = 0, k = 0;
    while (o < VR_IB_OVER) o = vr_ib_over(o, 1.10), k++;
    check(k == 2, "a tenth over: aside after a second");
    for (o = k = 0; o < VR_IB_OVER;) o = vr_ib_over(o, 1.02), k++;
    check(k == 4 && vr_ib_over(3, 0.99) == 0, "a little over: after two, and one half second that fits starts it over");

    // how narrow the eyes may get to keep them: Surroundings Low as measured on the Frame at 1400 px, one in-between 0.82 of a frame
    #define LEAST(G, r, p, low, room) vr_ib_least(G, (r) * (G), p, img, 1.5, PER, 1, 1.5, 1400, low, room)
    check(LEAST(9.5, 0.82, 1400, 1152, 0.97) == 1400, "they fit at the usual width: it stays");
    check(LEAST(11.66, 0.82, 1400, 1152, 0.97) == 0, "Low with every pass: they fit at no width");
    double w1 = LEAST(10.8, 0.82, 1400, 1152, 0.97), g1 = vr_width_ms(10.8, 1400, w1);
    const VrIbCost c1 = {g1, 0.82 * g1};
    printf("     10.8 ms at 1400 px: %.0f px, %.2f of the time\n", w1, vr_ib_gpu_share(&c1, 1.5, PER, 1, 1.5));
    check(w1 >= 1152 && w1 < 1400 && vr_ib_gpu_share(&c1, 1.5, PER, 1, 1.5) <= 1, "a little lighter: narrower eyes keep them");
    check(LEAST(g1, 0.82, w1, 1152, 0.97) == w1 || LEAST(g1, 0.82, w1, 1152, 0.97) == w1 + VR_WIDTH_STEP, "measured again at that width: the same");
    check(LEAST(10.4, 0.82, 1400, 1152, 0.94) <= LEAST(10.4, 0.82, 1400, 1152, 0.97), "to come back with: a little more room");
    check(LEAST(10.8, 0.82, 1400, 1400, 0.97) == 1400, "held at 1400 (LARECOMP_XR_INBETWEEN_LEAST=1400): the usual width, whether they fit or not");
    VrIbLeast l = {0};
    check(vr_ib_least_next(&l, 10, 1400, 1400) == 1400 && vr_ib_least_next(&l, 10.5, 1248, 1400) == 1248, "down at once");
    check(vr_ib_least_next(&l, 11, 0, 1400) == 1248 && vr_ib_least_next(&l, 11.5, 1280, 1400) == 1248, "no width, or one step wider: as it was");
    int ups = 0;
    double was = 1248;
    for (double x = 12; x < 72; x += 0.5) {  // (wider always proves too much)
        double w2 = vr_ib_least_next(&l, x, was == 1248 ? 1344 : 1248, 1400);
        ups += w2 > was, was = w2;
    }
    printf("     %d times wider in a minute where that is always too much\n", ups);
    check(ups >= 1 && ups <= 5, "wider again after two seconds with room, then less and less often");

    // what they take of 60 and of 30 at 90 Hz: 30 has twice the time and two in-betweens a frame in place of a half
    const VrIbCost ten = {10, 8.5, 4, 2};
    check(fabs(vr_ib_gpu_share(&ten, 1.5, PER, 1, 1.5) * 16.6667 - 16.5) < 0.01 && fabs(vr_ib_gpu_share(&ten, 3, PER, 1, 1.5) * 33.3333 - 31.5) < 0.01 &&
          fabs(vr_ib_gpu_share(&ten, 4, 1000.0 / 120, 1, 1.5) * 33.3333 - 41.5) < 0.01, "10 ms and 8.5 an in-between: 16.5 of 16.7 ms at 60, 31.5 of 33.3 at 30; 41.5 at 120 Hz");
    check(fabs(vr_ib_cpu_share(&ten, 1.5, PER, 1) * 22.2222 - 13.1111) < 0.01 && fabs(vr_ib_cpu_share(&ten, 3, PER, 1) * 33.3333 - 24.2222) < 0.01,
          "the render thread: by the longest frame, after its last refresh's wait");
    double fit60 = 0, fit30 = 0, one60 = 0, one30 = 0;
    for (double G = 5; G < 15; G += 0.01) {
        if (share(G, 0.85, 1.5) <= 1) fit60 = G;
        if (share(G, 0.85, 3) <= 1) fit30 = G;
        if (share(G, 1, 1.5) <= 1) one60 = G;
        if (share(G, 1, 3) <= 1) one30 = G;
    }
    printf("     a frame may take %.2f ms at 60 and %.2f at 30 with in-betweens at 0.85 of it, %.2f and %.2f at 1\n", fit60, fit30, one60, one30);
    check(fit30 > fit60 + 0.4 && fit30 < fit60 + 0.7 && fabs(one30 - one60) < 0.03, "at 30 a frame may be a twentieth heavier than at 60, and no heavier where one costs a whole frame");

    // one in-between's GPU time: every third drawn for nothing (the runtime had no image for it), its times read 24 submissions on
    VrIbDrawn d = {0};
    double sum = 0;
    int used = 0, read = 0;
    uint64_t seq = 100;
    bool each = true;
    float one[VR_IB_READ];
    static double took[8000];  // (a submission's time; 0: not an in-between's. The game's own are read and not told)
    for (int f = 0, k = 0; f < 600; f++) {
        // (the frame's five, then every other frame an in-between of two, 6 and 2.5 ms; a slot is read as the submission 24 after it begins)
        int n = 5 + (f % 2 ? 2 : 0);
        for (int i = 0; i < n; i++) {
            uint64_t s = ++seq - 24;
            if (s < 8000 && took[s] > 0) vr_ib_read(&d, s, took[s]);
            if (i >= 5) took[seq] = i == 5 ? 6 : 2.5;
        }
        if (f % 2) vr_ib_drew(&d, seq), used += k++ % 3 != 2;
        vr_ib_upto(&d, seq - 24);
        double ms;
        int got = vr_ib_take(&d, one, &ms);
        read += got, sum += ms;
        for (int i = 0; i < got; i++) each &= fabs(one[i] - 8.5) < 0.01;
    }
    check(read > 290 && each && fabs(sum / read - 8.5) < 0.01 && sum / used > 12, "its time by the ones it is the time of: 8.5 ms each (by the ones used: over 12)");
    VrIbDrawn full = {0};
    double ms;
    for (uint64_t i = 1; i <= 200; i++) vr_ib_drew(&full, i);
    vr_ib_upto(&full, 200);
    check(full.out == full.in && vr_ib_take(&full, one, &ms) == VR_IB_READ && vr_ib_take(&full, one, &ms) == 0, "more waiting than there is room for: the oldest forgotten");
    full = (VrIbDrawn){0}, vr_ib_drew(&full, 10), vr_ib_drew(&full, 13);
    vr_ib_read(&full, 9, 4), vr_ib_read(&full, 12, 3), vr_ib_upto(&full, 13);
    check(vr_ib_take(&full, one, &ms) == 2 && one[0] == 4 && one[1] == 3, "a last submission without a time of its own: the next one's isn't taken for it");

    // the decision. The session of 2026-12-22: stepped aside in Mabe Village twice, then the player went from 60 to 30 there
    check(vr_ib_window_done(30, 0.5, false) && !vr_ib_window_done(15, 0.5, false) && vr_ib_window_done(15, 0.5, true) && !vr_ib_window_done(11, 0.6, true) &&
          !vr_ib_window_done(27, 0.44, true), "a half second is 30 frames, after a change at 30 FPS 15 of them");
    const double G93 = vr_ib_frame_ms(9.41, 1216, img, 1400);
    VrIb ib = {.hold = 24, .aside_until = 130};
    bool begun = false;
    double tt = 93;
    for (; tt < 101 && !begun; tt += 1) begun = vr_ib_next(&ib, tt, share(G93, 0.85, 3), 0.7, false, 0.95, true, true) != VR_IB_AS_IT_IS;
    check(!begun, "that session's 8 s in the world at 30: what was learned at 60 kept them away");
    ib = (VrIb){.hold = 24, .aside_until = 130, .under = 3}, vr_ib_changed(&ib, 93);
    check(vr_ib_next(&ib, 93.7, share(G93, 0.85, 3), 0.7, false, 0.95, false, true) == VR_IB_BEGIN && ib.made, "decided afresh: made after the first half second");
    ib = (VrIb){.hold = 24, .aside_until = 130}, vr_ib_changed(&ib, 93);
    check(vr_ib_next(&ib, 93.7, share(G93, 1.17, 3), 0.7, false, 0.95, false, true) == VR_IB_AS_IT_IS, "with the in-between's time as it was measured then: still not");
    ib = (VrIb){.made = true, .back_at = 50}, vr_ib_changed(&ib, 93);
    check(vr_ib_next(&ib, 93.7, 1.02, 0.7, false, 0.95, false, true) == VR_IB_ASIDE && ib.hold == 3, "made before the change and over after it: aside after the first half second");
    ib = (VrIb){.made = true, .back_at = 50}, vr_ib_changed(&ib, 93);
    check(vr_ib_next(&ib, 93.7, 0.97, 0.7, false, 0.95, false, true) == VR_IB_AS_IT_IS && ib.made && !ib.fresh, "and fitting after it: they go on");
    k = 0;
    for (double x = 94; ib.made; x += 0.5) vr_ib_next(&ib, x, 1.10, 0.7, false, 0.95, false, true), k++;
    check(k == 2, "from then on the rule as ever: over by a tenth for a second");
    ib = (VrIb){.made = true, .back_at = 50};
    check(vr_ib_next(&ib, 60, 1.02, 0.7, false, 0.85, false, false) == VR_IB_AS_IT_IS && vr_ib_next(&ib, 60.5, 1.02, 0.7, false, 0.85, false, false) == VR_IB_ASIDE,
          "where the clock isn't known: two half seconds over");
    ib.aside_until = 70, k = 0;
    for (double x = 61; !ib.made; x += 0.5, k++) vr_ib_next(&ib, x, 0.8, 0.7, false, 0.85, true, false);
    check(fabs(ib.back_at - 70) < 0.01 && k > 4, "back there with room, not before the wait is over");
    ib.back_at = 70, ib.hold = 3, vr_ib_next(&ib, 71, 1.2, 0.7, false, 0.85, true, false), vr_ib_next(&ib, 72, 1.2, 0.7, false, 0.85, true, false);
    check(!ib.made && ib.hold == 6, "over again right after: twice the wait");

    // the hold at 30 for them
    Held o1 = hold_run(120, 0.85, in_band);
    check(o1.changes == 1 && o1.first <= 2.6, "they fit at 30 only: held after two seconds or so, and it stays");
    o1 = hold_run(120, 0.85, heavy);
    check(o1.changes == 0, "they fit at neither: the game stays at 60");
    o1 = hold_run(120, 1.0, in_band);
    check(o1.changes == 0, "one costs a whole frame: 30 gains nothing, the game stays at 60");
    o1 = hold_run(120, 0.85, then_light);
    check(o1.changes == 2 && o1.at30 > 28 && o1.at30 < 36, "lighter after 30 s: 60 again within a few seconds");
    o1 = hold_run(120, 0.85, then_near);
    check(o1.changes == 1, "a little lighter, no room to spare: it stays at 30");
    o1 = hold_run(120, 0.85, then_heavier);
    check(o1.changes == 2, "too heavy at 30 as well: 60 again, and no way back there");
    o1 = hold_run(600, 0.85, swaps);
    printf("     light and heavy every 5 s in one area: %d changes in ten minutes, at most %d within 20 s\n", o1.changes, o1.in20);
    check(o1.in20 <= 2 && o1.changes <= 24, "there and back at most once in 20 s in one area, and less and less often");
    o1 = hold_run(600, 0.85, walk);
    printf("     back and forth between two areas every 5 s: %d changes in ten minutes, at most %d in one of them within 20 s\n", o1.changes, o1.in20);
    check(o1.in20 <= 2 && o1.changes <= 24, "nor by walking between two areas");

    printf("%s\n", failed ? "FAILED" : "all passed");
    return failed != 0;
}
