// Overworld streaming (docs/af/STREAM.md): what the Field keeps loaded around Link, and levers to show more of it in
// the VR diorama. Everything here is off unless its LARECOMP_STREAM_* variable is set.
#include "../game_addresses.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../platform.h"
#include "../nvn/pace.h"
#include "../nvn/vr_cull.h"
#include "stream.h"

// LARECOMP_STREAM_BT=<path substring>[:<count>]: the host backtrace (guest functions are f_<addr>) of the first
// <count> (default 4) romfs reads whose path contains the substring (who asks for a field room's files).
void romfs_file_read_hook(const char *path) {
    const char *bt = ENV("LARECOMP_STREAM_BT");
    if (!bt || !path) return;
    static char pat[128];
    static int left = -1;
    if (left < 0) {
        snprintf(pat, sizeof pat, "%s", bt);
        char *c = strchr(pat, ':');
        left = c ? atoi(c + 1) : 4;
        if (c) *c = 0;
    }
    if (left <= 0 || !strstr(path, pat)) return;
    left--;
    LOG("[stream] read %s from:\n", path);
    plat_print_backtrace();
}

// LARECOMP_STREAM_SCAN=<frame>:<v>[/<v>...],<frame>:<v>[/<v>...],... (research): a memory search for the variables that
// follow Link's room. Each '/'-separated column is a track (e.g. room column / row / index); at the first frame every
// aligned u16 and u32 in the game's writable memory holding the track's value is a candidate, at each later frame
// only those still holding that frame's value stay. The survivors (at most 64 per track) are logged after the last
// frame. A host thread watches the present counter, so nothing in the game's own code changes.
#include <pthread.h>
#include <unistd.h>
#ifdef _WIN32  // (a research probe of the Linux builds: on Windows no page reads as resident, so the scan finds nothing)
static int mincore(void *addr, size_t len, unsigned char *vec) { (void)addr, (void)len, (void)vec; return -1; }
#else
#include <sys/mman.h>
#endif

#define SCAN_STEPS 8
#define SCAN_TRACKS 8
static int scan_n, scan_tracks;
static long scan_frame[SCAN_STEPS];
static long scan_val[SCAN_STEPS][SCAN_TRACKS];
typedef struct { uint64_t *a; size_t n, cap; } AddrVec;
static AddrVec scan_c[SCAN_TRACKS][2];  // [track][0: u16, 1: u32]

static void vec_push(AddrVec *v, uint64_t a) {
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 1 << 16;
        v->a = realloc(v->a, v->cap * sizeof *v->a);
    }
    v->a[v->n++] = a;
}

static void scan_first(void) {
    FILE *m = fopen("/proc/self/maps", "r");
    if (!m) return;
    char line[512];
    size_t pages = 0;
    const size_t PG = 4096;
    unsigned char *res = malloc(1 << 20);
    while (fgets(line, sizeof line, m)) {
        unsigned long long lo, hi;
        char perm[8];
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perm) != 3 || perm[0] != 'r' || perm[1] != 'w') continue;
        if (hi <= 0x7000000000ull || lo >= 0x7800000000ull) continue;  // (guest memory only)
        for (uint64_t chunk = lo; chunk < hi; chunk += (1ull << 20) * PG) {  // (resident pages only: mincore)
            uint64_t end = chunk + (1ull << 20) * PG < hi ? chunk + (1ull << 20) * PG : hi;
            if (mincore((void *)(uintptr_t)chunk, end - chunk, res) != 0) continue;
            for (uint64_t pg = chunk; pg < end; pg += PG) {
                if (!(res[(pg - chunk) / PG] & 1)) continue;
                pages++;
                const uint16_t *h = (const uint16_t *)(uintptr_t)pg;
                for (size_t i = 0; i < PG / 2; i++) {
                    uint16_t v16 = h[i];
                    if (v16 > 4096) continue;  // (all the tracked values are small)
                    for (int t = 0; t < scan_tracks; t++) {
                        long want = scan_val[0][t];
                        if (v16 != (uint16_t)want) continue;
                        vec_push(&scan_c[t][0], pg + 2 * i);
                        if (!(i & 1) && h[i + 1] == 0) vec_push(&scan_c[t][1], pg + 2 * i);
                    }
                }
            }
        }
    }
    free(res);
    fclose(m);
    LOG("[stream] scan: %zu resident guest pages searched\n", pages);
}

static void scan_filter(int step) {
    for (int t = 0; t < scan_tracks; t++)
        for (int w = 0; w < 2; w++) {
            AddrVec *v = &scan_c[t][w];
            size_t k = 0;
            for (size_t i = 0; i < v->n; i++) {
                uint64_t a = v->a[i];
                uint32_t x = w ? *(volatile uint32_t *)(uintptr_t)a : *(volatile uint16_t *)(uintptr_t)a;
                if (x == (w ? (uint32_t)scan_val[step][t] : (uint16_t)scan_val[step][t])) v->a[k++] = a;
            }
            v->n = k;
        }
}

