// Frame pacing (runtime/nvn/pace.c) replayed against simulated frames: no game files, no window.
// Build + run: tools/test_pace.py (prints each case's holds and returns; exits non-zero when a case misbehaves).
// A frame: the game thread works cpu ms (twice that in the game's 30 fps mode: its second world step), the GPU
// takes gpu ms (pipelined: the frame is ready at the later of the two), then it is shown at the next vsync (60 Hz). Held,
// pace.c's own cadence waits out the second vsync. Time is simulated (plat_now_ns / plat_sleep_until_ns), so a case
// of minutes runs in milliseconds.
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/pace.h"

// ---- what pace.c reads
#define VSYNC_NS 16666667ull
static uint64_t t_ns = 1000000000ull, cpu_ns, gpu_total_ns;
__thread uint64_t g_blocked_ns, g_rq_wait_ns, g_rq_lock_ns, g_submit_ns, g_gpu_wait_ns, g_present_ns, g_hooks_ns;
volatile uint64_t g_vsync_count, g_vsync_ns, g_vsync_game_from;
uint64_t pace_test_game_mgr;
static uint8_t game_mgr[0x500];
static uint64_t zone;
// The game's 60 Hz vsyncs: evenly 16.67 ms apart, or (hz90) the VR mode's at 90 Hz, two of every three refreshes
// (11.1 and 22.2 ms apart); (slip) every slip-th vsync and all after it a 120 Hz refresh later: one the display missed.
// vsync_count: the latest at or before t; vsync_time: when vsync k comes.
static bool hz90;
static uint64_t slip;
#define REFRESH90_NS 11111111ull
static uint64_t vsync_time(uint64_t k) {
    return hz90 ? (k / 2 * 3 + k % 2) * REFRESH90_NS : k * VSYNC_NS + (slip ? k / slip * (VSYNC_NS / 2) : 0);
}
static uint64_t vsync_count(uint64_t t) {
    if (!hz90 && !slip) return t / VSYNC_NS;
    if (!hz90) {
        uint64_t k = t / VSYNC_NS;
        while (k && vsync_time(k) > t) k--;
        return k;
    }
    uint64_t r = t / REFRESH90_NS;
    return r / 3 * 2 + (r % 3 ? 1 : 0);
}
static void vsyncs(void) { g_vsync_count = vsync_count(t_ns), g_vsync_ns = vsync_time(g_vsync_count); }
// The game's own wait for its vsync event after its work (ending at t): the next vsync that signals it (vi.c: none
// before g_vsync_game_from while that is at most two on)
static uint64_t game_vsync_after(uint64_t t) {
    uint64_t k = vsync_count(t) + 1, from = g_vsync_game_from;
    while (k < from && from - k <= 2) k++;
    return k;
}
uint64_t plat_now_ns(void) { return t_ns; }
void plat_sleep_until_ns(uint64_t t) { if (t > t_ns) t_ns = t; vsyncs(); }
uint64_t plat_thread_cpu_ns(void) { return cpu_ns; }
static uint64_t render_cpu_ns;  // (render20_dyn: the render thread's CPU time; 0: no render thread)
uint64_t rq_render_cpu_ns(void) { return render_cpu_ns; }
int64_t pace_gpu_ns(void) { return (int64_t)gpu_total_ns; }
int game_in_play(void) { return 1; }
bool world_on_screen(void) { return true; }
static const char *level = "Field";
const char *game_level_name(void) { return level; }
uint64_t game_camera_zone(void) { return zone; }
void slow_frame_present(uint64_t now, uint64_t gcpu) { (void)now, (void)gcpu; }
// Dynamic resolution's state for pace.c "Resolution first" (output_scale.c): 0 off, 1 at its floor, 2 above it. The
// case sets it (0 unless it says: a fixed resolution)
static int dyn_state;
int output_scale_dynamic_state(void) { return dyn_state; }

// ---- cases
// cpu: the game thread's CPU time; wait: its waits that count as busy (for the render thread, the GPU's previous
// frame: the play log's machine was ~13 ms busy a frame with 3-6 ms of CPU); stall: a one-off busy stall (ms);
// fence: a wait for a GPU behind by more than a frame (busy, in the game's own 30 fps mode too; not while held)
typedef struct { double cpu, gpu, stall, wait, fence; } Frame;
typedef struct {
    const char *name;
    double secs;
    void (*frame)(double t, int n, Frame *f);  // this frame's work (t: seconds in, n: frame number)
    int (*check)(int holds, int backs, double held_s, double last_change_t, bool held_end, double secs);
    double vr_ms;  // the VR mode's 60 fps game frame (pace_xr_frame_ms: 16.67 for the 60 fps test at 90 Hz); 0: not VR
    int vr_lock;   // the VR mode's lock at the start (pace_xr_lock: 30 at 90 Hz)
} Case;

static uint64_t rng = 9;
static double noise(double amp) { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return ((rng >> 33) / (double)(1ull << 31) * 2 - 1) * amp; }

