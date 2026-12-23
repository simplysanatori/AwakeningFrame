// The VR mode's fit into the GPU's time (runtime/nvn/vr_fit.h): level loads left out, a half second's time from frames
// that are read as short and long in turn, and the eyes' width (down, up, staying down after going up was too much) on simulated scenes.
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

    // one in-between's GPU time: every third drawn for nothing (the runtime had no image for it), its times read 24 submissions on
    VrIbDrawn d = {0};
    double sum = 0;
    int used = 0, read = 0;
    uint64_t seq = 100;
    double times[2000];
    for (int f = 0, k = 0, g = 0; f < 600; f++) {
        seq += 5;
        for (; g < k && d.seq[g % 64] + 24 <= seq && g < (int)d.in; g++) sum += times[g];  // (read)
        read += vr_ib_read(&d, seq - 24);
        if (f % 2) times[k] = 8.5, vr_ib_drew(&d, ++seq), used += k++ % 3 != 2;
    }
    check(fabs(sum / read - 8.5) < 0.01 && sum / used > 12, "its time by the ones it is the time of: 8.5 ms (by the ones used: over 12)");
    VrIbDrawn full = {0};
    for (uint64_t i = 1; i <= 200; i++) vr_ib_drew(&full, i);
    check(vr_ib_read(&full, 200) == 64 && vr_ib_read(&full, 500) == 0, "more waiting than there is room for: the oldest forgotten");

    printf("%s\n", failed ? "FAILED" : "all passed");
    return failed != 0;
}