static void *scan_thread(void *arg) {
    (void)arg;
    extern uint64_t renderer_present_count(void);
    for (int s = 0; s < scan_n;) {
        if ((long)renderer_present_count() < scan_frame[s]) { usleep(2000); continue; }
        if (s == 0) scan_first(); else scan_filter(s);
        for (int t = 0; t < scan_tracks; t++)
            LOG("[stream] scan step %d (frame %ld) track %d value %ld: %zu u16, %zu u32 candidates\n", s,
                (long)renderer_present_count(), t, scan_val[s][t], scan_c[t][0].n, scan_c[t][1].n);
        s++;
    }
    for (int t = 0; t < scan_tracks; t++)
        for (int w = 0; w < 2; w++)
            for (size_t i = 0; i < scan_c[t][w].n && i < 64; i++)
                LOG("[stream] scan track %d u%d at %#llx\n", t, w ? 32 : 16, (unsigned long long)scan_c[t][w].a[i]);
    return NULL;
}

__attribute__((constructor)) static void scan_init(void) {
    const char *e = getenv("LARECOMP_STREAM_SCAN");
    if (!e) return;
    for (const char *p = e; *p && scan_n < SCAN_STEPS;) {
        scan_frame[scan_n] = strtol(p, (char **)&p, 10);
        int t = 0;
        while (*p == ':' || *p == '/') { p++; if (t < SCAN_TRACKS) scan_val[scan_n][t++] = strtol(p, (char **)&p, 10); }
        if (!scan_n || t < scan_tracks) scan_tracks = t;
        scan_n++;
        while (*p == ',') p++;
    }
    pthread_t th;
    pthread_create(&th, NULL, scan_thread, NULL);
    pthread_detach(th);
}

// LARECOMP_STREAM_PEEK=<hex addr>,<bytes>: log the u16 words of that guest range whenever they change (polled by a host
// thread every millisecond; research: the layout around a LARECOMP_STREAM_SCAN survivor).
static void *peek_thread(void *arg) {
    (void)arg;
    const char *e = getenv("LARECOMP_STREAM_PEEK");
    uint64_t a = strtoull(e, (char **)&e, 16);
    size_t n = *e == ',' ? strtoul(e + 1, NULL, 0) : 32;
    if (n > 256) n = 256;
    n &= ~(size_t)1;
    uint16_t last[128] = {0};
    int first = 1;
    extern uint64_t renderer_present_count(void);
    for (;;) {
        usleep(1000);
        unsigned char vec;
        if (mincore((void *)(uintptr_t)(a & ~4095ull), 4096, &vec) != 0) continue;  // (not mapped yet)
        uint16_t cur[128];
        memcpy(cur, (const void *)(uintptr_t)a, n);
        if (!first && !memcmp(cur, last, n)) continue;
        char line[1200];
        int k = snprintf(line, sizeof line, "[stream] peek f%llu %#llx:", (unsigned long long)renderer_present_count(), (unsigned long long)a);
        for (size_t i = 0; i < n / 2 && k < (int)sizeof line - 8; i++) k += snprintf(line + k, sizeof line - k, " %d", (int16_t)cur[i]);
        LOG("%s\n", line);
        memcpy(last, cur, n);
        first = 0;
    }
    return NULL;
}

__attribute__((constructor)) static void peek_init(void) {
    if (!getenv("LARECOMP_STREAM_PEEK")) return;
    pthread_t th;
    pthread_create(&th, NULL, peek_thread, NULL);
    pthread_detach(th);
}

// ---- how many rooms a level keeps loaded (docs/af/STREAM.md "What picks the rooms")
// Once a frame main+0x85c280 goes over the level's rooms (the level manager's vector at +0x210): it clears each room's
// "wanted" byte (its info's +0xc0), makes the rooms that touch one box and marks them wanted, then marks those that touch
// a second, larger box. Rooms no longer wanted are let go of one by one (main+0x854cd0). Both boxes are centred on the game
// camera's floor point and pushed back inside the level at its edges; their sizes come from a table in the game's read-only
// data, a row of four floats per kind of level: made x, z; kept x, z. The overworld's row (kind 3) is 75, 60, 90, 72 = 5 x 5
// and 6 x 6 rooms of 15 x 12: with the rooms a box only touches, 6 x 6 at the least and 7 x 7 at the most.
#define BOX_ROWS 5
#define FIELD_ROW 3
static const float box_stock[BOX_ROWS][4] = {
    {60, 48, 75, 60}, {45, 24, 75, 60}, {45, 24, 75, 60}, {75, 60, 90, 72}, {750, 600, 750, 600}};