// The play log's machine (M3 Max at 5120x1440, MetalFX): game CPU 3-6 ms, GPU 10-13 ms a frame. Every ~6 s a
// hitch, then frames shown a vsync late in a burst (the GPU catching up): a door jump (signalled, 165 ms frame),
// a save commit (signalled, no long frame), a ~1 s texture hash stall, a 50 ms stall nothing signals (an item
// spawn somewhere else, a shader), and a resolution step.
static int burst_left;
static void user_hitches(double t, int n, Frame *f) {
    f->cpu = 4.5 + noise(1.5), f->gpu = 11.5 + noise(1.5), f->stall = 0, f->wait = 8.5;
    static int last_k = -1;
    int k = (int)(t / 6.0);
    if (t > 3 && k != last_k) {
        last_k = k;
        switch (k % 5) {
        case 0: pace_hitch("a door jump"); f->stall = 165; break;
        case 1: pace_hitch("a save commit"); break;
        case 2: f->stall = 1000; break;  // (texture hashes: a 1 s frame, itself a hitch)
        case 3: f->stall = 50; break;    // (nothing signals it: only the spread rule keeps it out)
        case 4: pace_hitch("a render scale change"); break;
        }
        burst_left = 14;
    }
    if (burst_left > 0) burst_left--, f->gpu = 24 + noise(4);
}
// The same machine held at 30 by a real heavy stretch first (GPU 20 ms for 4 s), then the 10-13 ms of the log:
// back to 60 (the old 10 ms limit kept it at 30 here).
static void user_release(double t, int n, Frame *f) {
    f->cpu = 4.5 + noise(1.5), f->stall = 0, f->wait = 8.5;
    f->gpu = t < 4 ? 20 + noise(1) : 12 + noise(1);
    zone = t < 4 ? 1 : 2;
}
// #310: a GPU-bound machine at 20 ms a frame (shown late every frame, short busy time): held, and stays held.
static void gpu20(double t, int n, Frame *f) { f->cpu = 4 + noise(1), f->gpu = 20 + noise(1), f->stall = 0; }
// The same with hitches every 2 s (door jumps, saves): still held.
static void gpu20_hitches(double t, int n, Frame *f) {
    gpu20(t, n, f);
    static int last_k = -1;
    int k = (int)(t / 2.0);
    if (k != last_k) last_k = k, pace_hitch(k & 1 ? "a save commit" : "a door jump"), f->stall = k % 3 ? 0 : 150;
}
// #40: a CPU-bound machine at 20 ms busy a frame: held, and stays held.
static void cpu20(double t, int n, Frame *f) { f->cpu = 20 + noise(2), f->gpu = 8 + noise(1), f->stall = 0; }
// A machine at the edge: GPU 12 ms in quiet areas, 18 ms in heavy ones, 8 s each. May try 60 once, then must
// settle at 30 (backing off: the 10 ms limit) without flipping.
static void edge(double t, int n, Frame *f) {
    int heavy = (int)(t / 8.0) & 1;
    zone = (uint64_t)(t / 8.0) + 1;
    f->cpu = 4.5 + noise(1), f->gpu = (heavy ? 18 : 12) + noise(1), f->stall = 0, f->wait = 8;
}
// Backoff built up first: held at GPU 20 ms (zone 1), back to 60 at GPU 9 ms (zone 2), held again within 20 s (zone 3:
// backing off, the 10 ms GPU limit). user_res_change: at 25 s the user lowers the resolution (the setting, and the
// render scale change it makes), GPU 11.5 ms after: back at 60 within a few seconds (it stayed at 30 outdoors: 11.5 ms
// is over the backoff's 10 ms). dynres_steps: Dynamic's own steps instead (a render scale change every 2 s, GPU 18 /
// 16 ms), then 11.5 ms from 25 s: the backoff stays - no return within a few seconds as after the user's change, only
// the enough way back's 10 s at 30 (2x) later.
static void backoff_phases(double t, Frame *f) {
    f->cpu = 4.5 + noise(1), f->stall = 0, f->wait = 8;
    f->gpu = (t < 4 ? 20 : t < 10 ? 9 : 20) + noise(1);
    zone = t < 4 ? 1 : t < 10 ? 2 : 3;
}
static void user_res_change(double t, int n, Frame *f) {
    backoff_phases(t, f);
    static bool done;
    if (t >= 25 && !done) done = true, pace_settings_changed("resolution"), pace_hitch("a render scale change"), f->stall = 120;
    if (t >= 25) f->gpu = 11.5 + noise(1);
}
static void dynres_steps(double t, int n, Frame *f) {
    backoff_phases(t, f);
    static int last_k = -1;
    int k = (int)(t / 2.0);
    if (t >= 14 && t < 25) {
        if (k != last_k) last_k = k, pace_hitch("a render scale change");
        f->gpu = (k & 1 ? 16 : 18) + noise(1);
    }
    if (t >= 25) f->gpu = 11.5 + noise(1);
}