// The game's callbacks for those passes are std::function objects: a slot of each one's vtable (the game's data) holds the
// function. fn takes its place, if the slot holds what is expected (again after a reboot, which loads the data anew).
static bool hook_slot(uint64_t slot, uint64_t expected, const char *name, HostFn fn) {
    if (LD64(slot) != expected) return false;
    ST64(slot, hle_register(name, fn));
    return true;
}
static bool g_awake_hook;  // (actor_set_awake took its place: this game version has the addresses rooms_show calls)

static float *room_boxes(void) {  // the table in guest memory, NULL when it is not what is expected there
    static int ok = -1;
    float *t = (float *)(uintptr_t)GA(LEVEL_ROOM_BOXES);
    if (ok < 0) {
        ok = !memcmp(t, box_stock, sizeof box_stock);
        if (!ok) LOG("[stream] the room table is not where it should be: the rooms kept loaded stay the game's\n");
    }
    return ok ? t : NULL;
}

// More rooms for the Surroundings' Full and for a fade past what the game's own rooms show (docs/af/SCENE.md): 11 x 11 at the
// most where the game has 7 x 7, both boxes two rooms larger on every side. The first grows from the game's own in steps, each
// once every room asked for is loaded: a room that is being loaded can't be dropped again, so asking for all of them at once would leave the near ones waiting behind
// the far ones (a level load, a warp, a slow disk). It starts over from the game's own box after a level load and when
// loading falls behind. Full draws as far as rooms are really loaded about the table, far_reach at the most and never less
// than it did over the game's own rooms. Other modes and the flat game keep the game's boxes.
// LARECOMP_STREAM_ROOMS=0: the game's 7 x 7 and Full as it was; <n>[,<reach>]: n rooms each way from Link's (3: the game's,
// 5: 11 x 11), and how far Full draws at the most, units.
#define FAR_ROOMS 5
#define FAR_STEPS 4
#define FAR_BEHIND 14      // rooms still loading: back to the game's own box
#define FAR_GAP 8          // ticks without a pass over the rooms: a level load, or a pause
#define LEVEL_W 240.0f     // the overworld
#define LEVEL_H 192.0f
static int far_rooms = FAR_ROOMS;
static float far_reach;
static bool far_wide;      // (rooms_apply) the boxes are, or are about to be, larger than the game's

// What the latest pass over the rooms found (rooms_seen): how many it wants that aren't loaded, and how far from the table's
// centre everything is loaded (the square's half-size, as Full's reach is one).
static struct { bool ran, box, moved; int had, rooms, waiting; float at[2], loaded, lo[2], hi[2]; } g_pass;
// The level's rooms at the start of that pass. done: it has been through its loading states once. (A room that comes back
// into view goes through them again to set its enemies and the like up anew; its ground and houses stay.)
typedef struct { uint64_t room, info; bool done, shown; } RoomHad;  // (shown: rooms_show)
static RoomHad g_have[256];
static int g_nhave;
static uint64_t g_level_mgr;

static float box_gap(const float *b, const float at[2]) {  // from a point to a room's box (min, max), the larger axis
    float dx = fmaxf(fmaxf(b[0] - at[0], at[0] - b[4]), 0), dz = fmaxf(fmaxf(b[2] - at[1], at[1] - b[6]), 0);
    return fmaxf(dx, dz);
}

// The game's own callback for each room the first box touches (x1 points at the room's info): makes the room if there is
// none and marks it wanted. Its object holds the level manager.
static void rooms_seen(Cpu *c) {
    uint64_t m = LD64(c->x[0] + 8), in = LD64(c->x[1]);
    if (!g_pass.ran) {  // the pass's first room: the rooms there are
        uint64_t a = LD64(m + 528), z = LD64(m + 536);
        float lo[3], hi[3];
        static RoomHad was[256];
        int nwas = g_nhave;
        memcpy(was, g_have, sizeof was[0] * (size_t)nwas);
        g_level_mgr = m, g_nhave = 0;
        for (; a < z && g_nhave < 256; a += 8) {
            uint64_t r = LD64(a);
            if (!r) continue;
            RoomHad h = {r, LD64(r + 424), LD8(r + 29) >= 4, false};
            for (int i = 0; i < nwas; i++)
                if (was[i].room == r && was[i].info == h.info) h.shown = was[i].shown && h.done, h.done |= was[i].done;
            g_have[g_nhave++] = h;
        }
        memset(&g_pass, 0, sizeof g_pass);
        g_pass.ran = true, g_pass.had = g_nhave, g_pass.loaded = 999, g_pass.lo[0] = g_pass.lo[1] = 999, g_pass.hi[0] = g_pass.hi[1] = -999;
        g_pass.box = vr_cull_core_box(lo, hi);
        if (g_pass.box) g_pass.at[0] = 0.5f * (lo[0] + hi[0]), g_pass.at[1] = 0.5f * (lo[2] + hi[2]);
    }
    const float *b = (const float *)(uintptr_t)(in + 32);
    bool done = false;
    for (int i = 0; i < g_nhave; i++)
        if (g_have[i].info == in) { done = g_have[i].done; break; }
    g_pass.rooms++;
    for (int k = 0; k < 2; k++) g_pass.lo[k] = fminf(g_pass.lo[k], b[2 * k]), g_pass.hi[k] = fmaxf(g_pass.hi[k], b[4 + 2 * k]);
    if (!done) {
        g_pass.waiting++;
        if (g_pass.box) g_pass.loaded = fminf(g_pass.loaded, box_gap(b, g_pass.at));
    }
    dispatch_lookup(GA(LEVEL_ROOM_CREATE))(c);
}

// The pass's result: past the rooms it went over nothing is known to be loaded, but for the overworld's own edges.
static float rooms_loaded(void) {
    if (!g_pass.ran || !g_pass.box || !g_pass.rooms) return 0;
    const float *at = g_pass.at, *lo = g_pass.lo, *hi = g_pass.hi, end[2] = {LEVEL_W, LEVEL_H};
    float d = g_pass.loaded;
    for (int k = 0; k < 2; k++) {
        if (lo[k] > 0.5f) d = fminf(d, at[k] - lo[k]);
        if (hi[k] < end[k] - 0.5f) d = fminf(d, hi[k] - at[k]);
    }
    return fmaxf(d, 0);
}

// How far Low, Full or a set Fade Distance may draw for the game to keep its speed: out while the frame has time left, in
// before it runs out (a frame that no longer fits puts the game in its 30 fps mode, nvn/pace.c). A unit is about 0.2 ms of
// the Steam Frame's GPU. A step of the world counts for more than its time: over 11 ms of CPU frames there came late now and
// then, at 9.5 none did, while 13.4 ms of GPU still fitted. Under FIT_LEAST only the table's own footprint would be left.
// The edge of the world must not go in and out all the time: each time out that had to be taken back within FIT_SOON doubles the
// wait for the next, up to a minute, until a place with time to spare. LARECOMP_STREAM_FIT=0: not limited.
#define FIT_LEAST 24.0f
#define FIT_OUT 0.84  // of the frame's time
#define FIT_IN 0.90
#define FIT_UNIT_MS 0.2
#define FIT_CPU 1.4
#define FIT_LIGHT 0.65
#define FIT_WAIT_NS 4000000000ull
#define FIT_SOON_NS 10000000000ull
#define FIT_ASIDE 20
static float fit_reach(float now_at, float most) {  // (most: as far as anything asks for)
    extern double gpu_clock_scale(void);
    static int on = -1;
    static float r = SCENE_REACH_STOCK, said = SCENE_REACH_STOCK;
    static uint64_t at, wait, out_at, pause = FIT_WAIT_NS;
    if (on < 0) on = !getenv("LARECOMP_STREAM_FIT") || atoi(getenv("LARECOMP_STREAM_FIT")) != 0;
    if (!on) return most;
    static int frames, late;
    frames++;
    uint64_t now = plat_now_ns(), took = now - at;
    if (!g_pass.ran || took < 500000000ull) return r;
    double each = took < 1000000000ull ? took / 1e6 / frames : 0;  // (a frame's length just now; a pause: not known)
    at = now, frames = 0;
    double gpu = pace_gpu_frame_ms() * gpu_clock_scale(), cpu = pace_cpu_frame_ms(), ms = pace_frame_ms();
    // (PC VR) the in-between frames need their time too: without them the picture doubles as the head moves. They take back what is
    // drawn past `keep`, as far as Full and Low went over the game's own rooms; where they don't fit at that either, after ten
    // seconds it is drawn as far as the frame itself has time for
    extern double inbetween_load(bool *made) __attribute__((weak));
    static int aside;  // (half seconds)
    bool made = false;
    const float keep = vr_scene_mode() == VR_SCENE_FULL ? SCENE_REACH_STOCK : SCENE_REACH_LOW;
    double ib = inbetween_load ? inbetween_load(&made) : 0;
    if (made || !(ib > 0)) aside = 0;
    else if (aside < FIT_ASIDE && r <= keep && ib > FIT_IN) aside++;
    if (aside >= FIT_ASIDE) ib = 0;
    // (made, but the game comes late: the render thread's waits aren't in its share)
    late = made && each > 1.05 * ms ? late + 1 : 0;
    if (late >= 2) ib = fmax(ib, 1);
    if (ib > FIT_OUT) most = fminf(most, fmaxf(r, keep));
    double own = fmax(gpu, cpu * FIT_CPU) / ms, load = r > keep ? fmax(own, ib) : own, units = fabs(load - 0.5 * (FIT_OUT + FIT_IN)) * ms / FIT_UNIT_MS;
    if (load < FIT_LIGHT) pause = FIT_WAIT_NS, wait = now < wait ? now : wait;
    if (load > FIT_IN) {
        if (out_at && now - out_at < FIT_SOON_NS && pause < 60000000000ull) pause *= 2;
        out_at = 0, wait = now + pause;
        float least = own > FIT_IN ? FIT_LEAST : keep;
        r = fmaxf(fminf(r, vr_cull_far_reach()) - (float)fmin(fmax(units, 1), gpu < load * ms ? 2 : 6), least);  // (the CPU's follows the rooms, later)
    } else if (load < FIT_OUT && now > wait && !g_pass.waiting && now_at > r - 0.5f && r < most) {
        r += (float)fmin(units, 1.5), out_at = now;
    }
    r = fmaxf(fminf(r, most), FIT_LEAST);
    if (fabsf(r - said) >= 3) LOG("[scene] the frame has time for %.0f units (GPU %.1f ms, CPU %.1f of %.1f, with in-betweens %.0f%%)\n", said = r, gpu, cpu, ms, 100 * ib);
    return r;
}