// An iPad Pro M4 at a fixed full resolution (its log): CPU ~7.5 ms, GPU 11.3 ms, a steady 60 - then two bursts of
// frames shown late a few seconds apart (a heavy field area loading, frame generation's present latency on top): a
// late-frame hold, back on headroom, held again within 20 s (backing off), and GPU 11.3 ms from then on. It stayed at
// 30 for minutes (the backoff's 10 ms GPU limit, which a fixed resolution never reaches): it must get back and stay.
static void ipad_fixed(double t, int n, Frame *f) {
    f->cpu = 5 + noise(1), f->gpu = 11.3 + noise(1), f->stall = 0, f->wait = 8.5;
    bool burst = (t > 3 && t < 4.5) || (t > 14 && t < 15.5);
    if (burst) f->gpu = 20 + noise(2);
}
static int ipad_back(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds == 2 && backs == 2 && !end && lc < 35;  // (back within the backed-off wait, then 60 for the rest)
}
// The same iPad, later in its log: at 60 the GPU takes 11 ms a frame for a few seconds, then 15-16 (the game thread
// waiting for its frames: busy), held by busy time; held at 30 it takes 11.8 ms, under the 15 ms limit, so the clear
// way back - 2 s times a backoff capped at 4x - ended every hold: 60 / 30 every 18 s for 8 minutes. The returns must
// back off (the enough way back: up to 80 s between tries).
static void ipad_busy(double t, int n, Frame *f) {
    static double at_60_since;
    bool held = pace_is_slow();
    if (held) at_60_since = t;
    bool heavy = !held && t - at_60_since > 4;
    f->cpu = 4.5 + noise(1), f->wait = 6, f->stall = 0;
    f->gpu = held ? 11.8 + noise(0.5) : heavy ? 16.5 + noise(1.5) : 11 + noise(1);
    f->fence = heavy ? 13 + noise(3) : 0;
}
static int ipad_backs_off(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return backs <= 4 && end && secs - lc > 30;  // (fewer tries each longer apart; the last hold lasting)
}

// An iPhone 15 Pro (2556x1179, MetalFX, 2026-11-14 log t=57-90): GPU 11.5-13 ms a frame at 60, the game thread ~4 ms. A
// scene moment makes a few frames late (0.4 s at GPU 19 ms), Dynamic steps the render scale down, and the paced GPU's
// clock drops: GPU 30-45 ms a frame for ~2.3 s (frames 50-66 ms, "game 27-39 ms against 13 on time"), then 11.5 again -
// every 12 s here. The second of grace left the last 1.3 s of each fallout in the count (35 of 60 over, median 33) and
// the game was held at 30 for 10 s each time, then a probe for 60 started it over. Must never hold.
static void iphone_fallout(double t, int n, Frame *f) {
    f->cpu = 4 + noise(1), f->gpu = 11.5 + noise(1), f->stall = 0, f->wait = 8.5;
    double k = fmod(t, 12.0);
    if (t > 3 && k < 0.4) f->gpu = 19 + noise(1);
    else if (t > 3 && k < 2.7) {
        static int last_k = -1;
        int kk = (int)(t / 12.0);
        if (kk != last_k) last_k = kk, pace_hitch("a render scale change");
        f->gpu = 38 + noise(7);
    }
}
// A GPU that doesn't fit 60 at any factor (25 ms a frame): Dynamic steps the render scale down every second from the
// start to its floor (six steps), each a render scale change. The grace after a change lasts while frames are late,
// but not for good: held within a few seconds of the last step, and for the rest.
static void overload_steps(double t, int n, Frame *f) {
    f->cpu = 4 + noise(1), f->gpu = 25 + noise(1), f->stall = 0, f->wait = 8.5;
    static int last_k = -1;
    int k = (int)t;
    if (t < 6 && k != last_k) last_k = k, pace_hitch("a render scale change");
}
static int held_soon(int holds, int backs, double held_s, double lc, bool end, double secs) {
    // (the last step at 5 s: held by 12 s, for the rest - but for one try at 60 its CPU headroom gets, a few seconds)
    return holds <= 2 && backs <= 1 && end && held_s > secs - 15;
}

// A render scale change every 4.5 s at Dynamic's floor: frames on time for 1.5 s after it (settled), then GPU 20 ms to
// the next. The settled grace stayed open to 4 s for any late frame after it (the iPhone log: one change "left out"
// eight times), so 2.5 s of each heavy stretch were left out and the rest too bunched to hold. Settled is over: held.
static void settle_then_heavy(double t, int n, Frame *f) {
    static int last_k = -1;
    int k = (int)(t / 4.5);
    double in = t - k * 4.5;
    if (k != last_k) last_k = k, pace_hitch("a render scale change");
    f->cpu = 4 + noise(1), f->stall = 0, f->wait = 8.5, f->gpu = in < 1.5 ? 11 + noise(1) : 20 + noise(1);
    dyn_state = 1;
}
static int held_any(int holds, int backs, double held_s, double lc, bool end, double secs) { return holds >= 1 && end; }

// Resolution first (pace.c): with Dynamic resolution on and above its floor, the GPU's late frames are Dynamic's to fix -
// never held, however late (Dynamic steps down meanwhile; here the GPU stays at 20 ms to show the pacer leaves it alone)
static void gpu20_dyn(double t, int n, Frame *f) { gpu20(t, n, f), dyn_state = 2; }
// ... at its floor (the Minimum resolution: nothing lower) and still 20 ms: held, as with Dynamic off
static void gpu20_dyn_floor(double t, int n, Frame *f) { gpu20(t, n, f), dyn_state = 1; }
// ... reaching its floor 5 s in (its steps took the factor down meanwhile): held within a second or two of that
static void gpu20_dyn_reaches_floor(double t, int n, Frame *f) { gpu20(t, n, f), dyn_state = t < 5 ? 2 : 1; }
static int held_at_floor(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds <= 2 && backs <= 1 && end && held_s <= secs - 5 && held_s > secs - 11;  // (held at 5-8 s, one try)
}
// The CPU the limit (the game thread 20 ms a frame) with Dynamic above its floor: held at any factor - no resolution
// helps the CPU. By CPU time, not busy time:
static void cpu20_dyn(double t, int n, Frame *f) { cpu20(t, n, f), dyn_state = 2; }
// ... the game thread busy because it waits on a GPU a frame behind (the iPad's busy frames: fence 13 ms, CPU 4.5):
// the GPU's, left to Dynamic
static void gpu_fence_dyn(double t, int n, Frame *f) {
    f->cpu = 4.5 + noise(1), f->wait = 6, f->stall = 0, f->gpu = 16.5 + noise(1.5), f->fence = 13 + noise(3);
    dyn_state = 2;
}
// The render thread the limit (its CPU 20 ms a frame, the game thread 4): held at any factor
static void render20_dyn(double t, int n, Frame *f) {
    f->cpu = 4 + noise(1), f->gpu = 8 + noise(1), f->stall = 0, f->wait = 16;  // (waiting for the render thread: busy)
    render_cpu_ns += (uint64_t)((20 + noise(1)) * 1e6);
    dyn_state = 2;
}

// #811: a Radeon 760M (integrated, 2560x1440) entering a dungeon: GPU ~14.5 ms a frame at 60, but its frames stay heavy
// (22 ms) for 2.5 s after the level load - past the second of grace - and the game is held. Held at 30 the GPU clocks
// down and reads 23 ms a frame, over the limit for good: it stayed at 30 until a restart (which ran the same dungeon at
// 60). It must try 60 and stay there.
static void igpu_downclock(double t, int n, Frame *f) {
    static bool loaded;
    if (t >= 3 && !loaded) loaded = true, pace_hitch("a level load"), f->stall = 120;
    bool load_tail = t >= 3 && t < 5.5;
    f->cpu = 2 + noise(0.5), f->wait = 6, f->stall = f->stall > 0 ? f->stall : 0;
    f->gpu = pace_is_slow() ? 23 + noise(1) : load_tail ? 22 + noise(1) : 14.5 + noise(1);
    zone = t < 3 ? 1 : 2;
}
static int igpu_back(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds == 1 && backs == 1 && !end && lc < 20;  // (held after the load, back within ~10 s of clear CPU)
}
// ... and one that doesn't fit 60 at full clock either (GPU 19 ms a frame at 60, 26 at 30): the tries at 60 fail and
// back off - few of them, further apart each time - and it ends held.
static void igpu_downclock_heavy(double t, int n, Frame *f) {
    f->cpu = 2 + noise(0.5), f->wait = 6, f->stall = 0;
    f->gpu = pace_is_slow() ? 26 + noise(1) : 19 + noise(1);
}
static int igpu_tries_back_off(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return backs >= 1 && backs <= 3 && end && held_s > secs - 12;
}
// ... the heavy one in a cave for 40 s (its tries back off), then out to the field, which fits 60 at full clock (14.5
// ms, 23 held; its load's tail holds it): the cave's backoff doesn't carry over - the field's try comes after 10 s
static void igpu_cave_then_field(double t, int n, Frame *f) {
    static bool out;
    if (t >= 40 && !out) out = true, pace_hitch("a level load"), f->stall = 120;
    level = t < 40 ? "Cave" : "Field", zone = t < 40 ? 1 : 2;
    f->cpu = 2 + noise(0.5), f->wait = 6, f->stall = f->stall > 0 ? f->stall : 0;
    f->gpu = t < 40 ? (pace_is_slow() ? 26 : 19) + noise(1) : (pace_is_slow() ? 23 : t < 42.5 ? 22 : 14.5) + noise(1);
}
static int igpu_field_back_soon(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return backs >= 2 && !end && lc > 40 && lc < 55;
}

// Fits 60 with no hitches: never held.
static void steady(double t, int n, Frame *f) { f->cpu = 5 + noise(1), f->gpu = 11 + noise(1.5), f->stall = 0, f->wait = 8; }

static int never_held(int holds, int backs, double held_s, double lc, bool end, double secs) { return holds == 0; }
// (held within a few seconds and for the rest. Held for the GPU's time with CPU headroom: one try at 60 after 10 s,
// whose frames show the GPU over at 60 as at 30 - no other try in that scene - pace.c "A GPU time read at 30")
static int held_after(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds <= 2 && backs <= 1 && end && held_s > secs - 8;
}
static int released(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds == 1 && backs == 1 && !end && lc < 12;
}
static int settles(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds <= 2 && backs <= 1 && end && lc < secs / 2;  // (at most one try at 60, then 30 for good)
}