static void rooms_apply(void) {
    static int on = -1, step, gap;
    static bool wide;
    static float reach = SCENE_REACH_STOCK;
    if (on < 0) {
        const char *e = getenv("LARECOMP_STREAM_ROOMS");
        int n = FAR_ROOMS;
        float r = 0;
        if (e) sscanf(e, "%d,%f", &n, &r);
        on = n > 0, far_rooms = n < 3 ? 3 : n > 7 ? 7 : n;
        far_reach = r >= 10 ? r : 12.0f * far_rooms - 6;  // (the first box's half, north and south: rooms are 12 deep)
    }
    float *t = room_boxes();
    if (!t || !on) return;
    extern int game_level_overworld(void);
    // (with Table Edge on Fade nothing past the fade is wanted, however far Full could go)
    bool full = vr_scene_mode() == VR_SCENE_FULL, fits = vr_cull_far_reach() > 0 && game_level_overworld() == 1;
    float fade = vr_cull_fade_wanted(), most = fmaxf(fade > 0 ? fminf(fade, far_reach) : full ? far_reach : 0, SCENE_REACH_STOCK);
    bool far_ = fits && most > SCENE_REACH_STOCK;
    float fit = fits ? fit_reach(reach, most) : SCENE_REACH_STOCK;
    int top = far_ && fit > SCENE_REACH_STOCK ? (int)ceilf((fit - SCENE_REACH_STOCK) / fmaxf(far_reach - SCENE_REACH_STOCK, 1) * FAR_STEPS) : 0;
    // (a level load's first pass finds no rooms; after a pause they are all still there)
    if (!far_ || (g_pass.ran && gap > FAR_GAP && g_pass.had <= 49)) step = 0, wide = false;
    else if (g_pass.ran && g_pass.waiting > FAR_BEHIND) step = 0;
    else if (g_pass.ran && !g_pass.waiting && step < top) step++, wide = true;
    if (step > top) step = top;
    gap = g_pass.ran ? 0 : gap + 1;
    // (with no pass the game's own sizes stand ready: a level load takes the second box for both)
    float want[4], k = gap > FAR_GAP ? 0 : (float)step / FAR_STEPS;
    memcpy(want, box_stock[FIELD_ROW], sizeof want);
    for (int i = 0; i < 4; i++) {
        float more = 2.0f * (far_rooms - 3) * (i & 1 ? 12 : 15);
        // (the second box, what stays loaded, by what there is time for too: 120 rooms cost the game's step a third more)
        want[i] += i < 2 ? k * more : wide && gap <= FAR_GAP ? (float)top / FAR_STEPS * more : 0;
    }
    if (memcmp(t + 4 * FIELD_ROW, want, sizeof want)) memcpy(t + 4 * FIELD_ROW, want, sizeof want);
    far_wide = far_ && gap <= FAR_GAP;
    // Full's reach follows what is loaded, at once inwards, and what there is time for; 12 units a second either way
    float to = step ? fmaxf(fminf(rooms_loaded(), far_reach), SCENE_REACH_STOCK) : SCENE_REACH_STOCK, by = 12.0f / 30.0f;
    if (!fits) reach = to;
    else if (g_pass.ran) reach = fminf(reach, to), to = fminf(to, fit), reach = to < reach ? fmaxf(to, reach - by) : fminf(to, reach + by);
    vr_scene_set_far(reach, far_reach);
}

// A room the culling frustum touches: the game's callback sets the "in view" byte of its info (x1 points at it). With Full
// drawing farther than before, a room past the reach it had stays out of view for the game (vr_cull_room_awake): asleep, all
// but its scenery (actor_set_awake).
static unsigned view_all, view_kept;  // (LARECOMP_STREAM_ROOMS_LOG)

// A room that was loaded asleep: its actors start with that bit off and nobody calls actor_set_awake for them. Each such
// room is put to sleep once more, as the game does it (a function object on the guest's stack, for each actor of the
// group), so the scenery in it gets its bit.
static void rooms_show(Cpu *c) {
    if (!g_awake_hook) return;
    for (int i = 0; i < g_nhave; i++) {
        uint64_t r = g_have[i].room, g = LD64(r + 440);
        if (!g || LD8(r + 29) != 4) continue;
        if (LD8(g + 320)) { g_have[i].shown = false; continue; }  // (awake: the game's own call comes when it goes to sleep)
        if (g_have[i].shown) continue;
        g_have[i].shown = true;
        uint64_t sp = c->sp, f = (sp - 0x40) & ~15ull;
        ST64(f, GA(ACTOR_SET_AWAKE_VTABLE)), ST64(f + 8, 0), ST64(f + 32, f);
        c->sp = f, c->x[0] = g, c->x[1] = f;
        guest_call(c, GA(ACTOR_GROUP_EACH));
        c->sp = sp;
    }
}

// Outside a level load the game moves one loading room on per frame (the count at 0x7000852d4c), the first in its list
// (nearest first): its files, then its actors, then the next room. That is about as fast as Link walks for the game's own
// strips of 7 rooms, not for more. So with more rooms, FAR_MORE others behind that one move on too, as all of them do in a level
// load. What a room does then is start a read or see whether one is done, make some actors or see whether they are ready.
// (Each of a room's five states has a member function for that: room +0x68 + 0x30 x state, for the object at +0x50.)
#define FAR_MORE 3
static void rooms_move_on(Cpu *c, uint64_t m) {
    static int more = -1;
    if (more < 0) more = getenv("LARECOMP_STREAM_MORE") ? atoi(getenv("LARECOMP_STREAM_MORE")) : FAR_MORE;
    uint64_t room[8];
    int n = 0;
    for (uint64_t a = LD64(m + 528), z = LD64(m + 536); a < z && n < 8 && n <= more; a += 8) {
        uint64_t r = LD64(a);
        if (r && LD8(r + 29) < 4) room[n++] = r;
    }
    for (int i = 1; i < n; i++) {  // (the first is the game's own)
        uint64_t r = room[i], s = LD8(r + 29), fn = LD64(r + 104 + 48 * s), adj = LD64(r + 112 + 48 * s), obj = LD64(r + 80) + (adj >> 1);
        if (LD8(r + 336) >> s & 1) continue;  // (a function object instead: none of a room's)
        if (adj & 1) fn = LD64(LD64(obj) + fn);
        if (!fn) continue;
        c->x[0] = obj;
        guest_call(c, fn);
        ST32(r + 24, LD32(r + 24) + 1);
    }
}

static void room_in_view(Cpu *c) {
    uint64_t in = LD64(c->x[1]);
    const float *b = (const float *)(uintptr_t)(in + 32);
    bool aw = vr_cull_room_awake(b, b + 4);
    view_all++, view_kept += aw;
    if (aw || vr_cull_far_reach() <= SCENE_REACH_STOCK) ST8(in + 193, 1);
    if (far_wide && g_pass.ran && !g_pass.moved) g_pass.moved = true, rooms_move_on(c, g_level_mgr), rooms_show(c);  // (once a pass, the rooms chosen)
    c->x[0] = 0;
}

// What a sleeping room still shows. Putting a room to sleep calls this for each of its actors: it clears the bit in the
// actor's flags without which it neither runs nor is drawn, the ground (MapStatic) included. In the overworld with the
// larger boxes the scenery stays awake, so a far room is there to see; enemies, people, items, triggers and whatever moves
// sleep as before. The types are the game's own numbers (its table of names is at 0x7001bcc8e8, 88 bytes each).
static bool actor_scenery(uint16_t type) {
    switch (type) {
    case 0x185: case 0x1f8: case 0x245:                                      // MapStatic, MapFixture, MapSkySea
    case 0x0b5: case 0x0b6: case 0x25f: case 0x0b8: case 0x0e9: case 0x188:  // ObjLawn, Grass, Grass2x2, Rock, Cactus, DesertBone
    case 0x0bb: case 0x0bc: case 0x0be: case 0x0c0: case 0x0c2: case 0x1be:  // ObjTree, PalmTree, TabahlTree, SpeakTree, DesertTree, CastleCrowlyTree
    case 0x0c3: case 0x0c7: case 0x0cb: case 0x0cc: case 0x0d2: case 0x0d3:  // ObjSignboard, Weathercock, Grave, GhostsGrave, FieldOwlStatue, MarthaStatue
    case 0x0e4: case 0x0e5:                                                  // ObjEaglesTower, WindFishsEgg
        return true;
    }
    return false;
}
static void actor_set_awake(Cpu *c) {  // x0: the callback's object, the byte at +8 awake or not; x1 points at the actor
    uint64_t f = c->x[0], a = LD64(c->x[1]);
    bool keep = far_wide && !LD8(f + 8) && actor_scenery(LD16(a + 160));
    if (keep) ST8(f + 8, 1);
    dispatch_lookup(GA(ACTOR_SET_AWAKE))(c);
    if (keep) ST8(f + 8, 0);
}