// ---- the VR mode (runtime/xr: pace_xr_lock, pace_xr_frame_ms). The game's vsync is 60 Hz there too (two refreshes at
// 120 Hz), and with the CPU / GPU overlap the game thread hardly waits for the GPU (wait 2 ms). vr_switch: the display's
// rate changes at sw seconds from 90 Hz (the lock at 30, no 60 fps frame) to 120 Hz (16.67 ms, the pacer's choice), as
// xr_loop.c tells the pacer; vr_sw_t / vr_back_t: when it did and when the game was first at 60 after (the game's own
// hold, the lock's or the pacer's: -1 not yet), vr_reheld_s: the game's time at 30 after that.
static double vr_sw_t = -1, vr_back_t = -1, vr_reheld_s;
static void vr_switch(double t, double sw) {
    static bool done;
    if (t >= sw && !done) done = true, vr_sw_t = t, pace_xr_lock(0), pace_xr_frame_ms(2e3 / 120);
}
// Session 2026-11-18 04:07 on the Frame: 90 Hz (the game held at 30 for good) for 30 s with GPU 10-12 ms and late
// frames now and then, then the display at 120 Hz. Its 33 ms frames counted as late, holds came and went under the lock
// and backed off (8x there); at 120 Hz the hold then waited for the backed-off clear or enough way back (8 s / 20 s
// here). At 120 Hz the game must be at 60 within a second or two and stay there (GPU 11 ms: 60 fits).
static void vr_90_to_120(double t, int n, Frame *f) {
    f->cpu = 4.5 + noise(1), f->gpu = 11 + noise(1), f->stall = 0, f->wait = 2;
    if ((int)(t * 10) % 70 == 0) f->stall = 30;  // (a 30 ms stall every 7 s: a few frames late)
    vr_switch(t, 30);
}
static int vr_at_60_soon(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return !end && vr_back_t >= 0 && vr_back_t - vr_sw_t < 1.5 && vr_reheld_s < 0.5;
}
// The 90 Hz lock's 33 ms frames are the lock's, not late: no hold, no backoff while locked (60 s, GPU 11 ms)
static void vr_locked(double t, int n, Frame *f) { f->cpu = 4.5 + noise(1), f->gpu = 11 + noise(1), f->stall = 0, f->wait = 2; }
// A hold at 120 Hz that backs off (GPU 20 ms, then 11 ms: back at 60, then 20 ms again within 20 s), then GPU 12 ms -
// under the backed-off limit (84% of 16.67: 14.0 ms): back at 60, within the clear way's wait (2x: 4 s at 30)
static void vr_backoff_release(double t, int n, Frame *f) {
    f->cpu = 4.5 + noise(1), f->stall = 0, f->wait = 2;
    f->gpu = (t < 4 ? 20 : t < 10 ? 11 : t < 16 ? 20 : 12) + noise(1);
    zone = t < 4 ? 1 : t < 10 ? 2 : t < 16 ? 3 : 4;
}
static int vr_backoff_back(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds == 2 && backs == 2 && !end && lc >= 16 && lc < 22;
}
// A real overload at 120 Hz after the 90 Hz lock (GPU 17 ms: over the 16.67 ms frame): 60 gets its fresh try at the
// switch, then held within a few seconds and for the rest, not 60 / 30 every second
static void vr_overload_after_90(double t, int n, Frame *f) {
    f->cpu = 4.5 + noise(1), f->gpu = 17 + noise(1), f->stall = 0, f->wait = 2;
    vr_switch(t, 20);
}
static int vr_held_once(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds == 1 && backs == 0 && end && lc > 20 && lc < 25;
}

// #811's shape in the VR mode at 120 Hz (a level load's tail holds it, then its GPU reads 23 ms at 30): the pacer's
// try at 60 is the flat pacer's only - in VR the hold ends on PACE_VR_GPU of the game frame alone, so it stays held
// with no try (backs 0)
static void vr_igpu_downclock(double t, int n, Frame *f) {
    static bool loaded;
    if (t >= 3 && !loaded) loaded = true, pace_hitch("a level load"), f->stall = 120;
    bool load_tail = t >= 3 && t < 5.5;
    f->cpu = 2 + noise(0.5), f->wait = 2, f->stall = f->stall > 0 ? f->stall : 0;
    f->gpu = pace_is_slow() ? 23 + noise(1) : load_tail ? 22 + noise(1) : 14 + noise(0.5);
    zone = t < 3 ? 1 : 2;
}
static int vr_no_try(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds == 1 && backs == 0 && end;
}

// The in-between frames' hold (pace_xr_ib_hold) from 10 s to 30 s: the game at 30 for just that time, back at 60 within half a second,
// and its 33 ms frames start no hold of the pacer's. The other: a hold of the pacer's own (GPU 20 ms from 3 s on) goes on after it
static double ib_30_s, ib_60_s;  // (the game's time at 30 out of it, and at 60 in it)
static void vr_ib(double t) {
    static double last;
    static bool held;
    if (t >= 10 && t < 30 && !held) held = true, pace_xr_ib_hold(true);
    if (t >= 30 && held) held = false, pace_xr_ib_hold(false);
    if (game_mgr[0x4e2] != pace_held_30()) ib_30_s = 1e9;
    if (pace_held_30() && !held) ib_30_s += t - last;
    if (!pace_held_30() && held) ib_60_s += t - last;
    last = t;
}
static void vr_ib_hold(double t, int n, Frame *f) { vr_locked(t, n, f), vr_ib(t); }
static int vr_ib_held(int holds, int backs, double held_s, double lc, bool end, double secs) { return !holds && ib_30_s < 0.5 && ib_60_s < 0.5; }
static void vr_ib_over_hold(double t, int n, Frame *f) { f->cpu = 4.5 + noise(1), f->gpu = (t < 3 ? 11 : 20) + noise(1), f->stall = 0, f->wait = 2, vr_ib(t); }
static int vr_ib_hold_on(int holds, int backs, double held_s, double lc, bool end, double secs) { return holds == 1 && !backs && end && lc < 6; }

// a step of the world fits 60, two don't: one frame late (a stall every 10 s) and the game's 30 fps mode went on by itself
static double own30_s;
static void two_steps_over(double t, int n, Frame *f) { f->cpu = 9.5 + noise(0.5), f->gpu = 12 + noise(0.5), f->stall = n % 600 == 599 ? 20 : 0, f->wait = 0; }
static int own30_let_go(int holds, int backs, double held_s, double lc, bool end, double secs) { return !holds && own30_s < 1; }
static int res_released(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds == 2 && backs == 2 && !end && lc >= 25 && lc < 28;  // (back at 60 within a few seconds of the change)
}
static int backoff_kept(int holds, int backs, double held_s, double lc, bool end, double secs) {
    return holds == 2 && backs == 2 && !end && lc >= 33 && lc < 40;  // (held again; back only after the backed-off wait)
}