// LARECOMP_STREAM_ROOMS_LOG=<n>: every n frames the level's room objects: loaded, wanted, in the culling frustum ("view"),
// awake (their actors run), and the block they span; LARECOMP_STREAM_ROOMS_LOG=<n>,1: each room too, with its number of actors.
static void rooms_log(uint64_t frame) {
    static int every = -1, each;
    if (every < 0) {
        const char *e = getenv("LARECOMP_STREAM_ROOMS_LOG");
        every = e ? atoi(e) : 0, each = e && strchr(e, ',') != NULL;
    }
    uint64_t m = g_level_mgr;
    static uint64_t last;
    if (every <= 0 || !m || frame == last) return;
    last = frame;
    uint64_t a = LD64(m + 528), z = LD64(m + 536);
    if (!a || z < a || z - a > 8 * 300) return;
    // how far from the table's centre every room is loaded (the square's half-size), now and at the least since the last line
    static float least = 999, least_at[2];
    float clo[3], chi[3], now = 999;
    if (vr_cull_core_box(clo, chi)) {
        uint8_t have[16][16] = {0};
        for (int i = 0; i < g_nhave; i++) {
            const float *b = (const float *)(uintptr_t)(g_have[i].info + 32);
            if (!g_have[i].done) continue;
            for (int row = 0; row < 16; row++)
                for (int col = 0; col < 16; col++)
                    if (15.0f * col + 7.5f > b[0] && 15.0f * col + 7.5f < b[4] && 12.0f * row + 6 > b[2] && 12.0f * row + 6 < b[6]) have[row][col] = 1;
        }
        float cx = 0.5f * (clo[0] + chi[0]), cz = 0.5f * (clo[2] + chi[2]);
        for (int row = 0; row < 16; row++)
            for (int col = 0; col < 16; col++) {
                if (have[row][col]) continue;
                float dx = fmaxf(fmaxf(15.0f * col - cx, cx - 15.0f * (col + 1)), 0), dz = fmaxf(fmaxf(12.0f * row - cz, cz - 12.0f * (row + 1)), 0);
                now = fminf(now, fmaxf(dx, dz));
            }
        if (now < least) least = now, least_at[0] = cx, least_at[1] = cz;
    }
    if (frame % (uint64_t)every) return;
    int n = 0, st[8] = {0}, wanted = 0, view = 0, awake = 0, lo[2] = {99, 99}, hi[2] = {-99, -99};
    char aw[1024] = "", rs[8192] = "";
    size_t k = 0, kr = 0;
    for (; a < z; a += 8) {
        uint64_t r = LD64(a), in = r ? LD64(r + 424) : 0, g = r ? LD64(r + 440) : 0;
        if (!in) continue;
        const float *b = (const float *)(uintptr_t)(in + 32);
        int col = (int)((b[0] + b[4]) / 30.0f), row = (int)((b[2] + b[6]) / 24.0f);
        int w = LD8(in + 192), v = LD8(in + 193), on = g ? LD8(g + 320) : 0, s = LD8(r + 29);
        n++, wanted += w != 0, view += v != 0, awake += on != 0, st[s < 7 ? s : 7]++;
        if (col < lo[0]) lo[0] = col;
        if (col > hi[0]) hi[0] = col;
        if (row < lo[1]) lo[1] = row;
        if (row > hi[1]) hi[1] = row;
        if (on && k < sizeof aw - 8) k += (size_t)snprintf(aw + k, sizeof aw - k, " %02d%c", row + 1, 'A' + col);
        // (the actors its group holds: two lists' counts less those on their way out, as main+0x854d80 adds them up)
        long actors = g ? (long)(LD64(g + 40) + LD64(g + 80) - LD64(g + 120)) : 0;
        if (each && kr < sizeof rs - 32) kr += (size_t)snprintf(rs + kr, sizeof rs - kr, " %02d%c:s%d%s%s%s/%ld", row + 1, 'A' + col, s, w ? "w" : "", v ? "v" : "", on ? "a" : "", actors);
    }
    LOG("[rooms] f%llu reach %.1f %d rooms, block %c%02d-%c%02d (%d x %d), loaded within %.1f (least %.1f at %.1f, %.1f), wanted %d, view %d (%u of %u frustum hits), state 0:%d 1:%d 2:%d 3:%d 4:%d 5+:%d, awake %d:%s\n",
        (unsigned long long)frame, vr_cull_far_reach(), n, 'A' + lo[0], lo[1] + 1, 'A' + hi[0], hi[1] + 1, hi[0] - lo[0] + 1, hi[1] - lo[1] + 1,
        now, least, least_at[0], least_at[1], wanted, view, view_kept, view_all, st[0], st[1], st[2], st[3], st[4], st[5] + st[6] + st[7], awake, aw);
    if (each) LOG("[rooms] f%llu each:%s\n", (unsigned long long)frame, rs);
    least = 999, view_all = view_kept = 0;
}