static const Case cases[] = {
    {"steady: GPU 11 ms, CPU 5 ms (fits 60)", 60, steady, never_held},
    {"play log hitches: GPU 10-13 ms, door jump / save / texture hash / unsignalled stall / scale step + late bursts",
     120, user_hitches, never_held},
    {"play log release: held by 4 s at GPU 20 ms, then GPU 12 ms", 30, user_release, released},
    {"#310: GPU 20 ms a frame, sustained", 60, gpu20, held_after},
    {"#310 with hitches: GPU 20 ms, a door jump or save every 2 s", 60, gpu20_hitches, held_after},
    {"#40: CPU 20 ms busy a frame, sustained", 60, cpu20, held_after},
    {"edge: GPU 12 ms quiet / 18 ms heavy, 8 s each", 120, edge, settles},
    {"user resolution change: held backing off at GPU 20 ms, then the setting lowered to GPU 11.5 ms", 40, user_res_change,
     res_released},
    {"Dynamic's own steps: held backing off, scale steps at GPU 16-18 ms, then GPU 11.5 ms (backoff kept)", 45,
     dynres_steps, backoff_kept},
    {"iPad at a fixed resolution: late-frame hold, a failed return (backing off), then GPU 11.3 ms for good", 60,
     ipad_fixed, ipad_back},
    {"iPad at a fixed resolution, busy-frame holds: GPU 11.8 ms held, 15-16 ms at 60 after a few seconds (must back off)",
     150, ipad_busy, ipad_backs_off},
    {"iPhone: a late moment, Dynamic's step down, the paced GPU's fallout (GPU 30-45 ms for 2.3 s) every 12 s", 60,
     iphone_fallout, never_held},
    {"a GPU at 25 ms a frame, Dynamic stepping to its floor (a scale change a second for 6 s): held soon after, for good",
     40, overload_steps, held_soon},
    {"a scale change every 4.5 s, settled for 1.5 s then GPU 20 ms (at the floor): the settled grace stays over, held",
     40, settle_then_heavy, held_any},
    {"resolution first: GPU 20 ms, Dynamic above its floor: left to Dynamic, never held", 60, gpu20_dyn, never_held},
    {"resolution first: GPU 20 ms, Dynamic at its floor: held", 60, gpu20_dyn_floor, held_after},
    {"resolution first: GPU 20 ms, Dynamic reaches its floor at 5 s: held then", 60, gpu20_dyn_reaches_floor, held_at_floor},
    {"resolution first: the game thread 20 ms of CPU, Dynamic above its floor: held (the CPU's)", 60, cpu20_dyn, held_after},
    {"resolution first: the game thread busy waiting on the GPU (fence 13 ms, CPU 4.5), Dynamic above its floor: never held",
     60, gpu_fence_dyn, never_held},
    {"resolution first: the render thread 20 ms of CPU, Dynamic above its floor: held (the CPU's)", 60, render20_dyn, held_after},
    // LARECOMP_XR_FPS=60 at 90 Hz: the pacer chooses with the VR GPU limit of a 16.67 ms frame (15.0 ms; 0.90 of it)
    {"VR 60 fps test at 90 Hz: held at GPU 20 ms, then GPU 12 ms (VR limits, 16.67 ms game frame)", 30, user_release, released,
     1e3 / 60},
    {"VR 60 fps test at 90 Hz: GPU 11 ms, CPU 5 ms (fits 60)", 60, steady, never_held, 1e3 / 60},
    {"VR 90 Hz (held at 30) for 30 s, then 120 Hz with GPU 11 ms: at 60 within a second or two", 60, vr_90_to_120,
     vr_at_60_soon, 0, 30},
    {"VR 90 Hz held at 30, GPU 11 ms: the lock's 33 ms frames start no hold", 60, vr_locked, never_held, 0, 30},
    {"VR 120 Hz: a hold backing off (GPU 20 / 11 / 20 ms), then GPU 12 ms (under 14.0): back at 60", 40, vr_backoff_release,
     vr_backoff_back, 2e3 / 120},
    {"VR 90 Hz, then 120 Hz with GPU 17 ms (over the frame): held soon after the switch, for good", 60,
     vr_overload_after_90, vr_held_once, 0, 30},
    {"VR 120 Hz, #811's shape (held by a load's tail, GPU 23 ms at 30): no try at 60 in VR, stays held", 60,
     vr_igpu_downclock, vr_no_try, 2e3 / 120},
    {"VR 60 fps test at 90 Hz, GPU 11 ms: held at 30 for the in-between frames from 10 s to 30 s, no other hold", 60, vr_ib_hold,
     vr_ib_held, 1e3 / 60},
    {"VR 60 fps test at 90 Hz, GPU 20 ms: the pacer's own hold goes on after the in-between frames'", 60, vr_ib_over_hold,
     vr_ib_hold_on, 1e3 / 60},
    {"VR 120 Hz, the world's step 10 ms, GPU 12 ms, a stall every 10 s: the game's own 30 fps mode doesn't go on", 60, two_steps_over,
     own30_let_go, 2e3 / 120},
    {"#811: integrated GPU 14.5 ms at 60, held by a level load's tail, reads 23 ms at 30 (clocked down): tries 60, stays",
     40, igpu_downclock, igpu_back},
    {"#811: integrated GPU 19 ms at 60, 26 ms at 30: its tries at 60 fail and back off, ends held", 120,
     igpu_downclock_heavy, igpu_tries_back_off},
    {"#811: that GPU in a cave for 40 s (tries fail, backing off), then a field that fits 60: back at 60 soon", 90,
     igpu_cave_then_field, igpu_field_back_soon},
};

static int run(const Case *c) {
    own30_s = 0;
    memset(game_mgr, 0, sizeof game_mgr);
    game_mgr[0x4e3] = 1;  // (the game allows its 30 fps mode)
    pace_test_game_mgr = (uint64_t)(uintptr_t)game_mgr;
    rng = 9, zone = 0, level = "Field";
    pace_xr_lock(c->vr_lock);
    pace_xr_frame_ms(c->vr_ms);
    vr_sw_t = vr_back_t = -1, vr_reheld_s = 0;
    vsyncs();
    int holds = 0, backs = 0, n = 0;
    double start = t_ns / 1e9, held_since = -1, held_s = 0, last_change = 0;
    bool was = false, game30 = false;
    uint64_t last_shown = t_ns;
    printf("%s\n ", c->name);
    while (t_ns / 1e9 - start < c->secs) {
        double t = t_ns / 1e9 - start;
        Frame f = {0};
        c->frame(t, n++, &f);
        bool held = game_mgr[0x4e2] != 0;
        // (held, or the game's own 30 fps mode after a frame that missed a vsync: its second world step)
        double cpu = f.cpu * (held || game30 ? 2 : 1) + f.stall;
        uint64_t t0 = t_ns;
        cpu_ns += (uint64_t)(cpu * 1e6);
        if (!held && !game30) cpu += f.wait;  // (at 30 the GPU's last frame is long done: logged held, 3-6 ms busy)
        if (!held) cpu += f.fence;
        t_ns += (uint64_t)(cpu * 1e6);
        uint64_t ready = t0 + (uint64_t)((f.gpu > cpu ? f.gpu : cpu) * 1e6);
        gpu_total_ns += (uint64_t)(f.gpu * 1e6);
        uint64_t shown = vsync_time(game_vsync_after(ready));  // (the next vsync: waited for idle)
        g_blocked_ns += shown - t_ns;
        game30 = shown - last_shown > VSYNC_NS + VSYNC_NS / 2 && game_mgr[0x4e3];  // (its most: 0, no 30 fps mode)
        if (game30) own30_s += (shown - t0) / 1e9;
        t_ns = last_shown = shown;
        vsyncs();
        pace_frame();
        if (vr_sw_t >= 0 && t >= vr_sw_t) {  // (the VR cases: the game's own state after the display's change)
            bool game_held = game_mgr[0x4e2] != 0;
            if (!game_held && vr_back_t < 0) vr_back_t = t;
            if (game_held && vr_back_t >= 0) vr_reheld_s += (t_ns - t0) / 1e9;
        }
        bool now_held = pace_is_slow();
        if (now_held != was) {
            printf(" %s at %.1fs", now_held ? "held" : "back", t), last_change = t;
            if (now_held) holds++, held_since = t;
            else backs++, held_s += t - held_since;
            was = now_held;
        }
    }
    if (was) held_s += c->secs - held_since;
    int ok = c->check(holds, backs, held_s, last_change, was, c->secs);
    printf("%s\n  %s: %d hold%s, %d return%s to 60, %.0f s held of %.0f\n", holds + backs ? "" : " (no change)",
           ok ? "ok" : "FAILED", holds, holds == 1 ? "" : "s", backs, backs == 1 ? "" : "s", held_s, c->secs);
    return ok;
}