// LARECOMP_STREAM_WALK=<frame>:<x>:<z>[/<x>:<z>...]:<units per second> (test): Link carried along that line from the frame on,
// LARECOMP_PLACE_Y high (nothing in his way, no pits), at that speed by the game's clock: room changes at a walk's pace.
static void walk_tick(uint64_t frame) {
    static float pt[64][2], speed, at;  // (at: how far along the line, units)
    static int n = -1;
    static long from;
    static uint64_t last;
    if (n < 0) {
        const char *e = getenv("LARECOMP_STREAM_WALK");
        n = 0;
        if (!e) return;
        from = strtol(e, (char **)&e, 10);
        while (*e == ':' || *e == '/') {
            float x = strtof(e + 1, (char **)&e);
            if (*e != ':') { speed = x; break; }
            pt[n][0] = x, pt[n][1] = strtof(e + 1, (char **)&e);
            if (++n == 64) break;
        }
        LOG("[stream] walk: %d points, %.1f units/s from frame %ld\n", n, speed, from);
    }
    if (n < 2 || !(speed > 0) || (long)frame < from) return;
    extern uint64_t doorjump_player(uint64_t frame);
    uint64_t pc = doorjump_player(frame), now = plat_now_ns();
    if (!pc) return;
    float dt = last ? fminf((float)(now - last) * 1e-9f, 0.1f) : 0.0f, left = at += speed * dt;
    last = now;
    for (int i = 0; i + 1 < n; i++) {
        float dx = pt[i + 1][0] - pt[i][0], dz = pt[i + 1][1] - pt[i][1], len = sqrtf(dx * dx + dz * dz);
        if (left > len && i + 2 < n) { left -= len; continue; }
        float k = len > 0 ? fminf(left / len, 1.0f) : 0.0f;
        if (left > len) { LOG("[stream] walk: done at frame %llu\n", (unsigned long long)frame); n = 0; }
        float *a = (float *)(uintptr_t)(pc + 0x80), *b = (float *)(uintptr_t)(pc + 0xb0);
        static float was[2];
        static int thrown;
        if (was[0] && hypotf(b[0] - was[0], b[2] - was[1]) > 4 && thrown++ < 20)
            LOG("[stream] walk: the game moved him from %.1f, %.1f to %.1f, %.1f (frame %llu)\n", was[0], was[1], b[0], b[2], (unsigned long long)frame);
        was[0] = pt[i][0] + k * dx, was[1] = pt[i][1] + k * dz;
        a[0] = b[0] = pt[i][0] + k * dx, a[2] = b[2] = pt[i][1] + k * dz;
        if (ENV("LARECOMP_PLACE_Y")) a[1] = b[1] = (float)atof(ENV("LARECOMP_PLACE_Y"));
        break;
    }
}

void stream_tick(uint64_t frame) {  // (the game thread, once per frame)
    hook_slot(GA(LEVEL_ROOM_CREATE_SLOT), GA(LEVEL_ROOM_CREATE), "<room create>", rooms_seen);
    hook_slot(GA(LEVEL_ROOM_IN_VIEW_SLOT), GA(LEVEL_ROOM_IN_VIEW), "<room in view>", room_in_view);
    if (!ENV("LARECOMP_STREAM_SCENERY") && hook_slot(GA(ACTOR_SET_AWAKE_SLOT), GA(ACTOR_SET_AWAKE), "<actor awake>", actor_set_awake)) g_awake_hook = true;  // (set: off)
    walk_tick(frame);
    rooms_apply();
    g_pass.ran = false;
    rooms_log(frame);
}
RT_ON_RESET(stream_reset) { g_level_mgr = 0; }