// ---- the VR mode's held 30 fps cadence (pace.c vr_cadence): the game thread works its frame (busy ms, plus idle ms
// of waits inside the work that its busy time doesn't count), waits for its vsync event and presents; held by the
// lock (LARECOMP_XR_FPS=30 at 120 Hz, and 90 Hz). A frame of two vsyncs' work or less must come 33.3 ms after the one
// before (none 50, none 16.7); over that it may take three. Counted after the first 10 s (the hold's first 4 s take the
// whole two vsyncs: its work isn't known yet). Printed too: the frames' start-to-present time on average, the latency
// the start adds to the game's input (16.4 ms: the late start, a vsync after the present, as before; 33.3: at it).
typedef struct {
    const char *name;
    double busy;           // the game thread's busy ms a frame (0: varied, below)
    double (*varied)(int n);
    double idle;           // ms of waits inside the work (blocked, not busy)
    bool hz90;
    double max_late;       // (the share of frames that may come late: over two vsyncs, a step up)
    double phase;          // (ms: when the first frame starts - 22.2 at 90 Hz: presents at the second vsync of three refreshes)
    double render;         // the render thread's ms after a present: a frame started sooner waits for it (busy)
    double max_lat;        // (the most start-to-present on average: a light load back to the late start; 0: any)
    int slip;              // (every slip-th vsync a refresh late, and those after it: 41.7 ms across it is on time)
} Cadence;
static double mixed13_17(int n) { return n % 10 == 9 ? 17 : 13; }
// A step up in load: 8 ms for 15 s (late starts), then 17 ms (450 frames at 30): the first frame over is late, then early
static double step8_17(int n) { return n < 450 ? 8 : 17; }
// The Steam Frame at Mabe Village (2026-11-18, the 30 hold, the re-shown refreshes on: busy 13.9 ms on average, the
// 50 ms frames' 14.3-16+): 12-15.5 ms, every 25th 16.5-17.5
static double frame_like(int n) {
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    double u = (rng >> 11) / (double)(1ull << 53);
    return n % 25 == 24 ? 16.5 + u : 12 + 3.5 * u;
}
static const Cadence cadences[] = {
    {"VR 30 hold at 120 Hz", 5}, {"VR 30 hold at 120 Hz", 12}, {"VR 30 hold at 120 Hz", 16}, {"VR 30 hold at 120 Hz", 17},
    {"VR 30 hold at 120 Hz", 20}, {"VR 30 hold at 120 Hz", 25}, {"VR 30 hold at 120 Hz", 30},
    {"VR 30 hold at 120 Hz, over two vsyncs (may take three)", 34, NULL, 0, false, 1},
    {"VR 30 hold at 120 Hz, 13 ms with every 10th 17 ms", 0, mixed13_17},
    {"VR 30 hold at 120 Hz, the Frame at Mabe (12-15.5 ms, every 25th 16.5-17.5)", 0, frame_like},
    {"VR 30 hold at 120 Hz, the Frame at Mabe with 2 ms of waits inside the work", 0, frame_like, 2},
    {"VR 30 hold at 120 Hz, 8 ms for 15 s then 17 ms (a step up: one frame late at most)", 0, step8_17, 0, false, 0.002},
    {"VR 30 hold at 120 Hz, 8 ms with the render thread 10 ms after a present (the late start: its wait left out)", 8,
     NULL, 0, false, 0, 0, 10, 17},
    {"VR 30 hold at 120 Hz, 6 ms and 5 ms of waits, a refresh missed every 3 s (the late start's window kept)", 6, NULL,
     5, false, 0, 0, 0, 0, 181},
    {"VR 90 Hz (held at 30)", 12, NULL, 0, true}, {"VR 90 Hz (held at 30), the other phase (S + 1 22.2 ms after S: the late start leaves 10.9 ms)", 12, NULL, 0, true, 0, 22.2},
    {"VR 90 Hz (held at 30)", 20, NULL, 0, true},
    {"VR 90 Hz (held at 30)", 30, NULL, 0, true}, {"VR 90 Hz (held at 30), the Frame at Mabe", 0, frame_like, 0, true},
};
static int run_cadence(const Cadence *c) {
    memset(game_mgr, 0, sizeof game_mgr);
    game_mgr[0x4e3] = 1;
    pace_test_game_mgr = (uint64_t)(uintptr_t)game_mgr;
    hz90 = c->hz90, slip = (uint64_t)c->slip, rng = 9;
    t_ns += (uint64_t)(c->phase * 1e6);
    pace_xr_lock(30);
    pace_xr_frame_ms(0);
    vsyncs();
    uint64_t last = 0, start0 = t_ns;
    int n33 = 0, n50 = 0, n16 = 0, nother = 0, nframes = 0;
    double lat = 0, worst = 0;
    for (int n = 0; t_ns - start0 < 40000000000ull; n++) {
        uint64_t t0 = t_ns;
        double w = c->busy > 0 ? c->busy : c->varied(n);
        double qw = last && c->render > (t0 - last) / 1e6 ? c->render - (t0 - last) / 1e6 : 0;  // (counted busy)
        t_ns += (uint64_t)(qw * 1e6), g_rq_wait_ns += (uint64_t)(qw * 1e6);
        cpu_ns += (uint64_t)(w * 1e6);
        t_ns += (uint64_t)((w + c->idle) * 1e6);
        g_blocked_ns += (uint64_t)(c->idle * 1e6);
        uint64_t shown = vsync_time(game_vsync_after(t_ns));
        g_blocked_ns += shown - t_ns;
        t_ns = shown;
        vsyncs();
        if (last && t0 - start0 > 10000000000ull) {
            double p = (shown - last) / 1e6;
            nframes++, lat += (shown - t0) / 1e6;
            if (fabs(p - 1e3 / 30) < 1 || (slip && fabs(p - 1e3 / 24) < 1)) n33++;
            else if (fabs(p - 50) < 1) n50++;
            else if (p < 25) n16++;
            else nother++;
            if (p > worst) worst = p;
        }
        last = shown;
        pace_frame();
    }
    int ok = n50 + n16 + nother <= c->max_late * nframes && (!c->max_lat || lat / (nframes ? nframes : 1) <= c->max_lat);
    char b[24] = "varied";
    if (c->busy > 0) snprintf(b, sizeof b, "%.0f ms", c->busy);
    printf("%s, busy %s%s:\n  %d frames: %d at 33.3 ms, %d at 50, %d under 25, %d other (the longest %.1f); start to "
           "present %.1f ms on average\n  %s\n", c->name, b, c->idle > 0 ? " (+ waits)" : "", nframes, n33, n50, n16,
           nother, worst, lat / (nframes ? nframes : 1), ok ? "ok" : "FAILED");
    return ok;
}

int main(int argc, char **argv) {
    int ncases = (int)(sizeof cases / sizeof *cases), ncad = (int)(sizeof cadences / sizeof *cadences);
    if (argc < 2) { printf("%d\n", ncases + ncad); return 0; }  // (the runner: each case in its own process - pace.c's state)
    int i = atoi(argv[1]);
    if (i < 0 || i >= ncases + ncad) return 2;
    return (i < ncases ? run(&cases[i]) : run_cadence(&cadences[i - ncases])) ? 0 : 1;
}
