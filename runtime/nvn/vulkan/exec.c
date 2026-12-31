// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef __linux__
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "../../kernel.h"
#include "shaders.h"
#include "vk.h"
#include "record.h"
#include "../renderer.h"
#include "../interp.h"
#include "../hud_stats.h"
#include "../output_scale.h"
#include "../pace.h"
#include "../recolour.h"
#include "../screen_filter.h"
#include "../shader_prep.h"
#include "../../settings.h"
#include "../weather.h"
#include "../cam_override.h"
#include "stereo.h"
#include "edge.h"
#include "vr_diet.h"
#include "foveation.h"
#include "passlog.h"
#include "post_fold.h"

// ---- stereo executor (VR mode, stereo.h; docs/af/STEREO.md): the eye being executed (-1: not in stereo). In eye 1 a
// draw, clear or copy runs only when a target is twinned (vk_tex_twinned); compute, counters and read-backs run in
// eye 0 only; the game's memory writes of eye 0 are undone before eye 1 and redone by it.
static int g_eye = -1;
// ---- multiview (LARECOMP_MV=1; docs/af/STEREO.md "Multiview"): a list runs once (g_mv_run) and every pass whose
// attachments are all twinned (layered: textures.c vk_mv_on) draws both eyes as one multiview pass (pass_view_mask 3).
// A twinned pass that can't be one (twinned and shared attachments) is drawn into layer 0 and makes eye 1 run the
// list again for it (mv_need_eye1; that run skips everything else).
static bool g_mv_run, mv_need_eye1;
static uint32_t pass_view_mask;  // the open pass's view mask (3: both eyes)
static uint32_t g_mv_bits[2];    // (the draw being recorded) per stage, cbuf k has an [eye 0 | eye 1] copy (bit k)
static uint32_t g_tex_amask;     // (the draw) its fragment textures sampled as both eyes' layers (sampler2DArray)
static bool g_mvp;               // (the draw) it uses a multiview program (ShaderKey.mv)
static struct { uint64_t passes, other, lists1, lists2, copies, mvprog, baseprog, bad_tex, bad_cb, building, eye1_passes, cam_draws, cam_shared; } mvs;
static void mv_cam_shared(int stage, int k) {  // (camera check, multiview) a camera block bound to both views alike: eye 1 gets eye 0's
    if (!pass_view_mask) return;
    static int nlog;
    if (mvs.cam_shared++ < 1000000 && nlog++ < 8) LOG("[mv] camera check: cbuf %d of stage %d in a multiview pass has eye 0's camera in both views\n", k, stage);
}
static bool mv_passes_on(void);
extern uint64_t renderer_exec_frame(void);
static uint64_t st_skipped[2], st_ran1;  // (stats) eye 1: skipped / run draws+clears+copies
static bool st_mixed_logged;
static bool eye1_skip_rt(void);           // (below the state) eye 1 and no twinned attachment
static void gw_save(uint64_t addr, uint64_t size);  // eye 0: the old bytes of a guest write
// (stereo) the list's fence syncs, signalled once both eyes ran (stereo_execute), for the executor without the render
// thread. With it (the default) a list's syncs carry its queue item and SyncWait waits for the item's translation, both
// eyes (nvn_sync_set_seq ignores the executor). (The one-eye-flat bug this was meant for was the latch: stereo_prelatch.)
static uint64_t st_fence[64];
static int st_fence_n;
// (stereo) camera check: per draw into a twinned target, the uniform slots that got the eye's camera (cam_override_ubo,
// cam_patched: bit stage * 18 + slot; bit 63: the main camera's address held another camera). Both eyes run the same
// list, so eye 1 compares each draw with eye 0's draw of the same ordinal: a slot only one eye substituted means that eye
// drew with the game's own camera there (one eye flat). Logged every 10 s; LARECOMP_STEREO_CAMCHECK=0: off, =2: also the
// bound uniform bytes' hash per draw, and the first mismatches in detail.
#define ST_CC_MAX 16384
static int st_cc_on = -1;
static uint64_t st_cc_mask;  // this draw's substituted slots
static uint64_t st_cc_rec[ST_CC_MAX], st_cc_hash[ST_CC_MAX];
static const void *st_cc_rp[ST_CC_MAX];  // eye 0's draw records (eye 1 finds its draw among them: the same list memory)
static uint32_t st_cc_n[2], st_cc_cur;   // draws noted per eye; eye 1's place in eye 0's
static void stereo_cc_draw(const void *rec, uint32_t stale0);
static void stereo_cc_list(void);
static uint64_t st_cam_frame[2], st_cam_draws[2];  // (stereo) per eye: the frame and its draws so far with the eye camera
static inline void cc_mark(int stage, int idx) { st_cc_mask |= 1ull << ((stage == 1 ? 18 : 0) + idx); }
static void cc_latch(const float *u, uint64_t addr, uint64_t size, uint64_t frame) {  // (cam_override_latch, + the debug log)
    uint32_t ep = cam_override_epoch();
    cam_override_latch(u, addr, size, frame);
    static unsigned n;
    if (st_cc_on == 2 && cam_override_epoch() != ep && n++ < 60)
        LOG("[stereo] camcheck f%llu: latched in eye %d after %u draws into twinned targets of this list\n", (unsigned long long)frame,
            g_eye, g_eye >= 0 ? st_cc_n[g_eye] : 0);
}

static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
// (the guest heap for shaders in chunks: with the heap import below)
static uint32_t gc_shift;
static uint32_t gmem_chunk_shift(void);
static VkDescriptorSetLayout gmem_chunk_layout(void);
static void gc_scan_pointers(const uint32_t *w, uint64_t bytes);
static bool gc_lazy;
static int gc_imported;
static uint64_t gc_imported_bytes, stat_gc_misses;
static uint64_t gmem_heap_size(void);
static void gc_frame(void);
static uint64_t stat_upload_bytes;
static uint64_t prof_cb_reused, prof_cb_copied;  // (VK_PROF) lean constant blocks: copies reused, made (cbuf_lean)
static bool cbuf_lean(void);
static uint64_t prof_prog_memo, prof_pipe_memo, prof_key_draws;  // (VK_PROF) key memo answers (get_program), draws
static bool key_memo_on(void);
static uint64_t prof_sets_reused, prof_sets_new;  // (VK_PROF) set reuse (allocations: record.c RecStats)
static bool set_reuse_on(void);
static uint64_t prof_slot_wait;  // (VK_PROF) sub(): ring slot waits (ns; GPU waits, inside "pre" when begin_pass starts a submission)
static uint64_t prof_hook_draws, prof_hook_known;  // (VK_PROF) draws through the texture hook pass, with a known texture
// LARECOMP_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static VkQueryPool prof_qp;  // the GPU timer's timestamps (3 per ring slot: start, end, window image acquired)
static uint64_t prof_win, prof_span, prof_wframes;  // (profiling) the window image's submissions: GPU ns, frame spans, count
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
static uint32_t prof_end_line[4096];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles;
static uint64_t hud_draws, hud_passes, hud_dispatches, hud_compiles;  // (renderer_hud)
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[2048];
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
// Every call on a command buffer, the descriptor pools and the queue goes through record.c (the recorder thread, or
// at once with it off): this file decides, the recorder calls. submit_seq counts what this thread handed to the
// recorder (what it will have submitted, in this order); rec_submitted() is what the driver has.
#define SUBS VK_SUBS
typedef struct {
    VkCommandBuffer main, upload;       // (allocated once, vk_exec_init: the pool is the recorder's from then on)
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (the GPU timer)
    bool ts_skip;                       // (waits on the window image: not counted, see vk_gpu_total_ns)
    bool ts_win;                        // the window image's submission: a 3rd timestamp after its acquire wait
    bool ts_interp;                     // Frame Generation's: an in-between's replay or its window image (vk_ip_mid)
    uint64_t seq;
    bool held;                          // submitted, its command buffers not reset yet (g_vk.cb_early_reset)
    // (its descriptor pools: record.c, per slot)
} Sub;
static Sub subs[SUBS];
static int cur_sub;
static void ss_forget(void);
static uint64_t submit_seq;  // last handed to the recorder (= submitted, with the recorder off)
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;
static int passes_in_sub;  // render passes in the submission being recorded (LARECOMP_CHUNK_PASSES, begin_pass)
static bool ring_split_due;  // the submission being recorded holds RING_SPLIT_CHUNKS of the transient ring (ring_split)

// CPU / GPU overlap (as renderer.m: the Metal backend, metal-overlap). The game's frame loop submits a frame, presents
// it, and at once waits on that frame's fence (every SyncWait is on the newest submission), so it builds frame N+1
// only once the GPU has finished frame N: a frame costs CPU + GPU time in series. Here the wait is taken one fence
// late: SyncWait(fence N) waits for fence N-1's submission and returns, and the next SyncWait waits for N. The CPU
// builds frame N+1 while the GPU draws N; at most two frames of GPU work are queued; a fence already complete is never
// waited for. Everything this backend recycles is keyed on the timeline (sub(), vk_transient, the set pools after the
// slot's wait, readbacks and screenshots wait on their own submission), not on the game's fence, so only the game
// thread's wait changes. What the game may touch in that frame while the GPU still reads it: its per-frame vertex /
// index data in the guest heap (bound in place; an engine built to overlap double-buffers it anyway), uniform data is
// copied at translation (guest_copy), GPU results the CPU reads (texture / buffer copies) are flushed synchronously,
// and the storage buffers it rewrites one frame ahead get copies (snap_storage). The timing counters are read a frame
// before their GPU time is known: in this mode an end counter reports the latest completed frame's GPU span
// (cq_resolve keeps it host side and no longer writes the game's memory late - the game may have reused the slot).
// LARECOMP_GPU_OVERLAP=0: off (the wait on the fence's own submission, as before); =1: on.
#define VK_OVERLAP_DEFAULT 1  // on where the write watch can run (overlap_on: off by itself without page write tracking)
static uint64_t deferred_seq;   // (seq_lock) the fence the game was told is done but whose submission wasn't waited for
static uint64_t stat_deferred;  // SyncWaits returned without waiting (stats)
static uint64_t stat_snap_bytes, stat_snap_copies;  // storage copies made (snap_storage; stats, per period)
// The overlap needs the storage write watch (snap_storage: the OS's page write tracking), the only thing that catches
// the game rewriting its light lists with the same bytes while the GPU reads them. Where the OS gives no tracking
// (Linux over a userptr or dma-buf heap - AMD, the Steam Deck -, a kernel before 6.7 without PAGEMAP_SCAN, a
// container without userfaultfd, a Windows window reserved without write watch) the overlap turns itself off: the
// full fence wait as before. LARECOMP_GPU_OVERLAP=1 forces it on anyway (tests; the hash probe stands in for the
// watch then), =0 turns it off.
// Shader global memory as copies (gmir_on: no heap import - phones, panvk, issue #693) needs no watch: the GPU reads
// nothing of guest memory in place there. Storage and uniform ranges are copied when their draw or dispatch is
// translated, vertex and index data likewise (or come from a slot, the GPU's own copy), and the game's fence wait
// still waits for the translation (rq_wait_item); only the wait for the GPU is a frame late. What the GPU stored then
// reaches guest memory a frame later too, as in place, and gmir_merge_words keeps the CPU's writes made meanwhile.
// So the overlap is on there without page write tracking (the Galaxy S25 FE: CPU 6.4 + GPU 13.0 ms a frame in turn
// held 30 fps), and the storage snapshots are off (snap_on: nothing to protect, and a snapshot's address would move a
// range away from its slot).
static int pages_cpu_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);  // (the page tables below)
static const char *heap_tracking_reason(void);  // (why the heap has no page write tracking, for the log)
static bool gmir_on(void);         // (shader global memory as copies: no heap import, issue #483)
static void gmir_writeback(void);  // (... what the GPU stored, into guest memory)
#ifdef __linux__
static bool gmem_mprotect_broken;  // (exec.c guest heap: driver memory that page protection corrupts)
#endif
static void heap_lazy_touch(uint64_t addr, uint64_t size);  // (the lazy heap: the GPU is to use [addr, addr+size))
static void heap_lazy_stats(char *out, size_t n);           // (renderer_stats: the lazy heap's granules so far)
// The page the "is there write tracking?" probes query (a query may protect it): the top of the heap range, which
// the game's heap never reaches - not HEAP_BASE, where the game's heap allocator keeps its header and lock.
#define TRACK_PROBE_PAGE (HEAP_BASE + HEAP_MAX - 4096)
static bool overlap_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_GPU_OVERLAP"), *w = getenv("LARECOMP_OVERLAP_WATCH");
        uint32_t g;
        if (gmir_on()) {  // (no watch needed: see above)
            on = !e || atoi(e) != 0;
            LOG("[vk] GPU overlap %s with shader global memory as copies (the game's frame fence waited one frame late; "
                "LARECOMP_GPU_OVERLAP=%d: %s)\n", on ? "on" : "off", !on, on ? "off" : "on");
            return on;
        }
        bool tracked = (!w || atoi(w) != 0) && pages_cpu_written(TRACK_PROBE_PAGE, 4096, 0, &g) >= 0;
        if (e) on = atoi(e) != 0;
#ifdef __linux__
        else if (VK_OVERLAP_DEFAULT && !tracked && gmem_mprotect_broken) on = 1;  // (driver memory without page
                                                                                  //  protection: the hash probe)
#endif
        else if (VK_OVERLAP_DEFAULT && !tracked) {
            on = 0;
            LOG("[vk] GPU overlap off: no page write tracking on this system (%s); LARECOMP_GPU_OVERLAP=1 forces it on\n",
                w && atoi(w) == 0 ? "LARECOMP_OVERLAP_WATCH=0" : heap_tracking_reason());
            return on;
        } else on = VK_OVERLAP_DEFAULT;
        LOG("[vk] GPU overlap %s (the game's frame fence waited one frame late; LARECOMP_GPU_OVERLAP=%d: %s%s)\n", on ? "on" : "off",
            !on, on ? "off" : "on", on && !tracked ? "; forced without page write tracking: the hash probe instead of the write watch" : "");
    }
    return on;
}
static _Atomic uint64_t g_last_gpu_frame_ticks;  // (overlap) the latest resolved counter pair's GPU span, in Switch GPU ticks
static const uint64_t *cq_last_out;              // (cq_lock) the counter resolved last and its GPU ticks: a pair may straddle
static uint64_t cq_last_ticks;                   // two submissions
static uint64_t snap_ring_end(void);             // (snap_storage: the copies' ring after the game's heap, for gmem_heap_size)

uint64_t vk_completed_seq(void) {
    uint64_t v = 0;
    VK_CHECK(vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v));
    return v;
}

// (LARECOMP_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
static struct { const char *why; uint64_t ns, n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns) {
    const char *why = wait_why ? wait_why : "other";
    wait_why = NULL;
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++)
        if (!wait_tab[i].why || wait_tab[i].why == why) { wait_tab[i].why = why; wait_tab[i].ns += ns; wait_tab[i].n++; break; }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);

void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
    if (seq > rec_submitted()) {  // not handed to the driver yet: the recorder first (a timeline value can't be waited for sooner)
        pthread_mutex_lock(&seq_lock);
        uint64_t issued = submit_seq;
        pthread_mutex_unlock(&seq_lock);
        if (seq > issued) {  // (not even queued: a caller's mistake - everything queued so far instead, logged)
            static int n;
            if (n++ < 5) LOG("[vk] wait for submission %llu, only %llu queued\n", (unsigned long long)seq, (unsigned long long)issued);
            seq = issued;
            if (!seq) { wait_why = NULL; return; }
        }
        rec_wait_submitted(seq);
    }
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    uint64_t t0 = SDL_GetTicksNS();
    extern void rq_watch(const char *what, uint64_t arg);
    rq_watch("vkWaitSemaphores (GPU submission)", seq);
    VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
    rq_watch(NULL, 0);
    uint64_t waited = SDL_GetTicksNS() - t0;  // (the game thread's fence waits and the render thread's: atomic sums)
    __atomic_fetch_add(&stat_wait_ns, waited, __ATOMIC_RELAXED);
    __atomic_fetch_add(&cum_wait, waited, __ATOMIC_RELAXED);
    wait_account(waited);
    // Callers recycle command buffers and allocations after this returns; a timeout is not completion.
    if (r == VK_TIMEOUT) FATAL("[vk] GPU did not finish submission %llu within 10 s; stopping before reusing in-flight resources\n",
                              (unsigned long long)seq);
    else if (r == VK_SUCCESS) cq_resolve_done(seq);  // (the game reads its timing counters after waiting)
    else {
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        vk_device_fault_report();
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). LARECOMP_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
typedef struct { VkQueryPool pool; uint32_t n; uint64_t seq; uint64_t *out[CQ_MAX]; } CounterQ;
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu
static uint64_t stat_counters_gpu;

static int vk_counter_mode(void) {
    if (counter_mode < 0) {
        const char *e = getenv("LARECOMP_VK_COUNTER");
        counter_mode = e && !strcmp(e, "cpu") ? 0 : e && !strcmp(e, "frozen") ? 1 : e && !strcmp(e, "legacy") ? 3 : 2;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
    }
    return counter_mode;
}

// ---- frame pacing (runtime/nvn/pace.c): the game's 30 fps mode when frames don't fit 60, through these counters
static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod;
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // LARECOMP_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = getenv("LARECOMP_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)((int64_t)((double)t[k] * per) + cq_offset));
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6);
            if (overlap_on()) {
                // kept host side: the pair's span becomes the next end counter's reading (the game has read this pair
                // already - its fence wait returned a frame early - and may have reused the slot for the next frame)
                if (cq_last_out && q->out[k] - cq_last_out == 2 && gpu >= cq_last_ticks && gpu - cq_last_ticks < 614400000ull)
                    atomic_store(&g_last_gpu_frame_ticks, gpu - cq_last_ticks);  // (an end counter 16 bytes after its start; under a second)
                cq_last_out = q->out[k], cq_last_ticks = gpu;
            } else {
                q->out[k][1] = pace_end_counter(k ? q->out[k - 1] : NULL, q->out[k], gpu);
            }
        }
        stat_counters_gpu += q->n;
    }
    q->n = 0;
}

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done, in submission order
    pthread_mutex_lock(&cq_lock);
    for (;;) {
        int best = -1;
        for (int i = 0; i < SUBS; i++)
            if (cq[i].n && cq[i].seq <= done && (best < 0 || cq[i].seq < cq[best].seq)) best = i;
        if (best < 0) break;
        cq_resolve(best);
    }
    pthread_mutex_unlock(&cq_lock);
}

// ---- GPU timer (dynamic resolution, runtime/nvn/output_scale.c; and LARECOMP_VK_PROF's "gpu"): a timestamp at the
// start and the end of each submission's main command buffer, read when its ring slot comes round again (so a few
// submissions late; the controller averages half a second). Submissions overlap a little (the next one's commands
// may start before the previous one's end): their union is counted, the time the GPU was busy.
// The window image's submission (device.c: the game's image drawn into the window - FSR / scaling - and the menu) waits
// for the image, which can be a vsync's wait, so its start timestamp isn't its work's: it has a 3rd timestamp, written
// after the barrier that waits for the image (vk_gpu_timer_window_start), and its time is counted from there - in a
// total of its own (vk_gpu_split_ns): device.c adds it to what dynamic resolution sees unless
// LARECOMP_DYNRES_COUNT_PRESENT=0. Also per frame: the span from the GPU starting the frame's first game submission
// to the end of its window submission; span - game - window = the GPU idle / doing work no timestamp covers
// (uploads ahead of a submission's main command buffer, waiting for the window image).
static uint64_t gpu_total_ns, gpu_last_end;  // ns counted; (ticks) the latest submission end seen
static uint64_t gpu_win_ns, gpu_span_ns, gpu_frames, span_from;  // window submissions: ns, frame spans' ns, count; (ticks)
static bool gpu_timer_on;

bool vk_ip_mid;  // (device.c: an in-between's window image is being made)
// Frame Generation's submissions (interp): their GPU time is the in-betweens' (interp.c, its GPU budget), not the
// game's - counted as the game's, pacing and dynamic resolution saw the in-betweens as the game's own work.
static void gpu_timer_add(const uint64_t *t, bool skip, bool win, bool interp) {
    double per = g_vk.props.limits.timestampPeriod;
    uint64_t t0 = t[0], t1 = t[1], tw = win ? t[2] : 0;
    if (g_vk.ts_bits < 64) { uint64_t m = (1ull << g_vk.ts_bits) - 1; t0 &= m, t1 &= m, tw &= m; }
    if (t1 < t0 || (t1 - t0) * per > 1e9) { span_from = 0; return; }  // (wrapped, or nonsense)
    if (gpu_last_end > t0 && (gpu_last_end - t0) * per > 1e9) gpu_last_end = 0;  // (the counter wrapped)
    if (span_from > t1 || (span_from && (t1 - span_from) * per > 1e9)) span_from = 0;
    uint64_t prev_end = gpu_last_end;
    uint64_t from = t0 > gpu_last_end ? t0 : gpu_last_end;
    if (t1 > gpu_last_end) gpu_last_end = t1;
    if (interp) {
        uint64_t f = win && tw >= t0 && tw <= t1 ? (tw > prev_end ? tw : prev_end) : from;
        if (t1 > f) {
            double ms = (double)(t1 - f) * per / 1e6;
            if (win) interp_compose_gpu(ms);
            else interp_replay_gpu(ms);
        }
        return;
    }
    if (win) {  // from after the image was acquired (and the work before it ended), to the end
        if (tw >= t0 && tw <= t1) {
            uint64_t wf = tw > prev_end ? tw : prev_end;
            if (t1 > wf) {
                uint64_t ns = (uint64_t)((double)(t1 - wf) * per);
                __atomic_add_fetch(&gpu_win_ns, ns, __ATOMIC_RELAXED);
                if (prof) prof_win += ns;
            }
        }
        if (span_from && t1 > span_from) {
            uint64_t ns = (uint64_t)((double)(t1 - span_from) * per);
            __atomic_add_fetch(&gpu_span_ns, ns, __ATOMIC_RELAXED);
            __atomic_add_fetch(&gpu_frames, 1, __ATOMIC_RELAXED);
            if (prof) prof_span += ns, prof_wframes++;
        }
        span_from = 0;
        return;
    }
    if (!span_from && !skip) span_from = from;  // the frame's first game submission (from where the GPU got to it)
    if (skip || t1 <= from) return;
    uint64_t ns = (uint64_t)((double)(t1 - from) * per);
    __atomic_add_fetch(&gpu_total_ns, ns, __ATOMIC_RELAXED);
    if (prof) prof_gpu += ns;
}

// GPU time of all counted submissions so far (ns); -1: no GPU timer on this device
int64_t vk_gpu_total_ns(void) { return gpu_timer_on ? (int64_t)__atomic_load_n(&gpu_total_ns, __ATOMIC_RELAXED) : -1; }
// (cumulative) out: game submissions' GPU ns, window submissions' GPU ns, frame spans' ns, frames with a span.
// false: no GPU timer.
bool vk_gpu_split_ns(uint64_t out[4]) {
    if (!gpu_timer_on) return false;
    out[0] = __atomic_load_n(&gpu_total_ns, __ATOMIC_RELAXED);
    out[1] = __atomic_load_n(&gpu_win_ns, __ATOMIC_RELAXED);
    out[2] = __atomic_load_n(&gpu_span_ns, __ATOMIC_RELAXED);
    out[3] = __atomic_load_n(&gpu_frames, __ATOMIC_RELAXED);
    return true;
}
// Frame pacing (pace.c): GPU time so far, the game's submissions and the window image's; -1: no GPU timer.
int64_t pace_gpu_ns(void) {
    uint64_t t[4];
    return vk_gpu_split_ns(t) ? (int64_t)(t[0] + t[1]) : -1;
}
uint64_t vk_cum_wait_ns(void) { return __atomic_load_n(&cum_wait, __ATOMIC_RELAXED); }  // (all vk_wait_seq waits so far)

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        uint64_t tw = prof ? SDL_GetTicksNS() : 0;
        vk_wait_seq(s->seq);
        if (prof) prof_slot_wait += SDL_GetTicksNS() - tw;
        cq_resolve_done(s->seq);
        if (s->ts) {  // GPU time of that submission
            uint64_t t[3];
            uint32_t nq = s->ts_win ? 3 : 2;
            if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 3, nq, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                gpu_timer_add(t, s->ts_skip, s->ts_win, s->ts_interp);
            s->ts = s->ts_skip = s->ts_win = s->ts_interp = false;
        }
        rec_reset_pools(cur_sub);  // (its sets went with the submission; the recorder resets in order)
        pthread_mutex_lock(&seq_lock);
        s->main_begun = s->upload_begun = false;
        s->held = false;  // (the begin resets it anyway)
        s->seq = submit_seq + 1;
        pthread_mutex_unlock(&seq_lock);
    }
    return s;
}

static void begin_cb(VkCommandBuffer *cb, bool *begun) {
    if (*begun) return;
    rec_BeginCommandBuffer(*cb);
    pthread_mutex_lock(&seq_lock);
    *begun = true;
    pthread_mutex_unlock(&seq_lock);
}

static void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
VkCommandBuffer vk_cmd(void) {
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb(&s->main, &s->main_begun);
        ss_forget();  // (a new command buffer starts with no state)
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_MAX};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) rec_CmdResetQueryPool(s->main, q->pool, 0, CQ_MAX);
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof_qp) {
            rec_CmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 3, 3);
            rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 3);
            s->ts = true;
        }
    }
    return s->main;
}

// (device.c vk_frame_begin) the window image's submission: its work starts here, after the barrier that waits for the
// image (ALL_COMMANDS: after it, so not while the GPU waits for the image)
void vk_gpu_timer_window_start(void) {
    Sub *s = sub();
    if (!s->ts || s->ts_win) return;
    rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 3 + 2);
    s->ts_win = true;
}

VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    if (!s->upload_begun) {
        begin_cb(&s->upload, &s->upload_begun);
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        vk_full_barrier(s->upload);
    }
    return s->upload;
}

// LARECOMP_VK_SPLIT_BARRIER=1 (default on Mali): the same barrier in two halves, so that the work after it may start
// its vertex / tiling stages while the fragment work before it is still running (on a tiler such as Mali an
// ALL_COMMANDS -> ALL_COMMANDS barrier at every pass drains the GPU: the next pass's geometry waits for the previous
// pass's last fragment). Fragment-stage writes (attachments, fragment storage writes) are made visible to the
// fragment / compute / transfer stages after; everything else (transfers, compute, geometry-stage reads) to all
// stages, as before. Assumes no vertex shader reads what a previous pass's fragments wrote (the game's passes
// don't: render targets are sampled in fragment / compute shaders). Mali-G610, Marin & Tarin's house: GPU frame (the
// game's own counters) 14.8 -> 13.65 ms.
static int split_barrier = -1;
// pass_start: the barrier at a render pass's start (begin_pass). There nothing reads fragment results from the
// compute / transfer stages (dispatches and copies have barriers of their own, whose source scope still covers every
// earlier pass), so fragment writes need to reach only the fragment stages: on Mali a fragment -> compute / transfer
// dependency waits in the vertex / compute hardware slot, which held the next pass's vertex and tiling work until the
// previous pass's fragment work was done (Arm's Mali best practices: srcStage ALL_GRAPHICS -> dstStage FRAGMENT
// between render passes). LARECOMP_VK_PASS_BARRIER=0: the split barrier's full destination there too.
static void vk_barrier_ex(VkCommandBuffer cb, bool pass_start);
void vk_full_barrier(VkCommandBuffer cb) { vk_barrier_ex(cb, false); }
static void vk_barrier_ex(VkCommandBuffer cb, bool pass_start) {
    static int pass_barrier = -1;
    if (pass_barrier < 0) {
        const char *e = getenv("LARECOMP_VK_PASS_BARRIER");
        pass_barrier = !e || atoi(e) != 0;
    }
    if (split_barrier < 0) {
        const char *e = getenv("LARECOMP_VK_SPLIT_BARRIER");
        split_barrier = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
        if (split_barrier) LOG("[vk] split pass barriers (fragment writes -> fragment / compute / transfer; at pass starts -> fragment%s)%s\n",
                               pass_barrier ? "" : ": off", e ? " (LARECOMP_VK_SPLIT_BARRIER)" : ": Mali");
    }
    if (split_barrier) {
        const VkPipelineStageFlags2 frag = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                           VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        const VkPipelineStageFlags2 rest = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT |
                                           VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                                           VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_HOST_BIT;
        VkMemoryBarrier2 mb[2] = {
            {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = frag, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
             .dstStageMask = pass_start && pass_barrier ? frag : frag | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
             .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT},
            {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = rest, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
             .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT}};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 2, .pMemoryBarriers = mb};
        rec_CmdPipelineBarrier2(cb, &di);  // (through the recorder, as the full barrier below)
        return;
    }
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &di);
}

static void ring_retire(void);
void vc_flush(void);

// ---- LARECOMP_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
static VkQueryPool gp_qp;
static int gp_n;
static char gp_label[512][240];
static uint32_t gp_draws[512];
// LARECOMP_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with LARECOMP_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[64][128];
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("LARECOMP_VK_DEVLOST_TRACE") ? atoi(getenv("LARECOMP_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 63], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 64 ? dl_n - 64 : 0; i < dl_n; i++) LOG("[vk]   %s\n", dl_ring[i & 63]);
}
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= 511) return;
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 512};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) rec_CmdResetQueryPool(cb, gp_qp, 0, 512);
    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
    gp_n++;
}
void renderer_flush(void);
void vk_gpuprof_report(void) {
    if (!gp_n) return;
    renderer_flush();
    uint64_t t[512];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
    }
    gp_n = 0;
}

// (g_vk.cb_early_reset, device.c) The command buffers of the slots whose submissions are complete, reset now instead
// of at the slot's next use (24 submissions later): PanVK keeps a command buffer's shader scratch memory until its
// reset (from Mesa 25.3 on the pool's free list, where the next command buffer reuses it). s: the slot just submitted.
static void cb_early_reset(Sub *s) {
    s->held = true;
    uint64_t done = vk_completed_seq();
    for (int i = 0; i < SUBS; i++) {
        Sub *o = &subs[i];
        if (!o->held || o->seq > done) continue;
        rec_ResetCommandBuffer(o->main);
        rec_ResetCommandBuffer(o->upload);
        o->held = false;
    }
}

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    vk_end_pass();
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    vc_flush();
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        rec_EndCommandBuffer(s->upload);
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    s->ts_skip = wait != VK_NULL_HANDLE;
    s->ts_interp = g_interp_replaying || vk_ip_mid;
    if (s->ts_win && !s->ts_skip) s->ts_win = false;  // (not the window image's after all: counted as game work)
    if (s->ts) rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 3 + 1);
    rec_EndCommandBuffer(s->main);
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = signal ? 2 : 1, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = wait ? 1 : 0, .pWaitSemaphoreInfos = &wt};
    dl_note("submit %llu", (unsigned long long)submit_seq + 1);
    rec_QueueSubmit2(&si, submit_seq + 1);  // (the recorder: in order with the commands; its vkQueueSubmit2 time is in RecStats)
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    cur_sub = (cur_sub + 1) % SUBS;
    pthread_mutex_unlock(&seq_lock);
    if (g_vk.cb_early_reset) cb_early_reset(s);
    passes_in_sub = 0;
    ring_split_due = false;
    stat_flushes++;
    cum_submits++;
    {   // (VR) how far the queue may run ahead of the GPU: LARECOMP_XR_INFLIGHT=<n> submissions besides the one just
        // queued (0: no limit). SteamVR's xrEndFrame waits on work of its own queued behind ours, so a long backlog
        // made the XR thread's frames late.
        static int lim = -2;
        if (lim == -2) {
            const char *e = getenv("LARECOMP_XR_INFLIGHT");
            lim = !stereo_wanted() ? 0 : e ? atoi(e) : 0;
            if (lim > 0) LOG("[vk] submissions in flight: at most %d besides the newest (LARECOMP_XR_INFLIGHT)\n", lim);
        }
        if (lim > 0 && submit_seq > (uint64_t)lim && vk_completed_seq() < submit_seq - (uint64_t)lim) {
            wait_why = "in-flight limit";
            vk_wait_seq(submit_seq - (uint64_t)lim);
        }
    }
    gmir_writeback();  // (the readbacks already done)
    ring_retire();
    vk_collect_dead();
    if (signal) gc_frame();  // (a present: once a frame)
}

void renderer_submit(void) { vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE); }

static void overlap_clear(void) {  // (a full wait was made: everything queued so far is done)
    pthread_mutex_lock(&seq_lock);
    deferred_seq = 0;
    pthread_mutex_unlock(&seq_lock);
}

void renderer_flush(void) {
    renderer_submit();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
    overlap_clear();
    gmir_writeback();  // (what the GPU stored, in guest memory: a buffer copy reads it next)
}

// The latest submission the driver has (rqueue.h): with the recorder, behind renderer_issued_seq until it catches up.
uint64_t renderer_submit_seq(void) { return rec_submitted(); }

// The latest submission this backend queued (rqueue.c: an item's work ends with it; renderer_wait_seq waits for the
// recorder to hand it to the driver, then for the GPU)
uint64_t renderer_issued_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    return s;
}

void renderer_sync(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
    overlap_clear();
    gmir_writeback();
}

// (overlap) The game's SyncWait on submission seq: done is the latest complete submission, *deferred the one a previous
// call returned early for (0: none). Returns the submission to wait for now (0: none); updates *deferred. A fence
// that is complete is never waited for; a newer fence than the deferred one waits for the deferred one and takes its
// place; the deferred fence itself, or an older one, is waited for. (tools/test_vulkan_overlap.py)
static uint64_t overlap_defer(uint64_t seq, uint64_t done, uint64_t *deferred) {
    uint64_t prev = *deferred;
    if (seq <= done) {  // complete (in order: a deferred one no newer than it is complete too)
        if (seq >= prev) *deferred = 0;
        return 0;
    }
    if (seq > prev) {  // a newer fence: the deferred one is waited for now, this one at the next call
        *deferred = seq;
        return prev > done ? prev : 0;
    }
    if (seq == prev) *deferred = 0;  // the deferred fence again, or an older one: a real wait on it
    return seq;
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    Sub *s = &subs[cur_sub];
    // A reused slot still has its old begun flags until sub() prepares it. An empty queue fence must refer to
    // the last submission, not a future value that submit's empty-work fast path will never signal.
    bool pending = s->seq == submit_seq + 1 && (s->main_begun || s->upload_begun);
    uint64_t q = submit_seq + (pending ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}

static bool heap_noncoherent(void);       // (the heap's import is cached without HOST_COHERENT: below, with the snapshots)
static void gw_inval_done(uint64_t done);  // (the GPU's writes into the heap, invalidated in the CPU's caches once done)
void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
    if (seq > s) seq = s;  // not queued yet (other thread): everything queued so far (vk_wait_seq: the recorder, then the GPU)
    if (overlap_on()) {  // (see deferred_seq) wait for the fence deferred last time, defer this one
        uint64_t done = vk_completed_seq();  // (the timeline's value: a submission the recorder hasn't made yet isn't done)
        pthread_mutex_lock(&seq_lock);
        uint64_t w = overlap_defer(seq, done, &deferred_seq);
        pthread_mutex_unlock(&seq_lock);
        if (!w) {
            __atomic_fetch_add(&stat_deferred, 1, __ATOMIC_RELAXED);  // (the game thread; stats read on the render thread)
            wait_why = NULL;
            cq_resolve_done(done);  // (the game reads its timing counters now: what is complete so far)
            gw_inval_done(done);
            gmir_writeback();  // (copies: what the GPU stored in the submissions done so far)
            return;
        }
        seq = w;
    }
    vk_wait_seq(seq);
    gw_inval_done(vk_completed_seq());  // (non-coherent heap: the GPU's writes the game may read now)
    gmir_writeback();  // (what the GPU stored, in guest memory before the game reads it)
}

// A descriptor set for the pending submission (record.c: the slot's pools, allocated in batches per layout). With
// the recorder on it is a stand-in, to be written and bound through rec_* only, and only for this submission.
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    sub();
    return rec_alloc_set(cur_sub, layout);
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed. Without resizable BAR the device-local host-visible memory is a
// small window (256 MB on a GTX 1060): once it's full, later chunks go to system memory (issue #45: it stopped the
// game with "out of device memory").
// LARECOMP_VK_RING_CHUNK_MB=<MB> (test, with LARECOMP_VK_RING_CHUNKS): smaller chunks, so a scene's ordinary uploads
// fill a capped ring as a big upload burst fills a PC's whole memory
static uint64_t ring_chunk_size(void) {
    static uint64_t size;
    if (!size) { const char *e = getenv("LARECOMP_VK_RING_CHUNK_MB"); size = (uint64_t)(e && atoi(e) > 0 ? atoi(e) : 64) << 20; }
    return size;
}
#define CHUNK_SIZE ring_chunk_size()
// A chunk comes free only once every submission that used it is done, so one submission may not hold more of the ring
// than the ring can ever have (ReTri #274: a PC with 7.8 GB of RAM had room for 7 chunks, one submission filled all 7,
// and the game stopped with "out of memory"). A submission that has taken this many chunks ends at the next draw,
// dispatch or upload (ring_split), so it holds at most these plus what one draw adds.
#define RING_SPLIT_CHUNKS 2
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;

static int new_chunk(uint64_t size) {
    static int cap = -1;  // LARECOMP_VK_RING_CHUNKS=<n> (test): no more than n chunks, as on a PC whose memory holds no more
    if (cap < 0) { const char *e = getenv("LARECOMP_VK_RING_CHUNKS"); cap = e ? atoi(e) : 0; }
    if (cap > 0 && nchunks >= cap) return -1;
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    static bool sysmem;  // (the device-local window ran out: system memory from then on)
    // Without resizable BAR the device-local host-visible window is ~256 MB, shared with other programs and the driver:
    // two 64 MB chunks took 128 of its 132 MB in use while its budget fell to 81 MB (RTX 3080 Ti), and a GTX 1060 ran
    // out (issue #45). A chunk goes there only while the window's use stays under half its budget; past that, system
    // memory (~1 ms more GPU time a frame on a 3080 Ti at 1x). The first chunks, which most frames use, stay fast.
    // LARECOMP_VK_RING_BAR=1: no budget check.
    bool spill = false;
    if (!sysmem && !getenv("LARECOMP_VK_RING_BAR")) {
        uint32_t type;
        if (vmaFindMemoryTypeIndexForBufferInfo(g_vk.vma, &bi, &ai, &type) == VK_SUCCESS) {
            const VkPhysicalDeviceMemoryProperties *mp;
            vmaGetMemoryProperties(g_vk.vma, &mp);
            uint32_t heap = mp->memoryTypes[type].heapIndex;
            VmaBudget bud[VK_MAX_MEMORY_HEAPS];
            vmaGetHeapBudgets(g_vk.vma, bud);
            spill = (mp->memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                    bud[heap].usage + size > bud[heap].budget / 2;
            static bool logged;
            if (spill && !logged) {
                logged = true;
                LOG("[vk] transient ring: device-local window %llu of %llu MB budget in use: new chunks in system memory\n",
                    (unsigned long long)(bud[heap].usage >> 20), (unsigned long long)(bud[heap].budget >> 20));
            }
        }
    }
    if (sysmem || spill || getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VkResult r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    bool moved = false;
    // (a driver may report the full window as out of host memory too; if memory is really gone, the retry fails as well)
    if ((r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) && ai.usage != VMA_MEMORY_USAGE_AUTO_PREFER_HOST) {
        LOG("[vk] transient ring: device-local memory full after %d chunks, system memory from now on\n", nchunks);
        vk_log_memory("ring chunk failed");
        sysmem = moved = true;
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    }
    if (r != VK_SUCCESS) {  // (system memory too: vk_transient waits for a chunk to come free instead - issue #45)
        static int nlog;
        if (nlog++ < 3) {
            LOG("[vk] transient ring: no memory for chunk %d (%llu MB, error %d)\n", nchunks, (unsigned long long)(size >> 20), r);
            vk_log_memory("ring chunk failed");
        }
        return -1;
    }
    c->ptr = info.pMappedData;
    c->size = size;
    static bool spilled;  // (the first chunk in system memory: logged too)
    if (!nchunks || moved || (spill && !spilled)) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        if (spill) spilled = true;
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

static void ring_retire(void) {}  // chunks are recycled lazily in vk_transient

VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
    static bool ring_full;  // (a chunk couldn't be made: from then on a submitted one is waited for first)
    if (pick < 0 && !ring_full && (pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE)) < 0) ring_full = true;
    if (pick < 0) {  // no memory for another chunk (a GTX 1060 with 6 GB: issue #45): wait for the oldest submitted
        // chunk to come free and take it (the recording in progress keeps its own: ring_split hands them over in time)
        uint64_t oldest = 0;
        for (int i = 0; i < nchunks; i++)
            if (i != active && chunks[i].seq < pending && chunks[i].size >= size && (pick < 0 || chunks[i].seq < oldest))
                pick = i, oldest = chunks[i].seq;
        if (pick >= 0) {
            wait_why = "transient ring full";
            vk_wait_seq(oldest);
            static int nlog;
            if (nlog++ < 5) LOG("[vk] transient ring: reused chunk %d after waiting for the GPU\n", pick);
        } else if ((pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE)) < 0) {  // (none submitted: memory may have come free)
            FATAL("the graphics card ran out of memory for uploads (%llu MB needed, %d chunks in use)\n",
                  (unsigned long long)(size >> 20), nchunks);
        }
    }
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    stat_upload_bytes += size;
    int held = 0;  // (the chunks this submission holds now: ring_split, at the next draw, dispatch or upload)
    for (int i = 0; i < nchunks; i++)
        if (chunks[i].seq == pending) held++;
    if (held >= RING_SPLIT_CHUNKS) ring_split_due = true;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// The submission being recorded holds RING_SPLIT_CHUNKS of the transient ring: submitted here, before anything of the
// next draw, dispatch or upload is recorded, as begin_pass's chunks of passes (a pass in progress ends, and the draw
// opens it again).
static void ring_split(void) {
    if (!ring_split_due) return;
    uint64_t was = vk_pending_seq();
    renderer_submit();
    if (vk_pending_seq() == was) return;  // (nothing recorded yet: no submission; the next one clears the flag)
    static int nlog;
    if (nlog++ < 5) LOG("[vk] transient ring: submission %llu holds %d chunks: submitted early\n", (unsigned long long)was, RING_SPLIT_CHUNKS);
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static VmaAllocation mem;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info));
        ptr = info.pMappedData;
    }
    return (VkSpan){buf, 0, ptr};
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (scale table, tint, driver constants): reuse that copy
// while it's identical, within one submission. slot: one per kind of data.
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_SLOTS };
static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    static struct { uint64_t seq, size; uint8_t data[0x800]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (size > sizeof last[0].data) return vk_transient_copy(data, size, align);
    if (last[slot].seq == seq && last[slot].size == size && !memcmp(last[slot].data, data, size)) return last[slot].span;
    VkSpan s = vk_transient_copy(data, size, align);
    last[slot].seq = seq; last[slot].size = size; memcpy(last[slot].data, data, size); last[slot].span = s;
    return s;
}

// Guest memory copied once per submission: draws binding the same range share the copy.
#define GCOPY_TAB 4096
static struct { uint64_t addr, size, seq; VkSpan span; uint64_t scanned; } gcopy[GCOPY_TAB];  // (scanned: heap size then, 0 not)
static uint64_t gcopy_gen;  // bumped to drop every shared copy (guest memory written mid-list)
static void guest_copy_flush(void) { gcopy_gen++; }
// cam_override_patch's substitute for a bound range, as a transient copy shared by the draws of one submission that bind
// the same range in the same eye (guest memory is stable within a submission, as for guest_copy; the camera epoch
// covers a new latch). LARECOMP_CAM_PATCH_NOSHARE=1: a fresh patch and copy per binding, as before.
static bool cam_patched_eye(uint64_t addr, uint64_t size, int eye, VkSpan *out);
static bool cam_patched(uint64_t addr, uint64_t size, VkSpan *out) { return cam_patched_eye(addr, size, g_eye, out); }
static bool cam_patched_eye(uint64_t addr, uint64_t size, int eye, VkSpan *out) {
    static struct { uint64_t addr, size, seq; uint32_t epoch; int8_t eye; bool hit; VkSpan span; } memo[2048];
    static int noshare = -1;
    if (noshare < 0) noshare = getenv("LARECOMP_CAM_PATCH_NOSHARE") != NULL;
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t epoch = cam_override_epoch(), slot = (uint32_t)(h ^ (h >> 32)) & 2047;
    if (!noshare && memo[slot].seq == seq && memo[slot].addr == addr && memo[slot].size == size && memo[slot].epoch == epoch &&
        memo[slot].eye == eye) {
        if (memo[slot].hit) *out = memo[slot].span;
        return memo[slot].hit;
    }
    uint8_t pb[4096];
    bool hit = cam_override_patch((const void *)(uintptr_t)addr, size, pb);
    if (hit) *out = vk_transient_copy(pb, size, 256);
    memo[slot].addr = addr, memo[slot].size = size, memo[slot].seq = seq, memo[slot].epoch = epoch, memo[slot].eye = (int8_t)eye;
    memo[slot].hit = hit, memo[slot].span = hit ? *out : (VkSpan){0};
    return hit;
}

// scan: (lazy heap chunks, a uniform buffer of a shader with global memory) the range is also scanned for heap
// pointers (gc_scan_pointers), once per shared copy: its contents can't change while the copy is shared (again if the
// heap grew since: pointers past its end were passed over).
static bool gc_scan_needed(void);
static uint64_t prof_scan_calls, prof_scan_bytes, prof_scan_skipped;  // (VK_PROF, lazy chunks) pointer scans
static VkSpan guest_copy_ex(uint64_t addr, uint64_t size, bool scan) {
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1);
    bool hit = gcopy[slot].seq == seq && gcopy[slot].addr == addr && gcopy[slot].size == size;
    uint64_t heap = 0;
    if (scan) {
        heap = gmem_heap_size();
        if ((!hit || gcopy[slot].scanned != heap) && gc_scan_needed()) gc_scan_pointers((const uint32_t *)(uintptr_t)addr, size);
        else prof_scan_skipped++;
    }
    if (hit) {
        if (scan) gcopy[slot].scanned = heap;
        return gcopy[slot].span;
    }
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    gcopy[slot].addr = addr; gcopy[slot].size = size; gcopy[slot].seq = seq; gcopy[slot].span = s; gcopy[slot].scanned = heap;
    return s;
}
static VkSpan guest_copy(uint64_t addr, uint64_t size) { return guest_copy_ex(addr, size, false); }

// ================================================================== worker threads (shader / pipeline builds)
// First-use compiles run off the render thread; draws needing them are skipped until ready (as on Metal).
// LARECOMP_SYNC_SHADERS=1 builds on first use, blocking (deterministic tests).
typedef struct Job { void (*fn)(void *); void *arg; struct Job *next; } Job;
static Job *jobs_head, *jobs_tail;
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;

static void *worker(void *a) {
    (void)a;
    plat_thread_default_core();  // (not the big cores of the thread that started it: platform.h)
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head) pthread_cond_wait(&jobs_cond, &jobs_lock);
        Job *j = jobs_head;
        jobs_head = j->next;
        if (!jobs_head) jobs_tail = NULL;
        pthread_mutex_unlock(&jobs_lock);
        j->fn(j->arg);
        free(j);
    }
    return NULL;
}

static bool sync_shaders(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_SYNC_SHADERS") != NULL;
    return v;
}

// Shader translation: one dedicated thread (the translator isn't re-entrant - translate.c's RSC2 string ring - and
// translating on the game thread cost up to ~90 ms per frame on entering an area). Compiles go on to the workers.
static pthread_mutex_t translate_lock = PTHREAD_MUTEX_INITIALIZER;  // (compute shaders translate on the game thread)
static Job *tjobs_head, *tjobs_tail;
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static void *translator(void *a) {
    (void)a;
    plat_thread_default_core();
    for (;;) {
        pthread_mutex_lock(&tjobs_lock);
        while (!tjobs_head) pthread_cond_wait(&tjobs_cond, &tjobs_lock);
        Job *j = tjobs_head;
        tjobs_head = j->next;
        if (!tjobs_head) tjobs_tail = NULL;
        pthread_mutex_unlock(&tjobs_lock);
        j->fn(j->arg);
        free(j);
    }
    return NULL;
}
static bool sync_shaders(void);
static void run_translate(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static bool started;
    if (!started) { started = true; pthread_t t; pthread_create(&t, NULL, translator, NULL); }
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&tjobs_lock);
    if (tjobs_tail) tjobs_tail->next = j; else tjobs_head = j;
    tjobs_tail = j;
    pthread_cond_signal(&tjobs_cond);
    pthread_mutex_unlock(&tjobs_lock);
}

// The worker threads, at the first job. Once: run_job is called from the render, translator and preparation threads, and
// two first calls at the same time could start two sets.
static void workers_start(void) {
    // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them)
    int n = plat_cpu_count();  // (the process's affinity mask: a process held to a few cores, few workers)
    if (n <= 0) n = SDL_GetNumLogicalCPUCores();
    n -= 4;
    if (n < 4) n = 4;
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, NULL, worker, NULL); }
}
static void run_job(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, workers_start);
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    if (jobs_tail) jobs_tail->next = j; else jobs_head = j;
    jobs_tail = j;
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}

// ================================================================== state
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;
// (the scene's last passes, post_make) a uniform block as it was when its draw was held: the draw may be made in a later frame
enum { HELD_BLOCKS = 4 };
typedef struct { uint8_t b[256]; uint32_t size; int stage, idx; } HeldBlock;
static const HeldBlock *held_blocks;

static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
} st;

// The largest index of an index buffer (restart index excluded), for bounding the vertex copy. In stereo, eye 1 runs the
// same list over the same memory (eye 0's writes are undone), so eye 0's results are reused (LARECOMP_STEREO_NO_IDX_MEMO=1: off).
static struct { const void *src; uint32_t count, isz, restart, max, gen; } idx_memo[4096];
static uint32_t idx_memo_gen = 1;
static uint32_t index_max(const void *src, uint32_t count, uint32_t isz, uint32_t restart) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_STEREO_NO_IDX_MEMO") != NULL;
    uint64_t a = (uint64_t)(uintptr_t)src;
    unsigned h = (unsigned)((a >> 2) ^ (a >> 14) ^ count * 0x9E37u) & 4095;
    if (g_eye == 1 && !off && idx_memo[h].gen == idx_memo_gen && idx_memo[h].src == src && idx_memo[h].count == count &&
        idx_memo[h].isz == isz && idx_memo[h].restart == restart)
        return idx_memo[h].max;
    uint32_t m = 0;
    if (isz == 2) { const uint16_t *q = src; for (uint32_t i = 0; i < count; i++) if (q[i] > m && q[i] != (uint16_t)restart) m = q[i]; }
    else { const uint32_t *q = src; for (uint32_t i = 0; i < count; i++) if (q[i] > m && q[i] != restart) m = q[i]; }
    if (g_eye == 0) idx_memo[h].src = src, idx_memo[h].count = count, idx_memo[h].isz = isz, idx_memo[h].restart = restart, idx_memo[h].max = m,
                    idx_memo[h].gen = idx_memo_gen;
    return m;
}

bool renderer_texture_presented(NvnTexture *t);
static bool mv_passes_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_MV_PASSES"); on = vk_mv_on() && g_vk.multiview && (!e || atoi(e) != 0); }
    return on;
}
// The bound attachments: 1 all layered (one multiview pass draws both eyes), 0 none twinned, -1 layered and shared
// ones, a layered one through a view of another layer, or a twin without an eye-1 layer (eye 1 draws it); 2 layered
// and presented ones only (the HUD clone, the window image over the scene's depth: eye 0's view only, as eye 1's
// draws into them are never shown - no eye-1 run for them)
static int mv_rt_kind(void) {
    int lay = 0, other = 0, twu = 0, pres = 0;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        if (!t) continue;
        if (!t->backend) vk_tex(t, true);
        if (vk_b_layered(t->backend) && !(st.rt.has_cview[i] && (st.rt.cview[i].setmask & 2) && st.rt.cview[i].min_layer)) lay++;
        else other++, twu += vk_tex_twinned(t), pres += renderer_texture_presented(t) && !vk_tex_twinned(t);
    }
    if (st.rt.depth) {
        NvnTexture *t = st.rt.depth;
        if (!t->backend) vk_tex(t, true);
        if (vk_b_layered(t->backend) && !(st.rt.has_dview && (st.rt.dview.setmask & 2) && st.rt.dview.min_layer)) lay++;
        else other++, twu += vk_tex_twinned(t), pres += renderer_texture_presented(t) && !vk_tex_twinned(t);
    }
    if (lay && other && other == pres && !twu) return 2;
    return lay && !other ? 1 : lay || twu ? -1 : 0;
}
// LARECOMP_XR_INBETWEEN_SHARED=skip|draw (inbetween.c; docs/af/STEREO.md "In-between frames"): an in-between's replay
// (eye 0; default skip) leaves out the draws, clears and copies whose targets are all shared (not twinned): the shadow map, the
// bloom's small passes, the HUD. Their results from the frame's own execution are still in their targets when the
// in-betweens run (the replays come after the frame's present, before the next frame's lists), as the frame's compute
// results are (CMD_DISPATCH below). draw: run them again (as up to 2026-11-20). Skipped draws still move the replay's
// cursor (interp_draw), so the next draw's record is found.
static int g_ib_shared_skip = -1;
static bool ib_shared_skip_on(void) {
    if (g_ib_shared_skip < 0) {
        const char *e = getenv("LARECOMP_XR_INBETWEEN_SHARED");
        g_ib_shared_skip = !(e && !strcmp(e, "draw"));
        LOG("[inbetween] shared passes in the in-betweens: %s (LARECOMP_XR_INBETWEEN_SHARED)\n", g_ib_shared_skip ? "left out" : "drawn again");
    }
    return g_ib_shared_skip;
}
static bool ui_over_eye_depth(void);
// (stereo) the bound depth is a twin that the pass really gets (a UI image over it has its own depth: begin_pass)
static bool rt_depth_twinned(void) { return st.rt.depth && vk_tex_twinned(st.rt.depth) && !ui_over_eye_depth(); }
static uint64_t ib_shared_skipped[3];  // (stats) draws, clears, copies left out of in-betweens
static bool ib_skip_rt(int kind) {  // kind 0 draw, 1 clear
    if (!g_interp_replaying || g_eye != 0 || !ib_shared_skip_on()) return false;
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i] && vk_tex_twinned(st.rt.color[i])) return false;
    if (rt_depth_twinned()) return false;
    if (!st.rt.ncolor && !st.rt.depth) return false;
    ib_shared_skipped[kind]++;
    return true;
}
void inbetween_shared_counts_take(uint64_t out[3]) {
    for (int i = 0; i < 3; i++) out[i] = ib_shared_skipped[i], ib_shared_skipped[i] = 0;
}
static bool eye1_skip_rt(void) {
    if (g_eye != 1) return false;
    if (g_mv_run && mv_rt_kind() >= 1) { st_skipped[0]++; return true; }  // (eye 0's multiview pass drew it)
    bool tw = false, shared = false;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) { if (vk_tex_twinned(st.rt.color[i])) tw = true; else shared = true; }
    if (st.rt.depth) { if (rt_depth_twinned()) tw = true; else shared = true; }
    if (tw && shared && !st_mixed_logged) {
        st_mixed_logged = true;
        LOG("[stereo] a pass with twinned and shared targets (the shared one is drawn by both eyes; logged once)\n");
    }
    if (!tw) st_skipped[0]++; else st_ran1++, mvs.eye1_passes += g_mv_run;
    return !tw;
}

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

// (LARECOMP_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs;
    uint64_t now = SDL_GetTicksNS();
    if (last_t && now - last_t > 50000000) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f) + present %.1f + other %.1f; %llu draws, "
            "%llu submits, compiles %d pending\n", (unsigned long long)frame, dt / 1e6, ex / 1e6, wt / 1e6, present_ns / 1e6,
            ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws), (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles));
    }
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_draws = cum_draws; l_subs = cum_submits;
}

// (the slow-frame log, slowframe.h; the game thread) running totals this file keeps anyway
void renderer_slow_counters(uint64_t *submits, uint64_t *gpu_wait_ns, uint64_t *imports) {
    *submits = __atomic_load_n(&cum_submits, __ATOMIC_RELAXED);
    *gpu_wait_ns = __atomic_load_n(&cum_wait, __ATOMIC_RELAXED);
    *imports = (uint64_t)__atomic_load_n(&gc_imported, __ATOMIC_RELAXED);
}

// LARECOMP_LOG_SKIPS=1: the skipped draws and dispatches of each stats interval by reason, and the top offenders
// (shader code addresses and content hashes, as in "[shader] slow build" / shader_variants.txt, and how long they
// have been skipped without a break). "building" for tens of seconds is a build that never finishes.
enum { SK_NO_PROGRAM, SK_NO_STAGES, SK_PROG_BUILDING, SK_PROG_FAILED, SK_PIPE_BUILDING, SK_PIPE_FAILED, SK_CS_BUILDING,
       SK_CS_FAILED, SK_TOPOLOGY, SK_DEBUG_SKIP, SK_HIDDEN, SK_DIET, SK_RING, SK_N };
static const char *const skip_names[SK_N] = {
    "no program", "program missing a stage", "program building", "program failed", "pipeline building", "pipeline failed",
    "compute building", "compute failed", "topology", "debug skip list", "hidden on purpose", "VR pass diet",
    "ring draw (colour only)"};
static int log_skips = -1;  // (-1: not read yet: the first skip reads it)
static uint64_t skip_n[SK_N];
#define SKIP_TOP 32
static struct { int why; uint64_t a, b, ha, hb, n, first_ns; } skip_top[SKIP_TOP];
static int skip_ntop;
static void skip_note(int why, bool compute) {
    if (log_skips < 0) log_skips = getenv("LARECOMP_LOG_SKIPS") && atoi(getenv("LARECOMP_LOG_SKIPS")) != 0;
    if (!log_skips) return;
    skip_n[why]++;
    const NvnProgram *p = st.program;
    uint64_t a = p ? p->stages[compute ? 5 : 0].code_addr : 0, b = p && !compute ? p->stages[1].code_addr : 0;
    int j = 0;
    while (j < skip_ntop && !(skip_top[j].why == why && skip_top[j].a == a && skip_top[j].b == b)) j++;
    if (j == skip_ntop) {
        if (skip_ntop < SKIP_TOP) skip_ntop++;
        else {  // (full: the entry skipped least this interval goes)
            j = 0;
            for (int i = 1; i < SKIP_TOP; i++) if (skip_top[i].n < skip_top[j].n) j = i;
        }
        skip_top[j].why = why; skip_top[j].a = a; skip_top[j].b = b; skip_top[j].n = 0;
        skip_top[j].ha = p ? shader_stage_hash(&p->stages[compute ? 5 : 0]) : 0;
        skip_top[j].hb = p && !compute ? shader_stage_hash(&p->stages[1]) : 0;
        skip_top[j].first_ns = SDL_GetTicksNS();
    }
    skip_top[j].n++;
}
#define SKIP(why) do { stat_skipped++; if (log_skips) skip_note(why, false); } while (0)
#define SKIP_CS(why) do { stat_skipped++; if (log_skips) skip_note(why, true); } while (0)
static void skip_log(void) {
    if (log_skips <= 0) return;
    uint64_t total = 0;
    for (int i = 0; i < SK_N; i++) total += skip_n[i];
    if (total) {
        LOG("[skips] %llu:", (unsigned long long)total);
        for (int i = 0; i < SK_N; i++) if (skip_n[i]) LOG(" %s %llu", skip_names[i], (unsigned long long)skip_n[i]);
        uint64_t now = SDL_GetTicksNS();
        bool shown[SKIP_TOP] = {0};
        for (int t = 0; t < 4; t++) {  // the top offenders of this interval
            int best = -1;
            for (int i = 0; i < skip_ntop; i++)
                if (skip_top[i].n && !shown[i] && (best < 0 || skip_top[i].n > skip_top[best].n)) best = i;
            if (best < 0) break;
            shown[best] = true;
            bool cs = skip_top[best].why == SK_CS_BUILDING || skip_top[best].why == SK_CS_FAILED;
            LOG("%s %s: %s %llx (%016llx)", t ? "," : " | top", skip_names[skip_top[best].why], cs ? "cs" : "vs",
                (unsigned long long)skip_top[best].a, (unsigned long long)skip_top[best].ha);
            if (!cs) LOG(" fs %llx (%016llx)", (unsigned long long)skip_top[best].b, (unsigned long long)skip_top[best].hb);
            LOG(" x%llu, for %llu s", (unsigned long long)skip_top[best].n,
                (unsigned long long)((now - skip_top[best].first_ns) / 1000000000ull));
        }
        LOG("\n");
    }
    memset(skip_n, 0, sizeof skip_n);
    int k = 0;  // (an offender not skipped this interval is dropped: its "for N s" starts again if it comes back)
    for (int i = 0; i < skip_ntop; i++)
        if (skip_top[i].n) { skip_top[k] = skip_top[i]; skip_top[k++].n = 0; }
    skip_ntop = k;
}

// Builds in flight (programs, graphics / compute pipelines): one still running after 10 s is logged once, with its
// shaders' code addresses. "[shader] slow build" only comes when a build finishes, so one that never does (its draws
// or dispatches skipped for good, compile 0 in the stats) left no trace.
#define BUILDS_MAX 64
static pthread_mutex_t builds_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { const char *what; uint64_t c0, c1, t0; bool logged; } builds[BUILDS_MAX];
static int build_begin(const char *what, uint64_t c0, uint64_t c1) {
    pthread_mutex_lock(&builds_lock);
    int s = 0;
    while (s < BUILDS_MAX && builds[s].what) s++;
    if (s < BUILDS_MAX) { builds[s].what = what; builds[s].c0 = c0; builds[s].c1 = c1; builds[s].t0 = SDL_GetTicksNS(); builds[s].logged = false; }
    pthread_mutex_unlock(&builds_lock);
    return s < BUILDS_MAX ? s : -1;
}
static void build_end(int s) {
    if (s < 0) return;
    pthread_mutex_lock(&builds_lock);
    builds[s].what = NULL;
    pthread_mutex_unlock(&builds_lock);
}
static void builds_check(void) {
    uint64_t now = SDL_GetTicksNS();
    pthread_mutex_lock(&builds_lock);
    for (int s = 0; s < BUILDS_MAX; s++) {
        if (!builds[s].what || builds[s].logged || now - builds[s].t0 < 10000000000ull) continue;
        builds[s].logged = true;
        LOG("[shader] still building after %llu s: %s %llx %llx\n", (unsigned long long)((now - builds[s].t0) / 1000000000ull),
            builds[s].what, (unsigned long long)builds[s].c0, (unsigned long long)builds[s].c1);
    }
    pthread_mutex_unlock(&builds_lock);
}

static uint64_t stat_clear_folded;  // (LARECOMP_VR_CLEAR_FOLD) clears made load ops
static uint64_t stat_pclr[4];  // (LARECOMP_VR_CLEAR_DEFER) deferred, folded into a pass, made as their own pass, dropped
const char *renderer_stats(void) {
    skip_log();
    builds_check();
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    int compiles = atomic_exchange(&stat_compiles, 0);
    hud_compiles += (uint64_t)compiles;
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu passes, %llu dispatches, %llu flushes, wait %.0fms, compile %d, fbcopy %llu, upload %.1fMB, "
             "deferred %llu, snap %lluKB/%llu",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes, (double)stat_wait_ns / 1e6,
             compiles, (unsigned long long)stat_feedback_copies, (double)stat_upload_bytes / 1048576.0,
             (unsigned long long)__atomic_exchange_n(&stat_deferred, 0, __ATOMIC_RELAXED), (unsigned long long)(stat_snap_bytes >> 10),
             (unsigned long long)stat_snap_copies);  // (overlap: SyncWaits returned early; storage copies made)
    stat_feedback_copies = stat_upload_bytes = stat_snap_bytes = stat_snap_copies = 0;
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
        cr_stats();
        if (vr_saving(VR_CLEAR_FOLD)) {  // (every 10th stats line) the held pass begins since the last one
            static uint64_t prev[3];
            static int n;
            uint64_t c[3];
            if (n++ % 10 == 0) {
                rec_held_stats(c);
                LOG("[diet] clear fold: %llu passes begun, %llu empty passes not recorded, %llu clears made load ops\n",
                    (unsigned long long)(c[0] - prev[0]), (unsigned long long)(c[1] - prev[1]), (unsigned long long)stat_clear_folded);
                memcpy(prev, c, sizeof c);
                stat_clear_folded = 0;
                if (vr_saving(VR_CLEAR_DEFER))
                    LOG("[diet] clear defer: %llu clears of passes with nothing else deferred: %llu became a later pass's load op, %llu were "
                        "made as their own pass, %llu dropped (cleared again, the pass cleared itself, or the image re-made)\n",
                        (unsigned long long)stat_pclr[0], (unsigned long long)stat_pclr[1], (unsigned long long)stat_pclr[2],
                        (unsigned long long)stat_pclr[3]);
                memset(stat_pclr, 0, sizeof stat_pclr);
            }
        }
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        RecStats rs;  // (the recorder's counters for this interval: record.c)
        rec_stats_take(&rs);
        prof_submit = rs.submit_ns;
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6);
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 4096; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        if (gc_shift) {
            snprintf(stats_text + n, sizeof stats_text - n, " | heap chunks %d imported (%llu MB), %llu misses", gc_imported,
                     (unsigned long long)gc_imported_bytes >> 20, (unsigned long long)stat_gc_misses);
            n = strlen(stats_text);
            heap_lazy_stats(stats_text + n, sizeof stats_text - n);
            n = strlen(stats_text);
            if (gc_lazy) {
                snprintf(stats_text + n, sizeof stats_text - n, ", pointer scans %llu (%.2f MB), %llu skipped",
                         (unsigned long long)prof_scan_calls, prof_scan_bytes / 1048576.0, (unsigned long long)prof_scan_skipped);
                n = strlen(stats_text);
            }
            prof_scan_calls = prof_scan_bytes = prof_scan_skipped = 0;
        }
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu | pace %s, %llu frames over", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu, pace_is_slow() ? "30" : "60", (unsigned long long)pace_frames_over());
        stat_counters_gpu = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied, %llu queries %.2f ms, %llu pages written",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            extern uint64_t prof_tex_watch_skips;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu", (unsigned long long)prof_tex_watch_skips);
            prof_tex_watch_skips = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | const blocks %s: %llu reused %llu copied", cbuf_lean() ? "lean" : "full",
                     (unsigned long long)prof_cb_reused, (unsigned long long)prof_cb_copied);
            prof_cb_reused = prof_cb_copied = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | hook pass %llu draws, %llu with known textures",
                     (unsigned long long)prof_hook_draws, (unsigned long long)prof_hook_known);
            prof_hook_draws = prof_hook_known = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | key memo %s: program %llu pipeline %llu of %llu", key_memo_on() ? "on" : "off",
                     (unsigned long long)prof_prog_memo, (unsigned long long)prof_pipe_memo, (unsigned long long)prof_key_draws);
            prof_prog_memo = prof_pipe_memo = prof_key_draws = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | sets (reuse %s, batch %s, recycle %s): %llu reused %llu written, %llu allocated"
                     " (%llu new from the pools in %llu calls), pool resets %llu %.2f ms%s",
                     set_reuse_on() ? "on" : "off", rec_set_batch() ? "on" : "off", rec_set_recycle() ? "on" : "off",
                     (unsigned long long)prof_sets_reused, (unsigned long long)prof_sets_new, (unsigned long long)rs.set_allocs,
                     (unsigned long long)rs.sets_fresh, (unsigned long long)rs.set_calls, (unsigned long long)rs.pool_resets,
                     rs.pool_reset_ns / 1e6, rec_on() ? " (on the recorder)" : "");
            prof_sets_reused = prof_sets_new = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | slot wait %.1f ms", prof_slot_wait / 1e6);
            prof_slot_wait = 0;
            n = strlen(stats_text);
            // the recorder thread (record.c): packets queued, the translating thread's time queuing them, the recorder's
            // time making the calls, and the waits on it (drain: ImGui / idle waits; seq: GPU waits that had to wait for a
            // submission to be handed to the driver first; present: the next frame's acquire waiting for the last present;
            // full: the ring full)
            snprintf(stats_text + n, sizeof stats_text - n, " | recorder %s: %llu packets (%.1f MB) enqueue %.1f ms, busy %.1f ms (%llu wakes), waits:"
                     " drain %llux %.1f ms, seq %llux %.1f ms, present %llux %.1f ms, full %llux %.1f ms, pipes %llux %.1f ms, dropped %llu",
                     rec_on() ? "on" : "off", (unsigned long long)rs.packets, rs.bytes / 1048576.0, rs.enqueue_ns / 1e6, rs.busy_ns / 1e6,
                     (unsigned long long)rs.wakeups, (unsigned long long)rs.drains, rs.drain_ns / 1e6, (unsigned long long)rs.seq_waits,
                     rs.seq_wait_ns / 1e6, (unsigned long long)rs.present_waits, rs.present_wait_ns / 1e6, (unsigned long long)rs.full_waits,
                     rs.full_ns / 1e6, (unsigned long long)rs.pipe_waits, rs.pipe_wait_ns / 1e6, (unsigned long long)rs.draws_dropped);
        }
        {   // GPU time per frame by part (see gpu_timer_add), CPU waits per frame by place (device.c g_vk_frame_waits)
            static uint64_t lw[4];
            uint64_t dw[4];
            for (int i = 0; i < 4; i++) {  // ([2], [3]: the recorder's)
                uint64_t v = __atomic_load_n(&g_vk_frame_waits[i], __ATOMIC_RELAXED);
                dw[i] = v - lw[i], lw[i] = v;
            }
            double nf = prof_wframes ? (double)prof_wframes : 1, np = dw[3] ? (double)dw[3] : 1;
            double gap = ((double)prof_span - (double)prof_gpu - (double)prof_win) / nf / 1e6;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | gpu/frame game %.1f window %.1f span %.1f gap %.1f ms (%llu frames)"
                     " | cpu wait/frame slot %.1f acquire %.1f present %.1f ms",
                     prof_gpu / nf / 1e6, prof_win / nf / 1e6, prof_span / nf / 1e6, prof_wframes ? gap : 0.0,
                     (unsigned long long)prof_wframes, dw[0] / np / 1e6, dw[1] / np / 1e6, dw[2] / np / 1e6);
            prof_win = prof_span = prof_wframes = 0;
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    hud_draws += stat_draws, hud_passes += stat_passes, hud_dispatches += stat_dispatches;  // (renderer_hud's totals)
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_flushes = stat_wait_ns = 0;
    return stats_text;
}

// Show advanced information (hud_stats.h): the counters add up in renderer_stats each time it empties them; GPU memory
// is this process's use of the device-local heaps (VK_EXT_memory_budget's, through VMA; without it VMA's own blocks)
void renderer_hud(RendererHud *r) {
    extern int g_vk_tex_live;
    extern uint64_t g_vk_tex_live_bytes;
    r->draws = hud_draws + stat_draws, r->passes = hud_passes + stat_passes, r->dispatches = hud_dispatches + stat_dispatches;
    r->compiles = hud_compiles + (uint64_t)atomic_load(&stat_compiles), r->compile_ms = -1;
    r->textures = g_vk_tex_live, r->texture_bytes = g_vk_tex_live_bytes;
    r->gpu_bytes = 0;
    if (g_vk.vma) {
        const VkPhysicalDeviceMemoryProperties *mp;
        vmaGetMemoryProperties(g_vk.vma, &mp);
        VmaBudget b[VK_MAX_MEMORY_HEAPS];
        vmaGetHeapBudgets(g_vk.vma, b);
        for (uint32_t i = 0; i < mp->memoryHeapCount; i++)
            if (mp->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) r->gpu_bytes += b[i].usage;
    }
    r->gpu_name = g_vk.props.deviceName, r->backend = "Vulkan";
}

static void st_defaults(void) {
    memset(&st, 0, sizeof st);
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

static VkPipeline pipe_resolve(void *obj, bool wait);
void vk_exec_init(void) {
    prof = getenv("LARECOMP_VK_PROF") != NULL;
    if (prof) prof_up_ns = 0;
    // the GPU timer (LARECOMP_VK_GPU_TIMER=0: off - dynamic resolution then goes by the frame times)
    const char *gt = getenv("LARECOMP_VK_GPU_TIMER");
    if (g_vk.ts_bits && g_vk.props.limits.timestampComputeAndGraphics && g_vk.props.limits.timestampPeriod > 0 && !(gt && !atoi(gt))) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 3};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    gpu_timer_on = prof_qp != VK_NULL_HANDLE;
    LOG("[vk] GPU timer %s (dynamic resolution goes by %s)\n", gpu_timer_on ? "on" : "off", gpu_timer_on ? "GPU time" : "frame times");
    st_defaults();
    // The heap's chunk / lazy decision now, on this thread, before the render thread and the build workers exist:
    // they read gc_shift / gc_lazy directly (a buffer copy can come before any shader was translated)
    gmem_chunk_shift();
    // The branch stacks' form (shader.h maxwell_glsl_stack_vars): variables on Intel, arrays elsewhere (Mali's
    // build of the variables form never finished, #526). LARECOMP_VK_STACK_ARRAYS=1 / =0 overrides. The caches key on
    // the GLSL text (SPIR-V) and the driver's hash of the SPIR-V (pipelines), so the other form's binaries aren't reused.
    const char *sa = getenv("LARECOMP_VK_STACK_ARRAYS");
    maxwell_glsl_stack_vars = sa ? atoi(sa) == 0 : g_vk.props.vendorID == 0x8086;
    LOG("[vk] shader branch stacks as %s (%s)\n", maxwell_glsl_stack_vars ? "variables" : "arrays",
        sa ? "LARECOMP_VK_STACK_ARRAYS" : "default for this GPU");
    // Structured shaders (static branch stacks + goto elimination instead of the pc-loop, translate.c) by default where
    // they were measured: Mali (Arm's driver, Mesa's PanVK), Adreno (Turnip), NVIDIA and Intel. The pc-loop keeps every
    // guest register live across the whole shader: ReTri #210's UHD Graphics (i3-1215U, Windows driver 101.7088) needed
    // 20-45 ms of GPU time per frame at half resolution with it, and ReTri has had them on NVIDIA since its #197.
    // AMD stays on the pc-loop: upstream #1079 (lost devices on an RX 9070 XT) suspects its AMD shader-build change.
    // LARECOMP_VK_STATIC_STACKS=1 LARECOMP_VK_STRUCTURE=1 turn them on elsewhere, =0 off anywhere.
    maxwell_glsl_structured = g_vk.props.vendorID == 0x13B5 || g_vk.props.vendorID == 0x5143 ||
                              g_vk.props.vendorID == 0x10DE || g_vk.props.vendorID == 0x8086;  // (Arm, Qualcomm, NVIDIA, Intel)
    // VR: the tiled lights' culling sees one wide frustum per tile, not the game camera's tiles (translate.c
    // light_tiles_fix; the eyes look tiles up through their own projections). LARECOMP_VR_LIGHT_TILES=0: the game's.
    {
        const char *lt = getenv("LARECOMP_VR_LIGHT_TILES");
        maxwell_vr_light_tiles = stereo_wanted() && !(lt && atoi(lt) == 0);
        if (stereo_wanted()) LOG("[vk] VR light tiles: %s\n", maxwell_vr_light_tiles ? "one wide frustum per tile" : "the game's (LARECOMP_VR_LIGHT_TILES=0)");
    }
    // (Structuring needs both: translate.c only structures shaders whose stacks were made static.)
    const char *se = getenv("LARECOMP_VK_STRUCTURE"), *sse = getenv("LARECOMP_VK_STATIC_STACKS");
    const bool st_on = se ? atoi(se) != 0 : maxwell_glsl_structured, ss_on = sse ? atoi(sse) != 0 : maxwell_glsl_structured;
    LOG("[vk] structured shaders %s (structure %s by %s, static stacks %s by %s)\n", st_on && ss_on ? "on" : "off",
        st_on ? "on" : "off", se ? "LARECOMP_VK_STRUCTURE" : "default for this GPU", ss_on ? "on" : "off",
        sse ? "LARECOMP_VK_STATIC_STACKS" : "default for this GPU");
    // c1 inlined and the hot constant buffer words as push constants by default on Mali and Adreno. Mesa's PanVK reads
    // constant buffers from memory every time. Turnip loads them into its constant file in a per-draw preamble, which
    // push constants shorten (the field's main lit pass on an Adreno 643: 7.52 -> 6.66 ms, preamble 386 -> 304
    // instructions). LARECOMP_VK_INLINE_C1 / LARECOMP_VK_PUSH_CB =1 / =0 override.
    // The push constants, not on Qualcomm's own driver (#779: Adreno X2-90, Windows driver E17.52.12.00). With words in
    // both stages most of the picture was black; with fragment words alone (LARECOMP_VK_PUSH_VS=0) the world drew but
    // the file select's text didn't. Without them everything drew. c1 inlined stays on: those runs had it.
    maxwell_glsl_push = g_vk.props.vendorID == 0x13B5 || g_vk.props.vendorID == 0x5143;  // (Arm, Qualcomm)
    maxwell_glsl_push_cb = g_vk.driver_id != VK_DRIVER_ID_QUALCOMM_PROPRIETARY;
    const char *pe = getenv("LARECOMP_VK_PUSH_CB");
    LOG("[vk] constant-buffer push constants %s (%s)\n", (pe ? atoi(pe) != 0 : maxwell_glsl_push && maxwell_glsl_push_cb) ? "on" : "off",
        pe ? "LARECOMP_VK_PUSH_CB" : maxwell_glsl_push_cb ? "default for this GPU" : "Qualcomm's driver");
    {   // fragment quad xor shuffles through derivatives (shader.h maxwell_glsl_quad_deriv) where the driver has no subgroup
        // operations in fragment shaders: Turnip on Adreno 6xx lists compute only, and the shaders' subgroupShuffleXor
        // hung the GPU in Marin and Tarin's house (the lit pass behind the depth prepass; Retroid Pocket 5, Adreno 650).
        // LARECOMP_VK_QUAD_DERIV=1 / =0 overrides.
        VkPhysicalDeviceSubgroupProperties sgp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sgp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        bool frag = (sgp.supportedStages & VK_SHADER_STAGE_FRAGMENT_BIT) && (sgp.supportedOperations & VK_SUBGROUP_FEATURE_SHUFFLE_BIT);
        const char *qe = getenv("LARECOMP_VK_QUAD_DERIV");
        maxwell_glsl_quad_deriv = qe ? atoi(qe) != 0 : !frag;
        // Where the driver has quad operations in fragment shaders, fragment quad xors are quad swaps (ReTri #147:
        // subgroup shuffles left the helper invocations out on RADV / RDNA4). Tested on RADV, Mesa 26.3.1, RX 9070 XT
        // (in EoW) and an RTX 3080 Ti, NVIDIA 610.88 (LAS). LARECOMP_VK_QUAD_OPS=0: subgroup shuffles as before.
        const char *qo = getenv("LARECOMP_VK_QUAD_OPS");
        maxwell_glsl_quad_ops = !maxwell_glsl_quad_deriv && (qo ? atoi(qo) != 0 : frag && (sgp.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT));
        LOG("[vk] fragment quad shuffles %s (%s; subgroup stages %#x, operations %#x)\n",
            maxwell_glsl_quad_deriv ? "through derivatives" : maxwell_glsl_quad_ops ? "as quad swaps" : "as subgroup shuffles",
            qe ? "LARECOMP_VK_QUAD_DERIV" : qo ? "LARECOMP_VK_QUAD_OPS" :
            frag ? "the driver has them in fragment shaders" : "the driver has no subgroups in fragment shaders",
            sgp.supportedStages, sgp.supportedOperations);
        // (translate.c quad_lod) the LOD of discarding shaders' samples from the quad's live pixels: needs ballots too.
        // Off by default on Adreno and Mali until it has run on one (#1022: tested on RADV, NVIDIA and Metal); a ballot
        // and three shuffles in every shader whose pixels can leave early, and shuffles in fragment shaders already
        // hung Turnip on the 6xx. LARECOMP_VK_QUAD_LOD=1 / =0 overrides.
        const char *ql = getenv("LARECOMP_VK_QUAD_LOD");
        bool ql_gpu = g_vk.props.vendorID != 0x5143 && g_vk.props.vendorID != 0x13B5;  // (Qualcomm, Arm)
        bool ql_ok = frag && (sgp.supportedOperations & VK_SUBGROUP_FEATURE_BALLOT_BIT);
        maxwell_glsl_quad_lod = ql_ok && (ql ? atoi(ql) != 0 : ql_gpu);
        LOG("[vk] discarding shaders' sample LOD from the quad's live pixels: %s\n",
            getenv("LARECOMP_NO_QUAD_LOD") ? "off (LARECOMP_NO_QUAD_LOD)" :
            !ql_ok || maxwell_glsl_quad_deriv ? "off (no fragment ballots / shuffles)" :
            ql ? (maxwell_glsl_quad_lod ? "on (LARECOMP_VK_QUAD_LOD)" : "off (LARECOMP_VK_QUAD_LOD)") :
            maxwell_glsl_quad_lod ? "on" : "off (default for this GPU: not yet tested)");
    }
    {   // the HSV recolour behind a specialization constant (shader.h maxwell_glsl_tint_branch), by default on Adreno and
        // Mali: unused, its code still cost Turnip 40% of the house's lit pass (720p, Adreno 650: 8.3 -> 5.0 ms without
        // it); draws with a Cosmetics colour use the pipeline's RECOLOUR variant (draw). LARECOMP_VK_TINT_BRANCH overrides.
        const char *te = getenv("LARECOMP_VK_TINT_BRANCH");
        maxwell_glsl_tint_branch = te ? atoi(te) != 0 : g_vk.props.vendorID == 0x5143 || g_vk.props.vendorID == 0x13B5;
        LOG("[vk] recolour variants %s (%s)\n", maxwell_glsl_tint_branch ? "on" : "off", te ? "LARECOMP_VK_TINT_BRANCH" : "default for this GPU");
    }
    {   // late depth for discarding fragment shaders (shader.h maxwell_glsl_late_depth): Turnip on Adreno 7xx (Retroid
        // Pocket 6, Adreno 740: black specks along the grass edges in Mabe Village while the camera moved; the 650 is
        // fine). LARECOMP_VK_LATE_DEPTH=0 / 1 overrides.
        const char *name = strstr(g_vk.props.deviceName, "Adreno (TM) ");
        int gen = name ? atoi(name + 12) / 100 : 0;
        const char *le = getenv("LARECOMP_VK_LATE_DEPTH");
        maxwell_glsl_late_depth = le ? atoi(le) != 0 : g_vk.driver_id == VK_DRIVER_ID_MESA_TURNIP && gen >= 7;
        LOG("[vk] late depth in discarding shaders %s (%s)\n", maxwell_glsl_late_depth ? "on" : "off",
            le ? "LARECOMP_VK_LATE_DEPTH" : "default for this GPU");
    }
    // fmin / fmax / saturate as the GPU's min / max / clamp (shader.h maxwell_glsl_fast_minmax) by default on Android,
    // where the fork it comes from measured it on Adreno (Turnip and Qualcomm's driver: the lit pass 1717 -> 1637
    // instructions). LARECOMP_VK_FAST_MINMAX=1 turns it on elsewhere, =0 off anywhere.
    const char *fm = getenv("LARECOMP_VK_FAST_MINMAX");
#ifdef __ANDROID__
    maxwell_glsl_fast_minmax = fm ? atoi(fm) != 0 : true;
#else
    maxwell_glsl_fast_minmax = fm && atoi(fm) != 0;
#endif
    LOG("[vk] fast min / max %s (%s)\n", maxwell_glsl_fast_minmax ? "on" : "off", fm ? "LARECOMP_VK_FAST_MINMAX" : "default here");
    // The command buffers of every slot, from the pool, before the recorder thread exists: from then on the pool and
    // the buffers are the recorder's (begun, recorded, ended and submitted in packet order)
    for (int i = 0; i < SUBS; i++) {
        VkCommandBuffer cbs[2];
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_vk.pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cbs));
        subs[i].main = cbs[0];
        subs[i].upload = cbs[1];
    }
    rec_set_pipe_resolver(pipe_resolve);
    rec_init(prof != 0);
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_ui(NvnTexture *t);  // (textures.c: VR mode, a UI image at its own scale)
void renderer_get_alloc_scale(float *ax, float *ay);
void renderer_texture_fraction(NvnTexture *t, float *fx, float *fy);  // (textures.c: the part the contents occupy)
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static float tex_sc[2][64][2];
static float tex_fr[2][64][2];  // per bound texture slot: the part of the texture the contents occupy (Dynamic)
static uint32_t tex_wh[2][64][2];

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static int debug_pass_no;

// A draw's vertex layout. Without dynamic vertex input it is copied into the PipeKey (each layout its own pipeline);
// with it (g_vk.vids) the key leaves it out and draw_ sets it (vkCmdSetVertexInputEXT) when it changes.
typedef struct {
    uint32_t attr_mask, used_streams;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t stride[17], divisor[17];  // divisor 0: per vertex; else per instance
} VtxLayout;

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are always bound (sharing identical sets within a submission was tried: a third matched, but
// comparing them cost more than allocating and writing them on NVIDIA; with dynamic uniform buffers most sets repeat
// their program's previous one, which stage_set keeps: "set reuse").
// LARECOMP_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16, SS_VI = 1 << 17 };
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    const void *pipe;   // the Pipe bound (a building one has no handle yet: WAIT_PIPES)
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[3];
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17];
    VtxLayout vi;  // (dynamic vertex input)
} ss;
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; }
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = getenv("LARECOMP_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

// ---- (LARECOMP_VR_CLEAR_DEFER) clears of a pass with nothing else in it wait for the next pass on the same attachment,
// and become its load op there: one pass instead of two. A pass that cleared and drew nothing (the held begin of
// LARECOMP_VR_CLEAR_FOLD, which this needs, taken back at its end) leaves an entry per cleared attachment: its view,
// view mask and area, and the clear value. The next pass with that attachment, the same view and view mask (a
// multiview clear covers both layers, a single-layer pass one) and the same area takes the clear as its load op
// (a CLEAR load op of its own replaces it). Anything else that may touch the texture makes the clear first, as the
// pass it was: a draw or dispatch sampling it, a copy from or into it, an upload, a read-back, the eye composite (the
// eye post hook and the Surroundings capture read images directly), and the end of each list run (the present, the
// eye images). A texture re-made or freed in between drops its entry (its contents are gone anyway).
static __typeof__(st.rt) pass_rt;  // (VR pass diet, merge: the open pass's attachments as bound)
typedef struct { NvnTexture *t; TexBackend *b; VkImage img; VkImageView view; uint32_t vm, w, h; int slot; VkClearValue cv; } PClear;
static PClear pclr[16];
static int npclr;
static bool pclr_take(void);
static int npclr_take_state(void) {  // (the pass log) 0 recorded, 1 recorded for its clears, 2 not recorded, 3 its clears deferred
    int h = rec_held_state();
    return h == 1 && vr_saving(VR_CLEAR_DEFER) ? 3 : h;
}
static void pclr_make(int i) {  // (outside any pass) entry i as the pass it was, then gone
    PClear p = pclr[i];
    pclr[i] = pclr[--npclr];
    if (!p.t->backend || p.t->backend != p.b || p.b->image != p.img) { stat_pclr[3]++; return; }  // (re-made: nothing to clear)
    VkCommandBuffer cb = vk_cmd();
    vk_barrier_ex(cb, true);
    VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = p.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                   .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = p.cv};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {p.w, p.h}}, .layerCount = 1, .viewMask = p.vm,
                          .colorAttachmentCount = p.slot < 8 ? 1 : 0, .pColorAttachments = p.slot < 8 ? &a : NULL,
                          .pDepthAttachment = p.slot == 8 ? &a : NULL, .pStencilAttachment = p.slot == 9 ? &a : NULL};
    rec_CmdBeginRendering(cb, &ri);
    rec_CmdEndRendering(cb);
    vk_barrier_ex(cb, true);
    stat_pclr[2]++;
    if (pl_any()) pl_note("deferred clear made %06x slot %d vm=%u", (unsigned)((uintptr_t)p.t & 0xffffff), p.slot, p.vm);
}
static void vk_end_pass_at(int line);
static void pclr_flush_tex(NvnTexture *t) {  // t is about to be read or written outside a pass's attachments
    if (!npclr || !t) return;
    for (int i = npclr - 1; i >= 0; i--)
        if (pclr[i].t == t) {
            vk_end_pass_at(1);
            st.rt_dirty = true;
            pclr_make(i);
        }
}
static void pclr_flush_all(void) {
    if (!npclr) return;
    vk_end_pass_at(1);
    st.rt_dirty = true;
    while (npclr) pclr_make(npclr - 1);
}
static void pclr_flush_program(ShaderInfo *vi, ShaderInfo *fi);  // (below the texture lookups)
void vk_pclr_texture_destroyed(NvnTexture *t) {
    for (int i = npclr - 1; i >= 0; i--) if (pclr[i].t == t) pclr[i] = pclr[--npclr], stat_pclr[3]++;
}
// (begin_pass) attachment t of the new pass, as `a` (slot as in PClear): its deferred clear becomes the load op, or is made first
static void pclr_attach(NvnTexture *t, int slot, VkRenderingAttachmentInfo *a, uint32_t vm, uint32_t w, uint32_t h) {
    for (int i = npclr - 1; i >= 0; i--) {
        PClear *p = &pclr[i];
        if (p->t != t) continue;
        bool same = p->slot == slot && p->view == a->imageView && p->vm == vm && p->w == w && p->h == h && p->b == t->backend &&
                    p->b->image == p->img;
        if (same && a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
            a->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, a->clearValue = p->cv;
            pclr[i] = pclr[--npclr];
            stat_pclr[1]++;
            if (pl_any()) pl_note("deferred clear folded %06x slot %d", (unsigned)((uintptr_t)t & 0xffffff), slot);
        } else if (same && a->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
            pclr[i] = pclr[--npclr];  // (the pass clears the whole area itself)
            stat_pclr[3]++;
        } else if (p->slot == slot) {
            pclr_make(i);  // (another view, mask or area of it: the clear as it was, first)
        }
    }
}
static void pclr_make_tex(NvnTexture *t) {  // (outside a pass) t's deferred clears, as they were
    for (int i = npclr - 1; i >= 0; i--) if (pclr[i].t == t) pclr_make(i);
}
// (vk_end_pass) a held begin with clears and nothing else: taken back, its clears deferred. false: nothing taken
static bool pclr_take(void) {
    if (!vr_saving(VR_CLEAR_DEFER) || rec_held_state() != 1) return false;
    VkRenderingInfo ri;
    VkRenderingAttachmentInfo ca[8], d, sa;
    if (!rec_held_take(&ri, ca, &d, &sa)) return false;
    if (ri.renderArea.offset.x || ri.renderArea.offset.y || ri.layerCount != 1) {  // (not expected: as it was)
        rec_CmdBeginRendering(vk_cmd(), &ri);
        rec_CmdEndRendering(vk_cmd());
        return true;
    }
    for (int k = 0; k < (int)ri.colorAttachmentCount + 2; k++) {
        int slot = k < (int)ri.colorAttachmentCount ? k : k == (int)ri.colorAttachmentCount ? 8 : 9;
        const VkRenderingAttachmentInfo *a = slot < 8 ? &ri.pColorAttachments[slot] : slot == 8 ? ri.pDepthAttachment : ri.pStencilAttachment;
        NvnTexture *t = slot < 8 ? pass_rt.color[slot] : pass_rt.depth;
        if (!a || !a->imageView || a->loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR || !t || !t->backend) continue;
        PClear e = {t, t->backend, ((TexBackend *)t->backend)->image, a->imageView, ri.viewMask, ri.renderArea.extent.width,
                    ri.renderArea.extent.height, slot, a->clearValue};
        int j = 0;
        while (j < npclr && !(pclr[j].t == t && pclr[j].slot == slot && pclr[j].view == e.view && pclr[j].vm == e.vm && pclr[j].w == e.w &&
                              pclr[j].h == e.h)) j++;
        if (j < npclr) { pclr[j] = e; stat_pclr[3]++; continue; }  // (cleared again, nothing in between: the later one)
        if (npclr == (int)(sizeof pclr / sizeof pclr[0])) pclr_make(0);
        pclr[npclr++] = e;
        stat_pclr[0]++;
    }
    return true;
}
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static void vk_end_pass_at(int line) {
    if (!in_pass) return;
    if (prof && line < 4096) prof_end_line[line]++;
    if (pl_any()) pl_pass_end(npclr_take_state());  // (before the end: whether the held begin is recorded)
    if (!pclr_take()) rec_CmdEndRendering(vk_cmd());
    in_pass = false;
    if (g_debug_frame && pass_rt.ncolor && pass_rt.color[0] && pass_rt.color[0]->backend) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = getenv("LARECOMP_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        int no = debug_pass_no++;
        for (int ve = 0; ve < (pass_view_mask ? 2 : 1); ve++) {  // (a multiview pass: both eyes' layers, as passes of eye 0 / 1)
        int eye = pass_view_mask ? ve : g_eye;
        if (multi) snprintf(path, sizeof path, "build/pass_%llu_%03d_e%d%s.png", (unsigned long long)debug_pass_frame, no, eye, pass_view_mask ? "m" : "");
        else if (g_eye >= 0) snprintf(path, sizeof path, "build/pass_%03d_e%d%s.png", no, eye, pass_view_mask ? "m" : "");
        else snprintf(path, sizeof path, "build/pass_%03d.png", no);
        extern uint32_t vk_debug_save_layer;
        vk_debug_save_layer = pass_view_mask ? (uint32_t)ve : vk_b_layer(pass_rt.color[0]->backend);  // (multiview storage: the eye's layer)
        {
            const TexBackend *db = pass_rt.color[0]->backend;
            LOG("[dbgpass] %s: %d color, first %ux%u fmt %#x %p (mv2 %d twinned %d layer %u), depth %p (twinned %d)\n", path, pass_rt.ncolor,
                pass_rt.color[0]->width, pass_rt.color[0]->height, pass_rt.color[0]->format, (void *)pass_rt.color[0], db->mv2,
                vk_tex_twinned(pass_rt.color[0]), vk_debug_save_layer, (void *)pass_rt.depth, pass_rt.depth ? vk_tex_twinned(pass_rt.depth) : -1);
        }
        renderer_save_texture_tex(pass_rt.color[0]->backend, path);
        vk_debug_save_layer = 0;
        }
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }
// The part of a level extent `e` a scalable image's contents occupy (Dynamic resolution: drawn at scale `sc` into an
// image allocated at scale `al`, the top-left part); the whole extent otherwise.
static int content_extent(int e, bool scalable, float sc, float al) {
    if (!scalable || sc == al || al <= 0) return e;
    int c = (int)lroundf(e * sc / al);
    return c < 1 ? 1 : c > e ? e : c;
}

static float depth_cleared = 1;  // what the game last cleared a depth target to
static bool ui_over_eye_depth(void) {
    if (!st.rt.ncolor || !st.rt.color[0] || !renderer_texture_ui(st.rt.color[0])) return false;
    const TexBackend *c = st.rt.color[0]->backend, *d = vk_tex(st.rt.depth, true);
    return c && d && (c->width != d->width || c->height != d->height);
}

static bool heap_whole_userptr(void);
static void begin_pass(void) {
    if (in_pass && !st.rt_dirty) return;
    if (in_pass && vr_diet(DIET_MERGE) && !memcmp(&pass_rt, &st.rt, sizeof pass_rt)) {
        // (VR pass diet) the same attachments with nothing in between (copies, dispatches, feedback snapshots and
        // uploads end the pass): the draw joins the open pass - no barrier, tile load / store or binning of its own
        st.rt_dirty = false;
        vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
        if (pl_any()) pl_pass(g_eye, pass_view_mask, true, 0, NULL, NULL, NULL, pass_w, pass_h);
        return;
    }
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each pass its own submission)
    else {
        // Submit the frame in chunks (as Metal, renderer.m begin_pass): the game puts a whole frame in one command
        // list and waits for its fence early in the next frame, so with one submission per list the GPU sat idle
        // while the list was translated, and the game's wait covered translation + GPU time - with the render thread
        // the translation left the game thread but came back as that wait. LARECOMP_CHUNK_PASSES=<n>: a submission
        // every n render passes (0 = one per list). Default 8 with the render thread (RTX 3080 Ti + i9, Field_11C:
        // gpu wait 0.6 -> 0.25 ms, game thread busy 3.4-3.5 ms vs 4.9 without the render thread); without it,
        // off (chunks cost that thread 0.1-0.3 ms there). Also off by default while the whole heap is one userptr
        // import (heap_whole_userptr): amdgpu checks all of its pages again on every submission, ~5 ms each for the
        // 3.2 GB heap, so ten chunks a frame cost ~50 ms (issue #92: RX 6800 XT, 12 fps at the title screen, where
        // 0c26936 - one submission per list - got 29-41).
        static int chunk = -1;
        static bool chunk_env;
        if (chunk < 0) {
            extern bool rq_on(void);
            const char *e = getenv("LARECOMP_CHUNK_PASSES");
            chunk_env = e != NULL;
            // Adreno: one submission per list. Turnip on an Adreno 650 hung the GPU (VK_ERROR_DEVICE_LOST) at the
            // opening's bloom passes at 720p (render scale 0.667) with 8-pass chunks, and every submission there ends in
            // a flush and an idle gap: the house at 720p, GPU frame 19.5 -> 17.0 ms (Retroid Pocket 5).
            // Not in the VR mode: the Steam Frame (Turnip, Adreno 750) was measured and tuned with the 8-pass chunks
            // (docs/af/PASSES.md: the idle gap, the frame end), and one submission per list there is not measured yet.
            chunk = e ? atoi(e) : rq_on() && (g_vk.props.vendorID != 0x5143 || stereo_wanted()) ? 8 : 0;
        }
        int c = chunk;
        if (c > 0 && !chunk_env && heap_whole_userptr()) {  // (decided at boot: asked here, not cached before it)
            static bool logged;
            if (!logged) { logged = true; LOG("[vk] submission chunks off: the guest heap is one userptr import (AMD)\n"); }
            c = 0;
        }
        if (c > 0 && ++passes_in_sub >= c) renderer_submit();
    }
    st.rt_dirty = false;
    VkCommandBuffer cb = vk_cmd();
    vk_barrier_ex(cb, true);  // passes, copies and dispatches see each other's results
    gw_inval_done(vk_completed_seq());  // (non-coherent heap: the GPU's finished writes)
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
    }
    if (g_gpuprof_frame) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        // (color: the game's size for the target; drawn: what is rendered - the render scale applied, as the pass's area)
        const TexBackend *tb = t0 ? t0->backend : NULL;
        float dsx = tb && tb->scalable ? tb->sx : 1, dsy = tb && tb->scalable ? tb->sy : 1;
        gp_mark(cb, "e%d pass: %d color %ux%u (drawn %.0fx%.0f) fmt %#x, depth %s", g_eye, st.rt.ncolor, t0 ? t0->width : 0,
                t0 ? t0->height : 0, t0 ? t0->width * dsx : 0, t0 ? t0->height * dsy : 0, t0 ? t0->format : 0,
                st.rt.depth ? "yes" : "no");
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    pass_view_mask = 0;
    if (g_mv_run && g_eye == 0) {  // (multiview) both eyes in this pass, or eye 1 runs the list for it
        int k = mv_rt_kind();
        if (k == 1) pass_view_mask = 3, mvs.passes++;
        else if (k < 0) {
            mv_need_eye1 = true, mvs.other++;
            static int nlog;
            NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : st.rt.depth;
            if (nlog++ < 16)
                LOG("[mv] a pass with twinned and shared attachments (%d color, first %ux%u fmt %#x, depth %s; frame %llu): eye 1 runs the list\n",
                    st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0, t0 ? t0->format : 0, st.rt.depth ? "yes" : "no",
                    (unsigned long long)renderer_exec_frame());
        }
    }
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        renderer_mark_gpu_owned(t);
        VkImageView v = pass_view_mask ? vk_view_mv(t, &st.rt.cview[i], st.rt.has_cview[i], true)
                                       : vk_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D);
        TexBackend *b = t->backend;
        if (!v) continue;
        ca[i].imageView = v;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if (renderer_texture_first_write(t) || fresh) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        pass_color[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                      ? vk_format(st.rt.cview[i].format) : b->format;
        pass_color[i] = vk_view_format(b, pass_color[i]);  // (g_vk.lean_usage: the format the view really has)
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    // Bound color slots without a texture / view stay as VK_NULL_HANDLE attachments (legal), but Intel's Windows
    // driver for UHD 630 (Vulkan 1.3.215) crashes in vkCmdBeginRendering reading near a null pointer on the title
    // screen's first clear (issues #8, #46). Empty slots at the end are left out (pipelines and clears follow
    // pass_ncolor); one in the middle, or a pass with no attachment at all, is logged once for the next report.
    while (pass_ncolor && !ca[pass_ncolor - 1].imageView) pass_ncolor--;
    static bool logged_hole;
    for (uint32_t i = 0; i < pass_ncolor && !logged_hole; i++)
        if (!ca[i].imageView) {
            logged_hole = true;
            LOG("[vk] pass with an empty color slot %u of %u (texture %s)\n", i, pass_ncolor, st.rt.color[i] ? "without a view" : "none");
        }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    // (VR mode) a UI image over the scene's depth, which has the eyes' size: a pass covers only the part all its
    // attachments have. The UI is in front of the scene everywhere and only tests, so it gets a cleared depth of its own
    // size and the same format (the same pipelines), which is not kept.
    bool ui_depth = st.rt.depth && ui_over_eye_depth();
    if (ui_depth) {
        const TexBackend *b = st.rt.depth->backend;
        VkImageView v = vk_ui_depth_view(minw, minh, b);
        VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                       .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                       .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .clearValue.depthStencil = {depth_cleared, 0}};
        if (v && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) { da = a; has_d = true; pass_depth = b->format; }
        if (v && (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) { sa = a; has_s = true; pass_stencil = b->format; }
    }
    if (st.rt.depth && !ui_depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        VkImageView v = pass_view_mask ? vk_view_mv(st.rt.depth, &st.rt.dview, st.rt.has_dview, true)
                                       : vk_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; pass_depth = b->format; }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; pass_stencil = b->format; }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    if (!w) {
        pass_sx = pass_sy = 1; minw = minh = 16;
        static bool logged_none;
        if (!logged_none) logged_none = true, LOG("[vk] pass with no attachments (%d color slots bound)\n", st.rt.ncolor);
    }
    // A pass with depth / stencil but no color attachment gets a throwaway one on Intel (LARECOMP_VK_PLACEHOLDER_COLOR=0 /
    // 1 overrides): the UHD 630's Windows driver (Vulkan 1.3.215) crashes in the vkCmdBeginRendering after such a pass,
    // reading near a null pointer (issues #8, #46). Pipelines and clears follow pass_ncolor / pass_color as usual.
    static int placeholder = -1;
    if (placeholder < 0) {
        const char *e = getenv("LARECOMP_VK_PLACEHOLDER_COLOR");
        placeholder = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x8086;
    }
    bool placed = false;
    if (placeholder && !pass_ncolor && (has_d || has_s)) {
        VkImageView v = vk_dummy_color_view(minw, minh, pass_samples);
        if (v) {
            ca[0] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                                .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE};
            pass_color[0] = VK_FORMAT_R8_UNORM;
            pass_ncolor = 1;
            placed = true;
        }
    }
    pass_w = minw; pass_h = minh;
    if (npclr && !placed) {  // (LARECOMP_VR_CLEAR_DEFER) deferred clears of these attachments: load ops, or made first
        for (int i = 0; i < st.rt.ncolor && i < 8; i++)
            if (st.rt.color[i] && ca[i].imageView) pclr_attach(st.rt.color[i], i, &ca[i], pass_view_mask, minw, minh);
        if (has_d && !ui_depth) pclr_attach(st.rt.depth, 8, &da, pass_view_mask, minw, minh);
        if (has_s && !ui_depth) pclr_attach(st.rt.depth, 9, &sa, pass_view_mask, minw, minh);
        for (int i = 0; i < st.rt.ncolor && i < 8 && npclr; i++) pclr_make_tex(st.rt.color[i]);  // (left: in another slot)
        if (npclr) pclr_make_tex(st.rt.depth);
    }
    if (pl_any()) {  // (LARECOMP_PASSLOG / LARECOMP_COPY_READERS)
        int load[8] = {0};
        for (int i = 0; i < st.rt.ncolor && i < 8; i++) load[i] = !placed && ca[i].imageView && ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
        pl_pass(g_eye, pass_view_mask, false, st.rt.ncolor, st.rt.color, load, has_d || has_s ? st.rt.depth : NULL, minw, minh);
    }
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = 1,
                          .viewMask = pass_view_mask, .colorAttachmentCount = pass_ncolor, .pColorAttachments = pass_ncolor ? ca : NULL,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    if (g_eye >= 0 && fov_on()) {  // (VR foveation: eye passes into per-eye scalable targets get a rate / density map)
        bool per_eye = !placed && (pass_ncolor || has_d || has_s);
        TexBackend *fb = NULL;
        for (int i = 0; i < st.rt.ncolor && per_eye; i++) {
            NvnTexture *t = st.rt.color[i];
            if (!t || !ca[i].imageView) continue;
            per_eye = vk_tex_twinned(t) && ((TexBackend *)t->backend)->scalable && !((TexBackend *)t->backend)->ui;  // (never the UI's)
            if (!fb) fb = t->backend;
        }
        if (per_eye && (has_d || has_s)) per_eye = vk_tex_twinned(st.rt.depth) && ((TexBackend *)st.rt.depth->backend)->scalable;
        if (!fb && (has_d || has_s)) fb = st.rt.depth->backend;
        float fx = fb && fb->ax > 0 ? fb->sx / fb->ax : 1, fy = fb && fb->ay > 0 ? fb->sy / fb->ay : 1;
        ri.pNext = fov_pass(pass_view_mask ? 2 : g_eye, per_eye && fb, minw, minh, fx, fy);  // (2: both eyes, multiview)
    }
    // LARECOMP_VK_LOG_PASSES=<n> (default 300 with =1): each of the first n passes before it begins - an Intel crash
    // inside vkCmdBeginRendering (issues #8, #46) ends the log on the pass the driver choked on
    static long log_passes = -1;
    if (log_passes < 0) {
        log_passes = getenv("LARECOMP_VK_LOG_PASSES") ? atol(getenv("LARECOMP_VK_LOG_PASSES")) : 0;
        if (log_passes == 1) log_passes = 300;
    }
    if (log_passes > 0) {
        log_passes--;
        LOG("[vk] pass %ux%u: %u color", minw, minh, pass_ncolor);
        for (uint32_t i = 0; i < pass_ncolor; i++) {
            TexBackend *b = !placed && st.rt.color[i] ? st.rt.color[i]->backend : NULL;
            LOG(" [%u: fmt %d view %s %s", i, pass_color[i], ca[i].imageView ? "yes" : "none", placed ? "placeholder"
                : ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? "clear" : "load");
            // (the image under it: its own format, size, levels / layers, samples; the view's first level and layer)
            if (b) LOG(", image fmt %d %ux%u lv %u ly %u s %u, view lv %u ly %u", b->format, b->width, b->height, b->levels,
                       b->layers, b->samples, st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0,
                       st.rt.has_cview[i] && (st.rt.cview[i].setmask & 2) ? st.rt.cview[i].min_layer : 0);
            LOG("]");
        }
        if (has_d || has_s)
            LOG(", depth %s fmt %d, stencil %s fmt %d (same view %s, layout %d, load op %d / %d)", has_d ? "yes" : "no",
                pass_depth, has_s ? "yes" : "no", pass_stencil, has_d && has_s && da.imageView == sa.imageView ? "yes" : "no",
                has_d ? da.imageLayout : sa.imageLayout, has_d ? da.loadOp : -1, has_s ? sa.loadOp : -1);
        else LOG(", no depth / stencil");
        LOG(", samples %u\n", pass_samples);
    }
    // (LARECOMP_VR_CLEAR_FOLD) held until the first draw: whole clears before it become load ops (clear), and a pass
    // with nothing in it is not recorded (record.c rec_CmdBeginRenderingHeld)
    if (!placed && vr_saving(VR_CLEAR_FOLD)) rec_CmdBeginRenderingHeld(cb, &ri);
    else rec_CmdBeginRendering(cb, &ri);
    ss_forget();  // (whatever ran between the passes may have set its own state)
    in_pass = true;
    pass_rt = st.rt;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {pass_w, pass_h}};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    if (vp_sx != 1 || vp_sy != 1 || vp_ox != 0 || vp_oy != 0) {
        double x0 = floor(x * (double)vp_sx + vp_ox), y0 = floor(y * (double)vp_sy + vp_oy);
        double x1 = ceil(((double)x + sw) * vp_sx + vp_ox), y1 = ceil(((double)y + sh) * vp_sy + vp_oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    rec_CmdSetScissor(vk_cmd(), 0, 1, &r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    rec_CmdSetViewport(vk_cmd(), 0, 1, &vp);
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
#define NDYN (sizeof DYN / sizeof DYN[0])

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    rec_CmdSetDepthBias(cb, 0, 0, 0);
    rec_CmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    rec_CmdSetBlendConstants(cb, bc);
    rec_CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    rec_CmdSetCullMode(cb, VK_CULL_MODE_NONE);
    rec_CmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    rec_CmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    rec_CmdSetDepthTestEnable(cb, VK_FALSE);
    rec_CmdSetDepthWriteEnable(cb, VK_FALSE);
    rec_CmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    rec_CmdSetStencilTestEnable(cb, VK_FALSE);
    rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    rec_CmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

// This AMD driver draws nothing from a pipeline with fixed vertex input while dynamic vertex input is enabled.
// These triangles are generated from gl_VertexIndex and have no attributes, so the dynamic state is an empty layout.
// Without it the movie and the upscaler present uninitialised memory (red noise) while the audio plays.
static void fullscreen_vertex_dyn(VkDynamicState *dyn, uint32_t *n, uint32_t cap) {
    if (g_vk.vids && *n < cap) dyn[(*n)++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
}
static void fullscreen_vertex_bind(VkCommandBuffer cb) {
    if (!g_vk.vids) return;
    VkVertexInputBindingDescription2EXT b = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT};
    VkVertexInputAttributeDescription2EXT a = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT};
    rec_CmdSetVertexInputEXT(cb, 0, &b, 0, &a);
    ss_forget();  // the next game draw must set its own layout again
}

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_view_mask); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples);
    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    VkDynamicState dyn[NDYN + 1];
    memcpy(dyn, DYN, sizeof DYN);
    uint32_t ndyn = NDYN;
    fullscreen_vertex_dyn(dyn, &ndyn, NDYN + 1);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .pNext = fov_pipeline_chain(),
                                           .viewMask = pass_view_mask, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout(),
                                       .flags = fov_pipeline_flags()};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    if (depth) depth_cleared = dval;
    if (index < 0 && st.rt.depth && ui_over_eye_depth()) {  // (a UI image is bound with the scene's depth: that one is meant)
        RtState rt = st.rt;
        st.rt.ncolor = 0;
        memset(st.rt.color, 0, sizeof st.rt.color);
        st.rt_dirty = true;
        clear(index, kind, color, mask, depth, dval, stencil, sval, smask);
        st.rt = rt;
        st.rt_dirty = true;
        return;
    }
    begin_pass();
    VkCommandBuffer cb = vk_cmd();
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    bool whole = rect.offset.x <= 0 && rect.offset.y <= 0 && rect.offset.x + rect.extent.width >= pass_w &&
                 rect.offset.y + rect.extent.height >= pass_h;
    if (pl_any()) {
        // (a whole clear of every aspect replaces the contents: LARECOMP_COPY_READERS counts it as an overwrite)
        NvnTexture *t = index >= 0 ? st.rt.color[index] : st.rt.depth;
        bool all = index >= 0 ? (mask & 0xF) == 0xF
                              : (!pass_depth || depth) && (!pass_stencil || (stencil && (smask & 0xFF) == 0xFF));
        if (whole && all) pl_overwrite(t, "clear");
    }
    if (simple && whole && vr_saving(VR_CLEAR_FOLD)) {
        // (LARECOMP_VR_CLEAR_FOLD) the pass has not drawn yet: a clear of the whole area is the attachments' load op
        VkRenderingAttachmentInfo *ca = index >= 0 ? rec_held_attachment(index) : NULL;
        VkRenderingAttachmentInfo *da = index < 0 && depth && pass_depth ? rec_held_attachment(8) : NULL;
        VkRenderingAttachmentInfo *sa = index < 0 && stencil && pass_stencil ? rec_held_attachment(9) : NULL;
        bool want_d = index < 0 && depth && pass_depth, want_s = index < 0 && stencil && pass_stencil;
        if (index >= 0 ? ca != NULL : (want_d || want_s) && (!want_d || da) && (!want_s || sa)) {
            if (ca) ca->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, memcpy(ca->clearValue.color.float32, color, 16);
            if (da) da->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, da->clearValue.depthStencil.depth = dval;
            if (sa) sa->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, sa->clearValue.depthStencil.stencil = sval;
            stat_clear_folded++;
            if (pl_any()) pl_clear(index, depth, stencil, whole, false, true);
            return;
        }
    }
    if (pl_any()) pl_clear(index, depth, stencil, whole, !simple, false);
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        VkClearRect cr = {rect, 0, 1};
        if (n) rec_CmdClearAttachments(cb, n, a, 1, &cr);
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { rec_CmdSetDepthTestEnable(cb, VK_TRUE); rec_CmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        rec_CmdSetStencilTestEnable(cb, VK_TRUE);
        rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    rec_CmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
#define MAX_BIND 96
typedef struct {
    ShaderInfo *vi, *fi;
    uint64_t code[2], cmax[2];  // translation inputs (copied: translated on the translator thread)
    uint32_t csize[2];          // (their compiler constants' size, at code + cmax: maxwell_const_data)
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    VkShaderModule fs_late;  // (lazy chunks) fs without early fragment tests, for alpha to coverage pipelines; or NULL
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    VkDescriptorSetLayout set_layout[3];  // [2] (compute: [1]): the heap chunk set (gmem_chunk_layout)
    VkPipelineLayout layout;
    bool vs_uses_vid;
    bool fold;               // (LARECOMP_VR_POST_FOLD) the tonemap with the AO's apply and the glow's add in it (post_warm)
    _Atomic int state;  // 0 building, 1 ready, 2 failed
    uint64_t prep_vh, prep_fh;  // (prepared programs: their code hashes, for LARECOMP_PREP_CHECK)
    uint64_t fs_rt_hash;        // (LARECOMP_VK_SHADER_STATS: the fragment hash the GPU profile shows)
    ShaderFp fp[2];             // (stale-program detector, shader_prep.h; compute: [0]; touched by the replay only)
    struct PipeMemo *pmemo;     // (render thread) draw_'s pipeline key memo for this program
    bool reuse;                 // set reuse (stage_set): some uniform buffers are dynamic, sets are kept while their contents repeat
    struct SetCache *scache[2]; // (render thread) stage_set's last set per set index
} Prog;

// ---- descriptor set reuse (graphics programs; port of vk-draw-cpu-2 d50bbce)
// Every draw allocated and wrote two descriptor sets (~20 descriptors) although most repeat the previous draw's of
// the same program: the textures and samplers are the same, and the uniform buffers are copies in the same transient
// ring buffer at new offsets. With the uniform buffers that move per draw declared dynamic (their offsets go to
// vkCmdBindDescriptorSets), the set's contents (buffers, ranges, views, samplers) repeat, so stage_set keeps the last
// set of each program and set index and binds it again while what it would write is identical. A kept set belongs to
// the pending submission (its pools are reset with the slot) and to the current view generation; buffers bound in
// sets are destroyed deferred (after the submissions using them), or at a reboot (ds_gen).
// LARECOMP_VK_NO_SET_REUSE=1: no dynamic buffers, a new set per draw, as before.
static int set_reuse = -1;
static uint32_t ds_gen;  // bumped when a buffer bound in sets may be destroyed at once (reboot)
static bool set_reuse_on(void) {
    if (set_reuse < 0) set_reuse = getenv("LARECOMP_VK_NO_SET_REUSE") == NULL;
    return set_reuse;
}
static bool is_ubo(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; }
// Up to the device's limit for the whole pipeline layout (8 or more; NVIDIA 15, AMD 16), the uniform buffers whose
// copies move most: the game's constant buffers (bindings 2-16), the scale table (18), the driver constants (0), the
// tint (19), then the compiler constants (1: one copy per submission). (Build workers: before the program is ready.)
static void mark_dynamic(Prog *p) {
    if (!set_reuse_on()) return;
    uint32_t lim = g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic, n = 0;
    if (lim > 32) lim = 32;
    static const int8_t tier_of[20] = {2, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 1, 3};
    for (int tier = 0; tier <= 4; tier++)
        for (int i = 0; i < p->nbinds && n < lim; i++) {
            VkBindingInfo *b = &p->binds[i];
            if (b->set > 1 || b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b->binding >= 20 || tier_of[b->binding] != tier) continue;
            b->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            n++;
        }
    p->reuse = true;
    static _Atomic int logged, logged_left;  // (the limit once; programs left with static buffers: the first 4)
    int left = 0;
    for (int i = 0; i < p->nbinds; i++) left += p->binds[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && p->binds[i].set <= 1;
    if (!atomic_exchange(&logged, 1) || (left && atomic_fetch_add(&logged_left, 1) < 4))
        LOG("[vk] set reuse: %u dynamic uniform buffers allowed; a program with %u dynamic, %d left static\n", lim, n, left);
}

static VkPipelineLayout make_layout(Prog *p, int nsets, VkShaderStageFlags s0, VkShaderStageFlags s1) {
    p->set_layout[0] = vk_set_layout(p->binds, p->nbinds, 0, s0);
    if (nsets > 1) p->set_layout[1] = vk_set_layout(p->binds, p->nbinds, 1, s1);
    bool gm = gc_shift && ((p->vi && p->vi->uses_gmem) || (p->fi && p->fi->uses_gmem));
    if (gm) p->set_layout[nsets++] = gmem_chunk_layout();
    // (lazy chunks, vertex / fragment: the storage buffers' chunks as push constants, shader.h GMEM_DIRECT_MAX)
    VkPushConstantRange gd = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 * GMEM_DIRECT_MAX};
    bool direct = gm && gc_lazy && !maxwell_gmem_whole && s1 == VK_SHADER_STAGE_FRAGMENT_BIT;
    // (LARECOMP_VK_PUSH_CB: the shaders' promoted constant buffer words, ShaderInfo.npush: vertex from 0, fragment after)
    VkPushConstantRange pcr[2];
    uint32_t npcr = 0;
    if (!direct && p->vi && p->vi->npush) pcr[npcr++] = (VkPushConstantRange){VK_SHADER_STAGE_VERTEX_BIT, 0, p->vi->npush * 4u};
    if (!direct && p->fi && p->fi->npush) pcr[npcr++] = (VkPushConstantRange){VK_SHADER_STAGE_FRAGMENT_BIT, p->fi->push_base, p->fi->npush * 4u};
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout, .pushConstantRangeCount = direct ? 1 : npcr,
                                     .pPushConstantRanges = direct ? &gd : npcr ? pcr : NULL};
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("LARECOMP_SAVE_MSL")) return;
    mkdir("build/glsl", 0755);
    char path[256];
    snprintf(path, sizeof path, "build/glsl/%llx_%s.glsl", (unsigned long long)addr, suffix);
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

void slow_note_build(const char *what, uint64_t ns);  // (slowframe.h: the slow-frame log's counts; every build,
void slow_note_cache_hit(void);                       // and the pipelines the driver's cache had)
ShaderInfo *slow_translate(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key);
#define maxwell_translate slow_translate  // (the translations below: counted and timed for the slow-frame log)
#define SLOW_FEEDBACK(info) VkPipelineCreationFeedback fb_ = {0}; VkPipelineCreationFeedbackCreateInfo fbi_ = \
    {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = (info).pNext, .pPipelineCreationFeedback = &fb_}; \
    (info).pNext = &fbi_
#define SLOW_FEEDBACK_HIT() do { if (fb_.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) slow_note_cache_hit(); } while (0)

// A build the driver takes over a second for is logged with its shaders: draws and dispatches are skipped until it
// is done, which looked like a rendering bug (the chain chomps' compute with the heap in chunks: never ready).
static void slow_build(uint64_t t0, const char *what, uint64_t code0, uint64_t code1) {
    slow_note_build(what, SDL_GetTicksNS() - t0);
    uint64_t ms = (SDL_GetTicksNS() - t0) / 1000000;
    if (ms < 1000) return;
    static int n;
    if (n++ < 40) LOG("[shader] slow build: %s %llx %llx took %llu ms\n", what, (unsigned long long)code0, (unsigned long long)code1, (unsigned long long)ms);
}

// A fragment shader the translator gave early fragment tests (lazy chunks, translate.c glsl_early_tests): removes the
// OpExecutionMode EarlyFragmentTests (in place; true if there was one). Alpha to coverage drops samples after the
// shader, and with early tests their depth / stencil would already be written: those pipelines take this module.
static bool spirv_strip_early_tests(uint32_t *w, size_t *nwords) {
    for (size_t i = 5; i < *nwords;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xFFFF;
        if (!n || i + n > *nwords) return false;
        if (op == 54) return false;  // OpFunction: past the execution modes
        if (op == 16 && n == 3 && w[i + 2] == 9) {  // OpExecutionMode %main EarlyFragmentTests
            memmove(w + i, w + i + n, (*nwords - i - n) * sizeof *w);
            *nwords -= n;
            return true;
        }
        i += n;
    }
    return false;
}

static void compile_program(void *arg) {
    Prog *p = arg;
    uint64_t t0 = SDL_GetTicksNS();
    int bs = build_begin("modules vs/fs", p->code[0] ? p->code[0] : p->prep_vh, p->code[1] ? p->code[1] : p->prep_fh);
    size_t nv = 0, nf = 0;
    uint32_t *sv = vk_glsl_to_spirv(p->vi->msl, STAGE_VERTEX, "vs", &nv);
    uint32_t *sf = sv ? vk_glsl_to_spirv(p->fi->msl, STAGE_FRAGMENT, "fs", &nf) : NULL;
    if (!sv || !sf) { free(sv); free(sf); atomic_store(&p->state, 2); build_end(bs); return; }
    p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
    p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    p->vs = vk_module(sv, nv);
    p->fs = vk_module(sf, nf);
    if (spirv_strip_early_tests(sf, &nf)) p->fs_late = vk_module(sf, nf);
    free(sv);
    free(sf);
    mark_dynamic(p);
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    atomic_fetch_add(&stat_compiles, 1);
    if (!p->vs || !p->fs) LOG("[shader] vs/fs %llx %llx: shader module creation failed\n", (unsigned long long)p->code[0], (unsigned long long)p->code[1]);
    atomic_store(&p->state, p->vs && p->fs ? 1 : 2);
    build_end(bs);
    slow_build(t0, "modules vs/fs", p->code[0], p->code[1]);
}

// Translates both stages (false: failed, logged). Holds the translator for the whole program.
static bool translate_program_now(Prog *p) {
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    maxwell_gmem_chunk_shift = gmem_chunk_shift();
    pthread_mutex_lock(&translate_lock);
    maxwell_const_data = (const uint8_t *)(uintptr_t)(p->code[0] + p->cmax[0]), maxwell_const_size = p->cmax[0] != 0x10000 ? p->csize[0] : 0;
    // (LARECOMP_VK_PUSH_CB: the vertex shader's words first; vertex and fragment together within the device's limit,
    // which Vulkan only guarantees at 128 bytes, and at most 64 words)
    uint32_t pc_words = g_vk.props.limits.maxPushConstantsSize / 4;
    maxwell_push_base = 0, maxwell_push_cap = pc_words < 64 ? pc_words : 64;
    p->vi = maxwell_translate((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], STAGE_VERTEX, &p->vkey);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        maxwell_const_data = (const uint8_t *)(uintptr_t)(p->code[1] + p->cmax[1]), maxwell_const_size = p->cmax[1] != 0x10000 ? p->csize[1] : 0;
        maxwell_push_base = p->vi->npush * 4u;  // (the fragment shader's words after them)
        p->fi = maxwell_translate((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], STAGE_FRAGMENT, &p->fkey);
    }
    maxwell_const_data = NULL, maxwell_const_size = 0;
    pthread_mutex_unlock(&translate_lock);
    if (!p->vi->msl) {
        LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
        atomic_store(&p->state, 2);
        return false;
    }
    if (!p->fi->msl) {
        LOG("[shader] FS translate failed: %s\n", p->fi->error);
        atomic_store(&p->state, 2);
        return false;
    }
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    return true;
}

static void translate_program(void *arg) {
    Prog *p = arg;
    if (!translate_program_now(p)) return;
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    run_job(compile_program, p);
}

// ================================================================== prepared objects (shader_prep.h)
// Built before the game from the shipped variant list; found by content (code hashes + keys) at first use, as code
// addresses differ from run to run. Kept for the whole process (reboots included). prep_lock guards the tables.
static pthread_mutex_t prep_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { uint64_t key; void *obj; } PrepEnt;
static PrepEnt *prep_progs, *prep_pipes, *prep_cs;  // program / pipeline / compute content key -> Prog / Pipe / CsProg
static size_t prep_progs_cap, prep_pipes_cap, prep_cs_cap, prep_progs_n, prep_pipes_n, prep_cs_n;
static _Atomic int prep_pending;

static void *prep_get(PrepEnt *t, size_t cap, uint64_t key) {
    if (!cap) return NULL;
    if (!key) key = 1;
    for (size_t j = key & (cap - 1); t[j].key; j = (j + 1) & (cap - 1))
        if (t[j].key == key) return t[j].obj;
    return NULL;
}
static void prep_put(PrepEnt **t, size_t *cap, size_t *n, uint64_t key, void *obj) {
    if (!key) key = 1;
    if (*n * 2 >= *cap) {
        size_t nc = *cap ? *cap * 2 : 1024;
        PrepEnt *nt = calloc(nc, sizeof *nt);
        for (size_t i = 0; i < *cap; i++)
            if ((*t)[i].key) {
                size_t j = (*t)[i].key & (nc - 1);
                while (nt[j].key) j = (j + 1) & (nc - 1);
                nt[j] = (*t)[i];
            }
        free(*t);
        *t = nt, *cap = nc;
    }
    size_t j = key & (*cap - 1);
    while ((*t)[j].key && (*t)[j].key != key) j = (j + 1) & (*cap - 1);
    if (!(*t)[j].key) (*n)++;
    (*t)[j] = (PrepEnt){key, obj};
}
#define PREP_GET(tab, key) ({ pthread_mutex_lock(&prep_lock); void *o_ = prep_get(tab, tab##_cap, key); pthread_mutex_unlock(&prep_lock); o_; })
#define PREP_PUT(tab, key, obj) do { pthread_mutex_lock(&prep_lock); prep_put(&tab, &tab##_cap, &tab##_n, key, obj); pthread_mutex_unlock(&prep_lock); } while (0)

static uint64_t prog_content_key(uint64_t vh, uint64_t fh, const ShaderKey *vkey, const ShaderKey *fkey) {
    uint64_t h = 0xcbf29ce484222325ull;
    const uint64_t c[2] = {vh, fh};
    const uint8_t *b = (const uint8_t *)c;
    for (size_t i = 0; i < sizeof c; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    b = (const uint8_t *)vkey;
    for (size_t i = 0; i < sizeof *vkey; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    if (fkey->mv) { h ^= 0x100u | fkey->mv; h *= 0x100000001B3ull; }  // (multiview: the fragment stage's own mask; none: as before)
    return h;
}

#define PROG_TAB 4096
static struct { uint64_t key; Prog *prog; } prog_tab[PROG_TAB];

static void prog_fp_check(Prog *p, NvnProgram *np) {  // (the lookups below are by code address: shader_prep.h)
    shader_fp_check(&p->fp[0], &np->stages[0], "vs");
    shader_fp_check(&p->fp[1], &np->stages[1], "fs");
}

// Key memo: draws mostly repeat the program and pipeline state of a recent draw. draw_ compares the inputs of the
// program lookup with the previous lookup's, and those of the pipeline lookup with the last ones of that program
// (plain compares of everything the keys are made from), and reuses the answer instead of hashing the program key
// byte by byte and filling + hashing the ~700-byte PipeKey. The answers are the objects the tables give. key_gen:
// bumped by vk_exec_reset (tables cleared). LARECOMP_VK_NO_KEY_MEMO=1: off.
static int key_memo = -1;
static uint32_t key_gen = 1;
static bool key_memo_on(void) {
    if (key_memo < 0) key_memo = getenv("LARECOMP_VK_NO_KEY_MEMO") == NULL;
    return key_memo;
}

static Prog *get_program_(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey);
static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    static struct { uint64_t code[2]; ShaderKey vkey; uint8_t rt[8], fmv; uint32_t gen; Prog *prog; } m;
    bool on = key_memo_on();
    if (on && m.prog && m.gen == key_gen && (np->stage_mask & 3) == 3 && m.code[0] == np->stages[0].code_addr &&
        m.code[1] == np->stages[1].code_addr && !memcmp(&m.vkey, vkey, sizeof *vkey) && !memcmp(m.rt, fkey->rt_kind, 8) && m.fmv == fkey->mv) {
        prof_prog_memo++;
        prog_fp_check(m.prog, np);  // (as a table hit)
        return m.prog;
    }
    Prog *p = get_program_(np, vkey, fkey);
    if (on && p) {
        m.code[0] = np->stages[0].code_addr; m.code[1] = np->stages[1].code_addr;
        m.vkey = *vkey; memcpy(m.rt, fkey->rt_kind, 8); m.fmv = fkey->mv; m.gen = key_gen; m.prog = p;
    }
    return p;
}

static Prog *get_program_(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    if (!(np->stage_mask & 1) || !(np->stage_mask & 2)) return NULL;
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = np->stages[i].code_addr; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    const uint8_t *vb = (const uint8_t *)vkey;
    for (size_t i = 0; i < sizeof *vkey; i++) { h ^= vb[i]; h *= 0x100000001B3ull; }
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    if (fkey->mv) { h ^= 0x100u | fkey->mv; h *= 0x100000001B3ull; }  // (multiview: the fragment stage's own mask)
    if (!h) h = 1;
    uint32_t slot = (uint32_t)(h ^ (h >> 31)) & (PROG_TAB - 1);
    while (prog_tab[slot].key && prog_tab[slot].key != h) slot = (slot + 1) & (PROG_TAB - 1);
    if (prog_tab[slot].key) {
        prog_fp_check(prog_tab[slot].prog, np);
        return prog_tab[slot].prog;
    }
    {   // prepared before the game (the same code and keys)
        uint64_t vh = shader_stage_hash(&np->stages[0]), fh = shader_stage_hash(&np->stages[1]);
        uint64_t ck = prog_content_key(vh, fh, vkey, fkey);
        Prog *pp = vh && fh && prep_progs_n ? PREP_GET(prep_progs, ck) : NULL;
        if (pp) {
            prog_tab[slot].key = h;
            prog_tab[slot].prog = pp;
            prog_fp_check(pp, np);
            return pp;
        }
        shader_first_visit("program", vh, fh, ck);
    }
    Prog *p = calloc(1, sizeof *p);
    prog_fp_check(p, np);  // (takes the fingerprint)
    prog_tab[slot].key = h;
    prog_tab[slot].prog = p;
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
        p->csize[i] = np->stages[i].const_size;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
    run_translate(translate_program, p);
    return p;
}

// ================================================================== vertex formats / fixed function tables
static int attr_kind(uint32_t fmt) {
    switch (fmt) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
    case 0x27: case 0x2C: case 0x2F: case 0x3E:
        return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
    case 0x28: case 0x2D: case 0x30:
        return 1;
    default: return 0;
    }
}

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case 0x51: return VK_FORMAT_R8_UINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// ================================================================== graphics pipelines
// Everything a pipeline bakes in, captured by value so it can be built on a worker thread.
#define ZERO_BINDING 16
typedef struct {
    Prog *prog;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill;
    uint8_t depth_clamp;  // a draw into the shadow map (shadow_clamp)
    uint8_t recol;  // (maxwell_glsl_tint_branch) built with the HSV recolour (RECOLOUR = true)
    uint32_t write_mask[8];
    uint32_t view_mask;  // (multiview) the pass's view mask
    uint32_t coarse;     // (scene, Low Quality) a draw past the table: 2x2 fragments (fov_pipeline_chain_coarse)
} PipeKey;

typedef struct Pipe { PipeKey k; uint64_t hash; VkPipeline pipe; _Atomic int state; _Atomic(struct Pipe *) recol_pp; } Pipe;  // state: 0 building, 1 ready, 2 failed; recol_pp: its RECOLOUR variant
// (record.c, at the bind) the pipeline of a Pipe: NULL while it builds (wait: sleeps until it is done) or failed
static VkPipeline pipe_resolve(void *obj, bool wait) {
    Pipe *pp = obj;
    int st_;
    while ((st_ = atomic_load(&pp->state)) == 0) {
        if (!wait) return VK_NULL_HANDLE;
        struct timespec ts = {0, 200000};
        nanosleep(&ts, NULL);
    }
    return st_ == 1 ? pp->pipe : VK_NULL_HANDLE;
}
// (key memo, see get_program) everything pipe_key_fill reads besides the program: the pass's formats and the PipeIn.
// One per program (draws often alternate between a few programs): the last pipeline that program drew with.
struct PipeMemo {
    uint32_t gen, ncolor, samples, channel_mask;
    int nattrib, nstream;
    VkFormat color[8], depth, stencil;
    uint32_t attrib[16], stream[16][2], rt_fmt[8];
    uint8_t blend[8][8], blend_on, a2c, cls, poly_fill, depth_clamp;
    uint32_t view_mask, coarse;
    Pipe *pp;
    VtxLayout vl;  // the layout pipe_key_fill made from these inputs (dynamic vertex input leaves it out of pp's key)
};
#define PIPE_TAB 8192
static struct { uint64_t key; Pipe *pipe; } pipe_tab[PIPE_TAB];

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// What a pipeline is built from, besides its program and the pass's attachment formats: the draw's state (draw_) or a
// variant record (renderer_prepare)
typedef struct {
    const uint32_t *attrib; int nattrib;
    const uint32_t (*stream)[2]; int nstream;
    const uint32_t *rt_fmt;         // color target texture formats (0: none)
    uint32_t channel_mask;
    uint8_t blend_on;               // color state blend enables
    const uint8_t (*blend)[8];
    uint8_t a2c, topo_class, poly_fill;
    uint8_t depth_clamp;
} PipeIn;

// vl (optional): the vertex layout, also when the key leaves it out (dynamic vertex input)
static void pipe_key_fill(PipeKey *k, Prog *pr, const PipeIn *in, const VkFormat color[8], uint32_t ncolor, VkFormat depth,
                          VkFormat stencil, uint32_t samples, VtxLayout *vl) {
    memset(k, 0, sizeof *k);
    k->prog = pr;
    k->ncolor = ncolor;
    // (only the pass's own slots: begin_pass leaves the slots past them as the last pass with more targets set them -
    // a depth-only pass's key carried the previous pass's color formats, so prepared pipelines never matched it)
    for (uint32_t i = 0; i < ncolor && i < 8; i++) k->color[i] = color[i];
    k->depth = depth;
    k->stencil = stencil;
    k->samples = samples;
    VtxLayout l_, *l = vl ? vl : &l_;
    memset(l, 0, sizeof *l);
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        l->attr_mask |= 1u << i;
        uint32_t a = i < in->nattrib ? in->attrib[i] : 0x2E;
        uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
        if (i >= in->nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
            l->attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
            l->attr_bind[i] = ZERO_BINDING;
            l->used_streams |= 1u << ZERO_BINDING;
            continue;
        }
        l->attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
        l->attr_off[i] = off;
        l->attr_bind[i] = stream;
        l->used_streams |= 1u << stream;
    }
    for (int s = 0; s < 16; s++) {
        if (!(l->used_streams & (1u << s))) continue;
        l->stride[s] = s < in->nstream ? in->stream[s][0] : 0;
        l->divisor[s] = s < in->nstream && l->stride[s] ? in->stream[s][1] : 0;
        if (l->divisor[s] > 1 && !g_vk.divisor) l->divisor[s] = 1;
    }
    k->attr_mask = l->attr_mask;  // (the program's: the same with either path)
    if (!g_vk.vids) {             // the layout is part of the pipeline
        memcpy(k->attr_fmt, l->attr_fmt, sizeof k->attr_fmt);
        memcpy(k->attr_off, l->attr_off, sizeof k->attr_off);
        memcpy(k->attr_bind, l->attr_bind, sizeof k->attr_bind);
        memcpy(k->stride, l->stride, sizeof k->stride);
        memcpy(k->divisor, l->divisor, sizeof k->divisor);
        k->used_streams = l->used_streams;
    }
    for (uint32_t i = 0; i < k->ncolor && i < 8; i++) {
        if (!in->rt_fmt[i] || k->color[i] == VK_FORMAT_UNDEFINED) continue;
        // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
        // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
        k->write_mask[i] = ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (in->channel_mask >> (i * 4)) & 0xF : 0;
        if (((in->blend_on >> i) & 1) && !rt_kind(in->rt_fmt[i])) {
            k->blend_on |= (uint8_t)(1u << i);
            memcpy(k->blend[i], in->blend[i], 8);
        }
    }
    k->a2c = in->a2c;
    k->topo_class = in->topo_class;
    k->poly_fill = in->poly_fill;
    k->depth_clamp = in->depth_clamp && g_vk.depth_clamp;
}

// A pipeline's create info from its key (the structures point into each other and into the key: filled in place)
typedef struct {
    VkPipelineShaderStageCreateInfo stages[2];
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi;
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vs;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cba[8];
    VkPipelineColorBlendStateCreateInfo cb;
    VkDynamicState dyn[NDYN + 1];  // (+ the vertex layout with dynamic vertex input: draw_ sets it)
    VkPipelineDynamicStateCreateInfo dy;
    VkPipelineRenderingCreateInfo ri;
    VkGraphicsPipelineCreateInfo pi;
    VkSpecializationMapEntry spe;  // (k->recol: RECOLOUR = true)
    VkBool32 spv;
    VkSpecializationInfo spi;
} PipeCI;

static void pipe_ci_fill(PipeCI *c, const PipeKey *k) {
    memset(c, 0, sizeof *c);
    c->stages[0] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main"};
    c->stages[1] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->a2c && k->prog->fs_late ? k->prog->fs_late : k->prog->fs, .pName = "main"};
    if (k->recol) {
        c->spe = (VkSpecializationMapEntry){RECOLOUR_SPEC_ID, 0, sizeof(VkBool32)};
        c->spv = VK_TRUE;
        c->spi = (VkSpecializationInfo){1, &c->spe, sizeof c->spv, &c->spv};
        c->stages[1].pSpecializationInfo = &c->spi;
    }
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) c->va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        c->vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) c->vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    c->dvi = (VkPipelineVertexInputDivisorStateCreateInfoEXT){.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                              .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = c->vd};
    c->vi = (VkPipelineVertexInputStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &c->dvi : NULL,
                                                   .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = c->vb,
                                                   .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = c->va};
    c->ia = (VkPipelineInputAssemblyStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = topo_class_base(k->topo_class)};
    c->vs = (VkPipelineViewportStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    c->rs = (VkPipelineRasterizationStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .depthClampEnable = k->depth_clamp,
                                                     .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1};
    c->ms = (VkPipelineMultisampleStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    c->ds = (VkPipelineDepthStencilStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        c->cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            c->cba[i].blendEnable = VK_TRUE;
            c->cba[i].srcColorBlendFactor = blend_factor(b[1]);
            c->cba[i].dstColorBlendFactor = blend_factor(b[2]);
            c->cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            c->cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            c->cba[i].colorBlendOp = blend_op(b[5]);
            c->cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    c->cb = (VkPipelineColorBlendStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                  .attachmentCount = k->ncolor, .pAttachments = c->cba};
    memcpy(c->dyn, DYN, sizeof DYN);
    if (g_vk.vids) c->dyn[NDYN] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
    c->dy = (VkPipelineDynamicStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = NDYN + g_vk.vids, .pDynamicStates = c->dyn};
    const void *fov_chain = k->coarse && fov_pipeline_chain_coarse() ? fov_pipeline_chain_coarse() : fov_pipeline_chain();
    c->ri = (VkPipelineRenderingCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .pNext = fov_chain,
                                            .viewMask = k->view_mask, .colorAttachmentCount = k->ncolor,
                                            .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                            .stencilAttachmentFormat = k->stencil};
    c->pi = (VkGraphicsPipelineCreateInfo){.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &c->ri, .stageCount = 2,
                                           .pStages = c->stages, .pVertexInputState = g_vk.vids ? NULL : &c->vi,
                                           .pInputAssemblyState = &c->ia, .pViewportState = &c->vs, .pRasterizationState = &c->rs,
                                           .pMultisampleState = &c->ms, .pDepthStencilState = &c->ds, .pColorBlendState = &c->cb,
                                           .pDynamicState = &c->dy, .layout = k->prog->layout, .flags = fov_pipeline_flags()};
}

static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    PipeKey *k = &pp->k;
    PipeCI c;
    pipe_ci_fill(&c, k);
    uint64_t t0 = SDL_GetTicksNS();
    int bs = build_begin("pipeline vs/fs", k->prog->code[0] ? k->prog->code[0] : k->prog->prep_vh,
                         k->prog->code[1] ? k->prog->code[1] : k->prog->prep_fh);
    SLOW_FEEDBACK(c.pi);
    extern bool g_shader_stats;
    extern __thread char g_stats_label[128];
    if (g_shader_stats) {  // (LARECOMP_VK_SHADER_STATS: the shaders by code address and the fs hash the GPU profile shows)
        uint64_t fa = k->prog->code[1];
        uint64_t fh = k->prog->fs_rt_hash ? k->prog->fs_rt_hash : fa ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fa + 0x30), 0x200) : 0;
        snprintf(g_stats_label, sizeof g_stats_label, "vs %llx fs %llx fsh %016llx%s%s", (unsigned long long)k->prog->code[0],
                 (unsigned long long)fa, (unsigned long long)fh, k->view_mask ? " multiview" : "", k->prog->vkey.mv || k->prog->fkey.mv || k->prog->fkey.tex_amask[0] || k->prog->fkey.tex_amask[1] || k->prog->fkey.tex_amask[2] ? " mv-program" : "");
    }
    VkResult r = vk_create_graphics_pipeline(&c.pi, &pp->pipe);
    SLOW_FEEDBACK_HIT();
    build_end(bs);
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    }
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&pp->state, r == VK_SUCCESS ? 1 : 2);
    slow_build(t0, "pipeline vs/fs", k->prog->code[0], k->prog->code[1]);
}

// Dynamic vertex input (g_vk.vids): the draw's layout, as build_pipeline would bake it in
static void set_vertex_input(VkCommandBuffer cb, const VtxLayout *l) {
    VkVertexInputAttributeDescription2EXT va[32];
    VkVertexInputBindingDescription2EXT vb[17];
    uint32_t na = 0, nb = 0;
    for (int i = 0; i < 32; i++)
        if (l->attr_mask & (1u << i))
            va[na++] = (VkVertexInputAttributeDescription2EXT){.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                .location = (uint32_t)i, .binding = l->attr_bind[i], .format = l->attr_fmt[i], .offset = l->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(l->used_streams & (1u << s))) continue;
        bool inst = l->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription2EXT){.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
            .binding = s, .stride = l->stride[s], .inputRate = inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
            .divisor = inst ? l->divisor[s] : 1};
    }
    rec_CmdSetVertexInputEXT(cb, nb, vb, na, va);
}

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[4];
static VkImageView feedback_view[4];
static VkImageView feedback_view_mv[4];  // (multiview pass: the snapshot's two layers as a 2D array)
static int nfeedback;
static uint64_t g_cur_fs_hash;
static NvnTexture *snap_tex[8];
static bool snap_ok[8];
static const char *snap_why[8];
static const char *snap_reason = "?";
static void snapshots_invalidate(NvnTexture *t) {
    for (int i = 0; i < 8; i++) if ((!t || snap_tex[i] == t) && snap_ok[i]) { snap_ok[i] = false; snap_why[i] = snap_reason; }
}

typedef struct { NvnTexture *key; TexBackend copy; } Snap;
static Snap snaps[16];
static int nsnaps;

static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return ((NvnTexEntry *)st.tpool->entries)[tic].tex;
}

static void pclr_flush_program(ShaderInfo *vi, ShaderInfo *fi) {
    ShaderInfo *in[2] = {vi, fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; in[sg] && i < in[sg]->ntex && npclr; i++) pclr_flush_tex(shader_texture_object(sg, &in[sg]->tex[i]));
}

static bool is_attachment(NvnTexture *t) {
    if (!t) return false;
    if (t == st.rt.depth) return true;
    for (int i = 0; i < st.rt.ncolor; i++) if (t == st.rt.color[i]) return true;
    return false;
}

static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src, bool both) {
    Snap *s = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) s = &snaps[i];
    if (!s) {
        if (nsnaps == 16) { static int rr; s = &snaps[rr++ & 15]; } else s = &snaps[nsnaps++];
        s->key = t;
    }
    TexBackend *d = &s->copy;
    if (d->image && (d->width != src->width || d->height != src->height || d->format != src->format || d->mv2 != both)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = 1, .arrayLayers = both ? 2 : 1,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        d->mv2 = d->mv_tw = both, d->presented = true;  // (both eyes' layers; presented: never taken for a twin)
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->format != VK_FORMAT_D32_SFLOAT_S8_UINT) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debug) LARECOMP_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("LARECOMP_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static void ct_draw(Prog *pr, const char *what) {
    LOG("[ct] %s fs %016llx rt", what, (unsigned long long)g_cur_fs_hash);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// LARECOMP_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; bool lay; } CopyAlias;  // lay: both layered (multiview)
extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static int naliases;
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    // (stereo) copy aliases hand images over between textures, so not with eye twins of their own (stereo v1, a twin
    // that is not a layer: vk_stereo_swap trades backends per eye), only in a multiview run (eye 0 copies both layers at
    // once), and only with LARECOMP_VR_COPY_ALIAS; alias_make checks the textures (stereo_alias_ok)
    if (on && stereo_wanted()) return vr_saving(VR_COPY_ALIAS) && g_mv_run && g_eye == 0 ? on : 0;
    return on;
}
// (stereo, LARECOMP_VR_COPY_ALIAS) a texture whose image an alias may stand for: no eye twin backend, and either a
// layered twin (both eyes in its one image, for good: mv_tw is never undone) or not a twin candidate at all (one
// image, not a layer pair whose eye 1 is not latched yet). Its image only changes by a re-creation, which ends the
// alias first (vk_stereo_twin_add's callers, a resize: vk_alias_texture_destroyed).
static bool stereo_alias_ok(const TexBackend *b) {
    return b && !b->twin && !b->is_twin && (b->mv2 ? b->mv_tw : !b->mv_tw);
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg && vk_b_layered(s) == a->lay && vk_b_layered(d) == a->lay;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    aspects &= d->aspect;
    if (!aspects) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    uint32_t nl = a->lay ? 2 : 1;  // (multiview: both eyes' layers)
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, nl}, .dstSubresource = {aspects, 0, 0, nl}, .extent = {d->width, d->height, 1}};
    rec_CmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (pl_any()) pl_copy(aspects == d->aspect ? "deferred" : "stencil", g_eye, a->src, a->dst, (int)d->width, (int)d->height, (int)d->width,
                          (int)d->height, aspects == d->aspect, 0);
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;
// (LARECOMP_VR_COPY_LAZY) the scene's copy into the RGBA16F texture some dungeon effects read, made every frame (both eyes, full size)
// and outdoors never read: it waits until something reads the destination, or writes the source, and is dropped when the source is
// cleared whole (its next frame's start) or the destination written whole. The game has two scene images it takes in turn, each with
// a copy of its own: a slot for each. Every read seen is in the copy's own frame (LARECOMP_COPY_READERS); one after a drop would find an
// older picture: it is logged and ends this saving.
typedef struct { TexRefRec s, d; uint64_t flags; NvnTexture *src, *dst, *lost; } LazyCopy;  // src and dst: it waits; lost: dst, once dropped
static struct { LazyCopy c[3]; int n; bool off; uint64_t read, forced, dropped; } lazy;  // n: slots in use (waiting or lost)
static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags);
// (the game gives every copy a view: the texture as it is, unless a level, a layer or another format is set)
static bool view_plain(const NvnTextureView *v, const NvnTexture *t) {
    return !((v->setmask & 1) && v->base_level) && !((v->setmask & 2) && v->min_layer) && !((v->setmask & 4) && v->format != t->format);
}
static bool region_whole(const int32_t *r, const NvnTexture *t) {  // (x, y, z, w, h, d; no size: all of it)
    return !r[0] && !r[1] && !r[2] && (r[3] <= 0 || r[4] <= 0 || ((uint32_t)r[3] >= t->width && (uint32_t)r[4] >= t->height));
}
static void lazy_log(void) {  // (the first, then every 300: a run of a few seconds shows whether the saving works)
    uint64_t n = lazy.dropped + lazy.read + lazy.forced;
    if (n == 1 || n % 300 == 0) LOG("[diet] scene copies: %llu left out, %llu made for a read, %llu made before a write (frame %llu)\n",
        (unsigned long long)lazy.dropped, (unsigned long long)lazy.read, (unsigned long long)lazy.forced, (unsigned long long)renderer_exec_frame());
}
static void lazy_free(int i) { lazy.c[i] = lazy.c[--lazy.n]; }
static void lazy_drop(int i) {
    LazyCopy *c = &lazy.c[i];
    c->lost = c->dst, c->src = c->dst = NULL, lazy.dropped++, lazy_log();
}
static void lazy_make(int i, uint64_t *why) {
    LazyCopy c = lazy.c[i];
    lazy_free(i);  // (first: the copy asks about its own textures)
    ++*why;
    vk_end_pass();
    st.rt_dirty = true;
    int was = vk_eye_layer;
    for (int l = 0; l < 2; l++) vk_eye_layer = l, copy_texture(&c.s, &c.d, c.flags);
    vk_eye_layer = was;
    lazy_log();
}
static void lazy_read(const NvnTexture *t) {
    for (int i = 0; t && i < lazy.n; i++) {
        if (t == lazy.c[i].dst) { lazy_make(i, &lazy.read); return; }
        if (t == lazy.c[i].lost) {
            lazy_free(i), lazy.off = true;
            LOG("[diet] a scene copy that was left out has been read (frame %llu): they are all made from now on\n", (unsigned long long)renderer_exec_frame());
            return;
        }
    }
}
static void lazy_write(const NvnTexture *t, bool whole) {
    for (int i = lazy.n - 1; t && i >= 0; i--) {
        LazyCopy *c = &lazy.c[i];
        if (t == c->lost) { if (whole) lazy_free(i); }
        else if (t == c->src || t == c->dst) {
            bool d = t == c->dst;
            if (!whole) { lazy_make(i, &lazy.forced); continue; }
            lazy_drop(i);
            if (d) lazy_free(i);
        }
    }
}
static void lazy_gone(const NvnTexture *t) {  // t is destroyed
    for (int i = lazy.n - 1; i >= 0; i--) if (t == lazy.c[i].src || t == lazy.c[i].dst || t == lazy.c[i].lost) lazy_free(i);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if (!naliases || !t) return;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (LARECOMP_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy
    if (t->backend && (((TexBackend *)t->backend)->aspect & ~full) == 0)
        for (int i = 0; i < naliases && !heir; i++) if (aliases[i].src == t) heir = aliases[i].dst;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (pl_any()) pl_note("alias rename %06x>%06x", (unsigned)((uintptr_t)a->src & 0xffffff), (unsigned)((uintptr_t)a->dst & 0xffffff));
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) return aliases[i].src;
            alias_drop(i);
            return t;
        }
    return t;
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    if (!(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return false;
    if (s->format != d->format || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    if (g_eye >= 0 && (!stereo_alias_ok(s) || !stereo_alias_ok(d) || vk_b_layered(s) != vk_b_layered(d))) return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image, vk_b_layered(s)};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

// (the last passes in one, before draw_) what the rest of the file tells it: t is read by a draw (its textures are looked at one by
// one), t is read by something else, or written (whole: all of it)
enum { POST_HELD = 1, POST_LOST = 2, POST_CHAIN = 4, POST_OTHER = 8 };
static void post_sampled(NvnTexture *t);
static void post_read(NvnTexture *t, bool copy);
static void post_write(NvnTexture *t, bool whole);
static void post_gone(const NvnTexture *t);
static const float *post_rows(void);
static void post_after(void);  // (after draw_: the merged draw's texture slots go back)

// textures.c: t is being freed - an alias source hands its contents over first
void vk_alias_texture_destroyed(NvnTexture *t) {
    vk_pclr_texture_destroyed(t);
    if (naliases) alias_before_write(t, 0, "freed");
    lazy_gone(t);
    post_gone(t);
}
void vk_alias_reset(void) { naliases = 0, lazy.n = 0, post_gone(NULL); }  // (reboot: every texture goes)

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later (live %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, naliases);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = 0;
}

static int sc_mark;  // (this draw writes the snow's stencil marks: snow_cover_check)

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(void) {
    for (int i = 0; lazy.n && i < st.rt.ncolor; i++) lazy_write(st.rt.color[i], false);
    if (!naliases) return;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF)) || sc_mark;  // (snow marks)
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

static void resolve_feedback(Prog *pr) {
    nfeedback = 0;
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_FEEDBACK") != NULL;
    if (off) return;
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (lazy.n) lazy_read(t);
            if (t && t->backend && ((TexBackend *)t->backend)->post) post_sampled(t);
            if (!is_attachment(t)) continue;
            bool have = false;
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("LARECOMP_NO_SNAPSHOT_REUSE") != NULL;
            int si = -1;
            for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
            bool self_write = t == st.rt.depth && st.ds[0] && st.ds[1];
            TexBackend *src = vk_tex(t, true);
            // (multiview: a twin drawn by a multiview pass is sampled as both eyes' layers - both copied)
            bool both = g_mv_run && g_eye == 0 && vk_b_layered(src) && mv_rt_kind() == 1;
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t && snaps[k].copy.image && snaps[k].copy.mv2 == both) existing = &snaps[k];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            if (!nosnap && si >= 0 && (snap_ok[si] || self_write) && existing) {
                feedback_tex[nfeedback] = t;
                feedback_view_mv[nfeedback] = both ? vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D_ARRAY, src->format, 0, 1, 0, 2, id, sa) : VK_NULL_HANDLE;
                feedback_view[nfeedback++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            stat_feedback_copies++;
            if (pl_any()) pl_copy("snapshot", g_eye, t, NULL, (int)src->width, (int)src->height, 0, 0, false, 0);
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            vk_end_pass();
            TexBackend *dst = snapshot_image(t, src, both);
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            gp_mark(cb, "feedback snapshot %ux%u fmt %d", src->width, src->height, src->format);
            VkImageCopy rg = {.srcSubresource = {src->aspect, 0, both ? 0 : vk_b_layer(src), both ? 2 : 1},
                              .dstSubresource = {src->aspect, 0, 0, both ? 2 : 1}, .extent = {src->width, src->height, 1}};
            rec_CmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
            }
            feedback_tex[nfeedback] = t;
            feedback_view_mv[nfeedback] = both ? vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D_ARRAY, src->format, 0, 1, 0, 2, id, sa) : VK_NULL_HANDLE;
            feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
            if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
            snap_ok[si] = true;
            st.rt_dirty = true;
        }
}

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// Lean constant blocks: the scale table (66 rows, 1 KB) and the driver constants (up to 2 KB) were zero-filled in
// full and compared in full per stage and draw, although only a few rows / entries carry anything. These build and
// compare only those (the scale table's rows 0..ntex and 65; the driver constants' storage buffer entries below the
// size the shader reads) and write the same bytes as before. LARECOMP_VK_NO_CBUF_LEAN=1: the full blocks, as before.
static int cbuf_lean_v = -1;
static bool cbuf_lean(void) {
    if (cbuf_lean_v < 0) cbuf_lean_v = getenv("LARECOMP_VK_NO_CBUF_LEAN") == NULL;
    return cbuf_lean_v;
}
// The scale table of a graphics stage: rows 0..nt and 65 of rs are set, the rows between are zero (not read from rs).
static VkSpan rscale_dedupe(int sg, const float rs[66][4], int nt) {
    static struct { uint64_t seq; int nt; float r[66][4]; VkSpan span; } last[2];
    uint64_t seq = vk_pending_seq();
    size_t used = (size_t)(nt + 1) * 16;
    if (last[sg].seq == seq && last[sg].nt == nt && !memcmp(last[sg].r, rs, used) && !memcmp(last[sg].r[65], rs[65], 16)) {
        prof_cb_reused++;
        return last[sg].span;
    }
    VkSpan s = vk_transient(66 * 16, 256);
    memcpy(s.ptr, rs, used);
    if (nt < 64) memset((uint8_t *)s.ptr + used, 0, (size_t)(64 - nt) * 16);
    memcpy((uint8_t *)s.ptr + 65 * 16, rs[65], 16);
    last[sg].seq = seq; last[sg].nt = nt; memcpy(last[sg].r, rs, used); memcpy(last[sg].r[65], rs[65], 16); last[sg].span = s;
    prof_cb_copied++;
    return s;
}
// ---- storage buffers the game rewrites one frame ahead (overlap; renderer.m snap_storage)
// The game's tiled light / exposure lists: each frame its CPU memcpys the list for the frame after this one into the
// buffer the frame being drawn reads (7281e33500+32640 and 7281e3bd00+2040, alternating by frame), which the Switch's
// fence made safe. With the fence deferred that copy lands while the GPU still reads the list: screen-aligned tiles
// without shadow, a dark saturated picture when the exposure program (72a8da6000) reads it - worse the slower the GPU.
// Other storage data (the skinning program 72a8da0000's outputs, read in place by the exposure program and by draws
// binding them as vertex data from an offset into the pool: BowWow's body) is only ever written by the GPU and must
// stay where the game put it.
// Which is which is decided per memory range, with no wait and no probe of the programs (renderer.m 660bead). A range
// a draw reads as storage is shader-consumed game data (the lists): COPY for good - every binder of it, the compute
// dispatches that read or modify it too, works on a copy taken at translation, refreshed whenever its data changes
// (hash) and otherwise kept, so the GPU's own modifications stay. The CPU's rewrite can't be told from the data:
// standing still it rewrites the same bytes, and the boxes come from the GPU reading the list while it is rewritten
// (an M6 at 4x in the woods), so no hash decides this case - and on the title screen a probe would have settled the
// lists in place for good. A range only compute slots bind gets a one-frame PROBE on its first use in a level (all
// binders on the copy, the GPU can't touch the original) and its next use looks at the original: changed, the CPU
// rewrites it - COPY; unchanged, a GPU output or static (the skinning outputs, which draws then bind as vertex data
// from an offset into the pool) - IN PLACE for good, probed again when the level changes or after 10 s unused. With
// the write watch below (the default where the heap import allows it) a compute-only range starts in place and is
// copied from the first CPU store into it instead - the probe is the fallback; a copied range is never demoted. Each
// range's decision is logged once ("[snap] ...", the small per-object ranges capped). ~100 KB copied and hashed per
// frame in the field.
// Where the copies live: shaders address storage by guest address through the heap import (one buffer, lazy chunks,
// gfast's copy of the bound ranges), which covers only the heap the game set up (gmem_heap_size; Metal has the whole
// range in one buffer and uses its top). So the ring sits right after the game's heap and gmem_heap_size includes it:
// the one-buffer import takes it in, lazy mode imports its chunk when a copy is first bound (gmem_chunk_bind touches
// the effective addresses), gfast copies from it. Windows commits it (a userptr import needs committed pages).
// The ring is two halves: copies fill one; when it is full the submission pending then is noted for it and the other
// half is taken, after waiting for the submission noted when that half was left - so its freed slots are idle. Live
// copies stay where they are across switches (the allocator walks past them; rs_copy_make), so the GPU's own writes
// into a copy survive; a copy unused for 10 s is released. At ~100 KB a frame that wait is long satisfied; a half
// filling within one submission (not a real case) binds the original for that draw.
// LARECOMP_OVERLAP_SNAP=0: off (everything in place, as before: shows the race).
#define SNAP_HALF (8ull << 20)
#define SNAP_RING (2 * SNAP_HALF)
enum { RS_PROBE, RS_COPY, RS_PLACE };
typedef struct { uint64_t addr, size, copy, pristine, hash, frame, seq, wrun, seg_hash[3]; uint32_t gen, level, wgen, looks; uint8_t mode, gpu_parts, wclass, rewrites; bool cs_bound, draw_bound; } RangeState;  // (wgen, seg_hash, looks, gpu_parts, wclass: watch_check; pristine: rs_copy_make; rewrites: watch_cpu_in_allocation; wrun: snap_storage; seq: its last bind's submission)
static RangeState rs_tab[512];
static uint64_t rs_store_frame[512];  // (watch: the frame of the previous CPU write seen on a range's own pages)
static int nrs;
static int snap_state = -1;        // -1 not decided (the heap not set up yet), 0 off, 1 on
static uint64_t snap_base;         // heap offset of the ring (on)
static uint64_t snap_off;          // used bytes of the current half
static int snap_half;              // the half being filled
static uint64_t snap_half_seq[2];  // the submission pending when each half was last left (its copies may be in use until then)
static uint32_t snap_gen = 1;      // (bumped at a half switch: older copies are never bound again)
static uint32_t rs_level_gen = 1;
static Range sb_eff[6][16];        // the current draw's / dispatch's storage table with the copies' addresses (snap_apply)
static bool sb_eff_on;
static inline const Range *sbufs(int stage) { return sb_eff_on ? sb_eff[stage] : st.sbuf[stage]; }

// ---- A heap import the CPU caches without coherency (Mali-G610 with Arm's driver: a host-pointer import can only be
// memory type 1, HOST_VISIBLE | HOST_CACHED without HOST_COHERENT). What the CPU just wrote may still sit in its
// caches when the GPU reads the heap - the overlap's snapshot copies are written right before the draws that read
// them, so the GPU saw a slot's previous contents: grass and shadows flashing, objects vanishing for a frame (#526) -
// and the CPU may keep stale lines of what the GPU wrote. There, every range the GPU reads from the heap is written
// back first (DC CVAC: snapshot copies, bound storage ranges, vertex / index data read in place, the GPU's copies out
// of the heap), and the ranges a storing shader binds are written back and invalidated (DC CIVAC) when it is
// recorded - no dirty CPU line can land on its results later - and again once its submission is done (the game's
// fence wait, each render pass start). Elsewhere (coherent imports: desktop GPUs) nothing changes.
// LARECOMP_VK_CACHE_CLEAN=0 / 1: off / on whatever the memory type.
static int heap_cc = -1;  // -1 not known yet (no import), 0 coherent, 1 not
static void heap_note_type(uint32_t type) {  // (each heap import: the memory type it took)
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    int nc = type < mp.memoryTypeCount && !(mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    const char *e = getenv("LARECOMP_VK_CACHE_CLEAN");
    if (e) nc = atoi(e) != 0;
    if (heap_cc != nc) LOG("[vk] guest heap import: memory type %u, %s%s\n", type, nc ? "not coherent: CPU caches written back / invalidated around the GPU's use" : "coherent",
                           e ? " (LARECOMP_VK_CACHE_CLEAN)" : "");
    heap_cc = nc;
}
static bool heap_noncoherent(void) { return heap_cc > 0; }
static inline void heap_clean(uint64_t addr, uint64_t size) {  // (before the GPU reads [addr, addr+size) of the heap)
    if (heap_cc > 0 && addr && size) plat_cache_op(addr, size, false);
}

static uint64_t range_hash(uint64_t addr, uint64_t size) {
    const uint64_t *w = (const uint64_t *)(uintptr_t)addr;
    uint64_t h = 1469598103934665603ull, n = size / 8;
    for (uint64_t i = 0; i < n; i++) h = (h ^ w[i]) * 1099511628211ull;
    return h;
}
static void snap_ring_import_tail(void);  // (with the lazy chunks below)
// Decided once the game's heap is set up (SetHeapSize), which is before anything is drawn: the ring follows the heap.
static bool snap_on(void) {
    if (snap_state >= 0) return snap_state;
    uint64_t heap = kernel_heap_size();
    if (!heap) return false;  // (not decided yet)
    const char *e = getenv("LARECOMP_OVERLAP_SNAP");
    snap_state = (!e || atoi(e) != 0) && overlap_on() && !gmir_on();  // (copies: nothing read in place, see overlap_on)
    if (snap_state) {
        snap_base = (heap + 0xFFFF) & ~0xFFFFull;  // (minImportedHostPointerAlignment: 64 KB at most)
        if (snap_base + SNAP_RING > HEAP_MAX) {
            snap_state = 0;
            LOG("[vk] storage snapshots off: the game's heap fills the range\n");
        } else {
            plat_commit(HEAP_BASE + snap_base, SNAP_RING);  // (Windows: backed before the import pins it)
            heap_lazy_touch(HEAP_BASE + snap_base, SNAP_RING);  // (the lazy heap: the GPU stores there)
            LOG("[vk] storage buffers the CPU rewrites: copies at %llx (%llu MB ring after the game's heap)\n",
                (unsigned long long)(HEAP_BASE + snap_base), (unsigned long long)(SNAP_RING >> 20));
            snap_ring_import_tail();  // (lazy chunks: one imported short of the ring already is imported again over it)
        }
    }
    return snap_state;
}
static uint64_t snap_ring_end(void) { return snap_on() ? snap_base + SNAP_RING : 0; }  // (heap offset; 0: no ring)
static void snap_reset(void) {  // (vk_exec_reset: a reboot - the heap is set up again, its pages replaced)
    snap_state = -1;
    snap_base = snap_off = 0;
    snap_half = 0;
    snap_half_seq[0] = snap_half_seq[1] = 0;
    snap_gen++;
    nrs = 0;
    sb_eff_on = false;
}
static void rs_level_tick(void) {  // (a new level: every range is probed again on its next use)
    extern const char *game_level_name(void);
    static char last[64];
    const char *lv = game_level_name();
    if (lv && strncmp(lv, last, sizeof last - 1)) { snprintf(last, sizeof last, "%s", lv); rs_level_gen++; }
}
static void rs_log(RangeState *e, const char *what, bool cs_slot, uint64_t f) {  // (rare: a new range, a decision)
    static int n;
    bool out = (e->wclass & 1) && strncmp(what, "new", 3);  // (a GPU output's decision - BowWow's 1552-byte teeth / eyes: rare, always shown)
    if (e->size >= 2040 || out ? n < 100000 : n++ < 200)  // (the small per-object ranges are many: capped)
        LOG("[snap] %llx+%llu %s (%s bind, frame %llu)\n", (unsigned long long)e->addr, (unsigned long long)e->size, what, cs_slot ? "compute" : "draw", (unsigned long long)f);
}
// A copy lives until its entry remakes it (the original changed) or releases it (unused for 10 s): a half switch no
// longer remakes every copy from its original, which lost the GPU's own writes into a copy - the exposure program's
// into the lists - for a frame (renderer.m 1ea4b16). The allocator moves forward through the current half and walks
// past live copies; a slot freed by a remake (the GPU may still read it) is reused only after the half is left and
// taken again, which waits for the submission pending when it was left - the same guarantee as before.
// The offset in the current half where `need` bytes fit from `at` on, skipping live copies (with their pristine
// images); ~0 when none
static uint64_t rs_ring_fit(uint64_t at, uint64_t need) {
    uint64_t half_lo = HEAP_BASE + snap_base + (uint64_t)snap_half * SNAP_HALF;
    for (bool moved = true; moved && at + need <= SNAP_HALF;) {
        moved = false;
        for (int i = 0; i < nrs; i++) {
            const RangeState *o = &rs_tab[i];
            if (!o->copy || o->copy < half_lo || o->copy >= half_lo + SNAP_HALF) continue;
            uint64_t olo = o->copy - half_lo, ohi = (olo + o->size * (o->pristine ? 2 : 1) + 255) & ~255ull;
            if (at < ohi && at + need > olo) { at = ohi; moved = true; }
        }
    }
    return at + need <= SNAP_HALF ? at : ~0ull;
}
// `need` bytes (256-aligned) of the ring past the live copies: their guest address, or 0 when none can be taken now
// (see the half switch above). A copy being remade is skipped too: the merge in rs_copy_make reads it.
static uint64_t ring_take(uint64_t need) {
    uint64_t at = rs_ring_fit((snap_off + 255) & ~255ull, need);
    if (at == ~0ull) {  // this half is full: the other one, once the GPU is done with what it held
        int other = snap_half ^ 1;
        uint64_t seq = snap_half_seq[other], done = vk_completed_seq();
        if (seq > done) {
            if (seq > renderer_issued_seq()) return 0;  // (still being recorded: can't be waited for - in place this once)
            wait_why = "storage snapshot ring";
            vk_wait_seq(seq);
        }
        snap_half_seq[snap_half] = vk_pending_seq();
        snap_half = other;
        snap_off = 0;
        at = rs_ring_fit(0, need);
        if (at == ~0ull) {  // (the half is all live copies: not in practice - 512 entries, most far smaller)
            static int warned;
            if (warned++ < 3) LOG("[snap] copy ring full: %llu bytes in place\n", (unsigned long long)need);
            return 0;
        }
    }
    snap_off = at + need;
    return HEAP_BASE + snap_base + (uint64_t)snap_half * SNAP_HALF + at;
}
// A copy a compute dispatch binds carries the GPU's own writes into it (the exposure program 72a8da6000 keeps its
// adaptation state in the 2040-byte exposure list it reads and writes; the lists' tile data beside it is the CPU's).
// When the CPU changes the original the copy is remade from it - and the GPU's state went back to whatever the
// original held when the copy was first taken: the screen at half brightness for one frame (the path by the Face
// Shrine; two frames three apart, one per list buffer; renderer.m 69a3524). So such a copy keeps a pristine image of
// what it was copied from right behind it, and a remake merges: a byte the GPU changed (copy != pristine) that the
// CPU didn't (original == pristine) keeps the GPU's value; everything else is the original's, the CPU's write winning
// where both changed (its write is the later one, as in place). Draw-only copies have no GPU state and no image.
// The merge rule, per 4-byte word (the GPU's stores are words): a word the GPU changed (copy c != pristine p) that the
// CPU didn't touch (original o == pristine) takes the GPU's word; any CPU change keeps the CPU's whole word. Per byte,
// a word both changed in different bytes came out half one, half the other - a value neither wrote, and its pristine
// image the CPU's word, so a later write-back took it for the GPU's (ReTri #152: trees jumping, grass flashing; the
// review of #1131's write-back). Bytes taken.
static uint64_t rs_merge_words(uint8_t *o, const uint8_t *c, const uint8_t *p, uint64_t size) {
    uint64_t n = 0, i = 0;
    for (; i + 4 <= size; i += 4)
        if (memcmp(c + i, p + i, 4) && !memcmp(o + i, p + i, 4)) { memcpy(o + i, c + i, 4); n += 4; }
    for (; i < size; i++) if (c[i] != p[i] && o[i] == p[i]) { o[i] = c[i]; n++; }
    return n;
}
// A copy of e's range in the ring: its guest address, or 0 when none can be made now
static uint64_t rs_copy_make(RangeState *e, uint64_t h) {
    bool keep = e->cs_bound;
    uint64_t old = e->copy, old_p = e->pristine;
    uint64_t at = ring_take((e->size * (keep ? 2 : 1) + 255) & ~255ull);
    if (!at) return 0;
    uint8_t *dst = (uint8_t *)(uintptr_t)at;
    const uint8_t *src = (const uint8_t *)(uintptr_t)e->addr;
    memcpy(dst, src, e->size);
    // (one read of the original: the pristine image is taken from it before the merge. Read again after it, a store
    // the game made in between left the copy's old word looking like the GPU's, and the write-back put it over the
    // CPU's newer one - the review of #1137)
    if (keep) memcpy(dst + e->size, dst, e->size);
    if (keep && old && old_p) {
        // (dst holds the original: a word the GPU changed in the old copy that the CPU didn't takes the GPU's word)
        uint64_t kept = rs_merge_words(dst, (const uint8_t *)(uintptr_t)old, (const uint8_t *)(uintptr_t)old_p, e->size);
        if (kept) {
            static int n;
            extern uint64_t renderer_exec_frame(void);
            if (n++ < 20 || getenv("LARECOMP_LOG_BINDS"))
                LOG("[snap] %llx+%llu remade: %llu bytes of the GPU's kept (frame %llu)\n", (unsigned long long)e->addr,
                    (unsigned long long)e->size, (unsigned long long)kept, (unsigned long long)renderer_exec_frame());
        }
    }
    heap_clean(at, e->size);  // (with the GPU's kept bytes in)
    e->copy = at;
    e->pristine = keep ? at + e->size : 0;
    e->hash = h, e->gen = snap_gen;
    stat_snap_bytes += e->size;
    stat_snap_copies++;
    return e->copy;
}
// A copy a compute dispatch binds holds the GPU's writes into the game's memory, and only the copy does: the original
// keeps what the CPU last put there. Dropped as it was (its entry evicted from a full table), the range's next use
// took the original again, and the GPU-kept data went back to what it was when the copy was first made (#1131: an
// evicted copy of BowWow's 1552-byte teeth / eyes output held 1123 bytes of the GPU's, with the table cut to 64
// entries; cut to 32 the whole of Moriblin Cave lost its lighting). So an evicted copy's GPU bytes go back into the
// original first, by rs_copy_make's rule (rs_merge_words, per 4-byte word). That needs the GPU done with the copy (e->seq, the submission of its last bind): waited for when `wait`
// and already queued; otherwise false, and the copy is kept. Unbound for 10 s: dropped without a write-back - the
// game may have freed the range and put other data there (ReTri #152: the GPU's words landed in the new data and a
// long play corrupted the game's memory). Same as ReTri's rs_write_back (#152).
static bool rs_write_back(RangeState *e, bool wait, const char *why, uint64_t f) {
    if (!e->copy || !e->pristine) return true;  // (no GPU state: in place, or a draw-only copy)
    if (e->seq > vk_completed_seq()) {
        if (!wait || e->seq > renderer_issued_seq()) return false;
        wait_why = "storage snapshot write-back";
        vk_wait_seq(e->seq);
    }
    if (f - e->frame > 600 || e->level != rs_level_gen) return true;  // (or bound before a level change: freed with it)
    if (heap_noncoherent()) plat_cache_op(e->copy, e->size * 2, true);  // (the GPU's writes, not stale CPU lines)
    uint8_t *o = (uint8_t *)(uintptr_t)e->addr;
    const uint8_t *c = (const uint8_t *)(uintptr_t)e->copy, *p = (const uint8_t *)(uintptr_t)e->pristine;
    uint64_t n = rs_merge_words(o, c, p, e->size);
    if (n) {
        heap_clean(e->addr, e->size);
        static int logged;
        if (logged++ < 20 || getenv("LARECOMP_LOG_BINDS"))
            LOG("[snap] %llx+%llu %s: %llu bytes of the GPU's written back (frame %llu)\n", (unsigned long long)e->addr,
                (unsigned long long)e->size, why, (unsigned long long)n, (unsigned long long)f);
    }
    return true;
}
// The table-full victim: the entry bound longest ago, never one bound this frame - but a copied range (RS_COPY) only
// when every other entry was bound in the last 600 frames. Its "copied for good" is learned: made again, it starts in
// place, and its CPU rewrites race the dispatches reading it until the watch copies it again. Over a long play the
// table fills with per-object ranges of objects long gone (#1131: 22000 evictions in two hours, 2300 of them small
// per-object ranges in Moriblin Cave alone), and ranges in use were evicted and learned again. Never one bound this
// frame: its binders so far took its copy or the original, and the range made again later in the frame gave the rest
// another one. Same as ReTri's rs_victim (#152).
static int rs_victim(uint64_t f) {
    int k = -1, c = -1;
    for (int i = 0; i < nrs; i++) {
        if (rs_tab[i].frame >= f) continue;
        if (k < 0 || rs_tab[i].frame < rs_tab[k].frame) k = i;
        if (rs_tab[i].mode != RS_COPY && (c < 0 || rs_tab[i].frame < rs_tab[c].frame)) c = i;
    }
    return c >= 0 && f - rs_tab[c].frame > 600 ? c : k;
}
static void rs_release_unused(uint64_t f) {  // (every 600 frames) copies of entries unbound for 10 s go back to the ring
    static uint64_t last;
    if (f - last < 600) return;
    last = f;
    for (int i = 0; i < nrs; i++)
        if (rs_tab[i].copy && f - rs_tab[i].frame > 600 && rs_write_back(&rs_tab[i], false, "released (unused)", f))
            rs_tab[i].copy = rs_tab[i].pristine = 0;
}
// Write watch (compute-only ranges; renderer.m cf98fff / c3580a8). The CPU's rewrite of a range can't be seen in its
// bytes (the light lists are rewritten with the same bytes while the view stands still, and the race is the GPU reading
// them mid-rewrite), so a range bound only by compute slots starts in place and the OS's page write tracking tells,
// at its first bind of each frame, whether the CPU wrote any of its pages since the last look: then it is copied from
// then on. The tracking is the vertex cache's and the texture upload checks' (plat_written_pages, the shared page
// generations vc_page_gen): Windows GetWriteWatch over the guest window reserved with MEM_WRITE_WATCH, Linux the
// userfaultfd asynchronous write-protect bits read with PAGEMAP_SCAN. Neither changes a page's protection, and
// neither sees the GPU's own writes (DMA sets no dirty bit): a GPU output stays in place. The Metal backend
// write-protects the pages and catches the store in the fault handler instead; on Windows that (VirtualProtect on
// pages imported with VK_EXT_external_memory_host, NVIDIA) left the GPU reading wrong data - the picture at half
// brightness, grass and HUD digits missing - so the Vulkan backend never changes the protection of imported memory.
// Where the OS gives no tracking (Linux over a userptr or dma-buf heap: the tracking is off there, a kernel without
// PAGEMAP_SCAN, a Windows window reserved without write watch) the one-frame hash probe is the fallback, logged.
// Page granularity (4 KB; 16 KB and 64 KB kernels on arm64 Linux as the kernel reports): a store into a neighbour on
// the same page marks the range too (the lists share a page) - copied, the safe side - except a page shared with a
// small parameter block (watch_check), and a single write (an initialisation) doesn't copy (snap_storage).
// LARECOMP_OVERLAP_WATCH=0: off (compute-only ranges get the one-frame hash probe, as before).
static bool heap_is_userptr(void);  // (with the heap import below)
static int pages_cpu_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);  // (the page tables below)
#define WATCH_PAGE 4096ull  // (the page tables' page, VC_PAGE below)
static bool watch_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_OVERLAP_WATCH");
        uint32_t g;
        on = !e || atoi(e) != 0;
        if (on && pages_cpu_written(TRACK_PROBE_PAGE, 4096, 0, &g) < 0) {
            on = 0;
            LOG("[vk] storage write watch off: no page write tracking%s (the hash probe instead)\n", heap_is_userptr() ? " over a userptr heap import" : "");
        } else LOG("[vk] storage write watch %s (compute-bound ranges copied once the OS's page write tracking sees a CPU write; no page protection)\n",
                   on ? "on" : "off (LARECOMP_OVERLAP_WATCH=0)");
    }
    return on;
}
// Did the CPU write any page of the range since the range last looked (e->wgen)? The look stamps the pages (every
// look resets the OS bits, so the generation table carries what other lookers saw). 1 written, 0 not, -1 no tracking.
// A page dirty bit can't tell which range on the page was stored to. A store into a small parameter block (the
// skinning dispatch's 12-byte slot 5, rewritten every frame) says nothing about the buffers beside it: counted as
// theirs, it copied BowWow's skinning output - a GPU output the CPU reads back every frame (his chain) - so the
// dispatch wrote the copy, the CPU read the frozen original, and his body came apart as a companion indoors (Metal
// 1ea4b16). So a range of 256 bytes or more counts only its dirty pages that no watched range under 256 bytes shares;
// the light / exposure lists (32640 / 2040 bytes, one allocation the CPU memcpys) share pages only with each other
// and keep their coverage. A small range counts every dirty page of its own.
// Nor does a store beside a GPU output on a page it shares with other memory (#355, Linux: BowWow's outputs next to
// per-frame constants and CPU-written draw buffers - wherever the heap put them - were copied and his body came
// apart in the Witch's hut and in Sale's house). Metal's fault handler sees the store's address; the page bits
// don't, so the watch learns which parts of a range the GPU writes (renderer.m c50a999 learns it per program, with a
// GPU wait; the translator can't say which storage slot a store goes to - its pointers are formed once and reused
// across loops and indirect branches, some loaded from memory): while a range is in place, a part of it whose pages
// the CPU didn't touch since the last look - asked again after the hash, so a store landing between the look and
// the hash isn't taken for the GPU's - but whose bytes changed was written by the GPU (DMA sets no dirty bit).
// Parts: the range's bytes on its first page, on its pages wholly inside it, on its last page (gpu_parts bits 0-2;
// the first 4 KB of each are hashed). A store on a page wholly its own always counts. A store on its first or last
// page (shared with other memory) doesn't when that part, or its inner part (an output is written whole: BowWow's
// 22048-byte ones, whose first page a CPU-rewritten draw buffer shares, so it is never clean), or - for a range
// without an inner part - its other edge part is GPU-written. The light / exposure lists, which a program writes
// too, are rewritten by the CPU every frame - their pages are never clean - so they never look written by the GPU.
// A store on a shared page counts from a range's third look on, so the GPU's first writes (two frames at most with
// the overlap) are seen first. Learning starts again when a range is bound after more than 8 frames without or on a
// new level (snap_storage: the heap may hold something else there now) and stops after 600 looks.
// Which storage slots each compute program stores into, as the GPU reports it (#355): the GLSL compute path looks up
// every store's address in the dispatch's table of bound ranges (gfast, translate.c gfindw) and stamps the range it
// lands in; gfast_flags reads the stamps back once the dispatch is done and notes them here, per program code address
// (a program's slots keep their roles). A slot is written once a dispatch was seen storing into it, read once 8
// dispatches covering it stored nothing there; a program without stores (no STG) writes none. Until then: unknown,
// and the page heuristic in watch_check decides. The translator alone can't tell (store pointers are formed once and
// reused across loops and indirect branches, some loaded from memory).
#define CSW_MAX 128
typedef struct { uint64_t code; uint16_t written; uint8_t seen[16]; } CsWrites;
static CsWrites csw_tab[CSW_MAX];
static int ncsw;
static CsWrites *csw_of(uint64_t code, bool add) {
    if (!code) return NULL;
    for (int i = 0; i < ncsw; i++) if (csw_tab[i].code == code) return &csw_tab[i];
    if (!add || ncsw == CSW_MAX) return NULL;
    CsWrites *w = &csw_tab[ncsw++];
    memset(w, 0, sizeof *w);
    w->code = code;
    return w;
}
// One dispatch's report: the slots its table covered and the ones it stored into
static void csw_note(uint64_t code, uint16_t covered, uint16_t written) {
    CsWrites *w = csw_of(code, true);
    if (!w) return;
    uint16_t fresh = written & ~w->written;
    w->written |= written;
    for (int i = 0; i < 16; i++) if ((covered >> i & 1) && w->seen[i] < 255) w->seen[i]++;
    if (fresh) {
        static int logged;
        if (logged++ < 64) LOG("[snap] compute %llx stores into storage slots %#x (the GPU's report)\n", (unsigned long long)code, w->written);
    }
}
// 1: the program stores into the slot, 0: it doesn't, -1: not known yet
static int cs_slot_class(uint64_t code, bool stores, int slot) {
    if (!stores) return 0;
    const CsWrites *w = csw_of(code, false);
    if (!w) return -1;
    if (w->written >> slot & 1) return 1;
    return w->seen[slot] >= 8 ? 0 : -1;
}
static int snap_slot_class = -1;  // (snap_apply: the class of the compute slot being bound; -1 unknown)
static bool st_cs_stores;         // (the dispatch being recorded: its program stores - STG - at all)
// wclass bits of a range: 1 bound in a slot its program stores into, 2 in a slot it doesn't, 4 in a slot not known yet
static uint8_t wclass_bit(int cls) { return cls == 1 ? 1 : cls == 0 ? 2 : 4; }

// A watched range under 256 bytes (a parameter block) on the page at plo, other than e (watch_check)
static bool watch_small_mate(const RangeState *e, uint64_t plo) {
    for (int k = 0; k < nrs; k++) {
        const RangeState *o = &rs_tab[k];
        if (o != e && o->size < 256 && o->cs_bound && o->addr < plo + WATCH_PAGE && plo < o->addr + o->size) return true;
    }
    return false;
}
// A range a program stores into (the GPU's report; wclass 1) is the GPU's output: a store on a page it shares with other
// memory is a neighbour's - BowWow's outputs, eyes included, beside per-frame CPU data (#355). It is the CPU's when it
// lands on a page wholly inside the range or inside its allocation - the watched ranges of 256 bytes or more around it,
// less than 256 bytes apart, compute-bound: the light / exposure lists, one allocation the CPU memcpys (its two big
// lists' pages) while the exposure program stores into the small ones, which share their pages with each other.
// Another range's pages count only once that range was copied for writes on pages wholly its own (rewrites): BowWow's
// skinning outputs (22048 / 3104 bytes, 66144 for the small BowWows) lie back to back, under 256 bytes apart, and his
// spawn makes one initialisation store into each - counted for every neighbour, two spawns' worth within 8 frames
// copied one, the dispatch wrote the copy while the CPU read the frozen original, and his body came apart after an
// area load (#463; Metal ebe19c7). The big light lists are rewritten every frame: copied for their own writes a frame
// or two before the small ones follow.
// 1: a CPU write since `since`, 0: none seen.
static const char *watch_why;  // (the evidence watch_check's last 1 rests on: the copy decision's log)
static int watch_cpu_in_allocation(const RangeState *e, uint32_t since) {
    uint64_t lo = e->addr, hi = e->addr + e->size;
    for (bool grew = true; grew;) {
        grew = false;
        for (int k = 0; k < nrs; k++) {
            const RangeState *o = &rs_tab[k];
            if (o->size < 256 || !o->cs_bound || o->addr >= hi + 256 || o->addr + o->size + 256 <= lo) continue;
            if (o->addr < lo) lo = o->addr, grew = true;
            if (o->addr + o->size > hi) hi = o->addr + o->size, grew = true;
        }
    }
    for (int k = -1; k < nrs; k++) {  // (e itself, then the allocation's other ranges: a page wholly inside one of them)
        const RangeState *o = k < 0 ? e : &rs_tab[k];
        if (k >= 0 && (o == e || !o->rewrites || o->size < 256 || !o->cs_bound || o->addr < lo || o->addr + o->size > hi)) continue;
        uint64_t p1 = (o->addr + WATCH_PAGE - 1) & ~(WATCH_PAGE - 1), pe = (o->addr + o->size) & ~(WATCH_PAGE - 1);
        uint32_t g;
        if (p1 < pe && pages_cpu_written(p1, pe - p1, since, &g) == 1) { watch_why = k < 0 ? "a page wholly its own" : "a page of a rewritten range beside it"; return 1; }
    }
    return 0;
}
static int pages_seen_written(uint64_t addr, uint64_t size, uint32_t since);  // (the page tables below: no OS query)
static int watch_check(RangeState *e) {
    uint32_t since = e->wgen, now = e->wgen;
    int w = pages_cpu_written(e->addr, e->size, since, &now);  // (stamps every page of the range: the parts below read the stamps)
    e->wgen = now;
    if (w < 0) return w;
    if (e->wclass & 1) return w == 1 ? watch_cpu_in_allocation(e, since) : 0;  // (a program stores into it: the GPU said so)
    watch_why = "a page of a small range";
    if (e->size < 256) return w;
    watch_why = "a page of an input";
    if (e->wclass == 2) {  // (only ever bound where its programs don't store: an input - every dirty page counts, e69a0df)
        if (w != 1) return 0;
        for (uint64_t plo = e->addr & ~(WATCH_PAGE - 1); plo < e->addr + e->size; plo += WATCH_PAGE)
            if (!watch_small_mate(e, plo) && pages_seen_written(plo, WATCH_PAGE, since) == 1) return 1;
        return 0;
    }
    uint64_t end = e->addr + e->size, p1 = (e->addr + WATCH_PAGE - 1) & ~(WATCH_PAGE - 1), pe = end & ~(WATCH_PAGE - 1);
    uint64_t lo[3] = {e->addr, p1, pe >= p1 ? pe : end}, hi[3] = {p1 < end ? p1 : end, p1 < pe ? pe : p1, end};  // first page, inner pages, last page
    if (e->gpu_parts != 7 && e->looks < 600) {
        for (int i = 0; i < 3; i++) {
            if (lo[i] >= hi[i] || (e->gpu_parts >> i & 1)) continue;
            uint64_t n = hi[i] - lo[i] < WATCH_PAGE ? hi[i] - lo[i] : WATCH_PAGE;  // (a page of each part: an output is rewritten whole)
            uint64_t h = range_hash(lo[i], n);
            uint32_t g2;  // (asked again after the hash: a CPU store between the look and the hash is the CPU's; its stamp
                          //  stays newer than e->wgen, so the next look counts it)
            if (e->looks && h != e->seg_hash[i] && pages_seen_written(lo[i], n, since) == 0 && pages_cpu_written(lo[i], n, now, &g2) == 0) {
                e->gpu_parts |= (uint8_t)(1u << i);
                static int logged;
                if (logged++ < 200) LOG("[snap] %llx+%llu GPU-written (%s: its bytes changed with no CPU write)\n", (unsigned long long)e->addr,
                                        (unsigned long long)e->size, i == 0 ? "first page" : i == 1 ? "inner pages" : "last page");
            }
            e->seg_hash[i] = h;
        }
    }
    e->looks++;
    if (w != 1) return 0;
    watch_why = "a page wholly its own";
    if (lo[1] < hi[1] && pages_seen_written(lo[1], hi[1] - lo[1], since) == 1) return 1;  // (a page wholly its own)
    watch_why = "its first / last page, shared";
    if (e->looks < 3) return 0;  // (a new range: the GPU's first writes first)
    for (int i = 0; i < 3; i += 2) {  // its first and last page, shared with other memory
        if (lo[i] >= hi[i]) continue;
        bool inner = lo[1] < hi[1];
        if ((e->gpu_parts >> i & 1) || (e->gpu_parts & 2) || (!inner && (e->gpu_parts >> (2 - i) & 1))) continue;  // (the GPU's: a store there is a neighbour's)
        uint64_t plo = lo[i] & ~(WATCH_PAGE - 1);
        if (!watch_small_mate(e, plo) && pages_seen_written(plo, WATCH_PAGE, since) == 1) return 1;
    }
    return 0;  // (only pages shared with small parameter blocks, or GPU-written parts' neighbours, were written)
}

// The address a binder of [addr, addr+size) uses: the original or its copy (cs_slot: bound by a compute dispatch)
static uint64_t snap_storage(uint64_t addr, uint64_t size, bool cs_slot) {
    if (!snap_on() || !addr || !size || addr < HEAP_BASE || addr - HEAP_BASE + size > snap_base) return addr;
    if (size > SNAP_HALF / 2) {  // (the tile lists grow with the render resolution: ~1.2 MB at 7680x4320; a half holds two of these)
        static int logged;
        if (logged++ < 4) LOG("[vk] storage range %llx+%llu too large for a snapshot: read in place\n", (unsigned long long)addr, (unsigned long long)size);
        return addr;
    }
    if (kernel_heap_size() > snap_base) {  // (the game grew its heap into the ring: off from now on)
        static bool logged;
        if (!logged) { logged = true; LOG("[vk] storage snapshots off: the game's heap grew into the ring\n"); }
        snap_state = 0;
        return addr;
    }
    extern int nvn_pool_flags_at(uint64_t addr);
    int pf = nvn_pool_flags_at(addr);
    if (pf < 0 || (pf & 1)) return addr;  // (CPU_NO_ACCESS: static data, nothing to race with)
    rs_level_tick();
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    rs_release_unused(f);
    // A draw's storage read from the game's per-frame pools (CPU_UNCACHED | GPU_UNCACHED, 0x12: the 64-byte per-object
    // blocks at changing addresses, hundreds a frame) is copied without an entry: a fresh range every frame filled the
    // table in a few minutes, and the table starting over remade every copy from its original - the exposure list's
    // GPU state with it (one dark frame per list buffer, see rs_copy_make). Its slot is free again at once: reused only
    // after the half is left and taken again (the wait in ring_take), as a remade copy's old slot.
    if (!cs_slot && (pf & 0x13) == 0x12 && size <= 65536) {
        uint64_t at = ring_take((size + 255) & ~255ull);
        if (!at) return addr;
        memcpy((void *)(uintptr_t)at, (const void *)(uintptr_t)addr, size);
        heap_clean(at, size);
        stat_snap_bytes += size;
        stat_snap_copies++;
        return at;
    }
    RangeState *e = NULL;
    for (int i = 0; i < nrs; i++) if (rs_tab[i].addr == addr && rs_tab[i].size == size) { e = &rs_tab[i]; break; }
    uint64_t c;
    if (!e) {
        int k = nrs;
        if (nrs == 512) {  // table full: an entry bound long ago makes room (never the whole table at once; rs_victim)
            // (every range bound this frame, or the victim's copy still being recorded: in place this once, unrecorded,
            // like every other binder of it this frame; its GPU bytes go back into the original first: rs_write_back)
            k = rs_victim(f);
            if (k < 0 || !rs_write_back(&rs_tab[k], true, "evicted", f)) {
                static int logged;
                if (logged++ < 20) LOG("[snap] %llx+%llu in place this once: the table is full (%s) (%s bind, frame %llu)\n", (unsigned long long)addr,
                                       (unsigned long long)size, k < 0 ? "every range bound this frame" : "the oldest's copy still being recorded",
                                       cs_slot ? "compute" : "draw", (unsigned long long)f);
                return addr;
            }
            rs_log(&rs_tab[k], "evicted (table full, bound longest ago)", cs_slot, f);
        } else nrs++;
        e = &rs_tab[k];
        memset(e, 0, sizeof *e);
        rs_store_frame[e - rs_tab] = 0;
        e->addr = addr, e->size = size, e->mode = RS_PROBE, e->level = rs_level_gen, e->frame = f, e->seq = vk_pending_seq();
        e->cs_bound = cs_slot;
        if (cs_slot) e->wclass = wclass_bit(snap_slot_class);
        if (!cs_slot) e->mode = RS_COPY, e->draw_bound = true;  // a draw's storage read: copied for good (see above)
        else if (watch_on()) {  // a compute-only range: in place; the first CPU write its pages' tracking shows makes it a copy
            e->mode = RS_PLACE;
            watch_check(e);  // (from now: the look stamps its pages)
            rs_log(e, "new: in place, CPU writes tracked", cs_slot, f);
            return addr;
        }
        // the probe frame (or the first copy): every binder this frame takes this copy (frame == f below); a probe's
        // decision is at the next frame's use, when a CPU rewrite can have happened
        c = rs_copy_make(e, range_hash(addr, size));
        if (!c) {  // (no copy possible now: the entry is dropped - not probed yet - and the range is created again next time)
            rs_log(e, "no copy now (the ring's other half is still in flight): in place this once", cs_slot, f);
            if (k != --nrs) { rs_tab[k] = rs_tab[nrs]; rs_store_frame[k] = rs_store_frame[nrs]; }  // (an evicted slot: the last entry moves in)
            return addr;
        }
        rs_log(e, cs_slot ? "new: probe" : "new: copy (a draw's storage read)", cs_slot, f);
        return c;
    }
    if (cs_slot) e->cs_bound = true; else e->draw_bound = true;
    e->seq = vk_pending_seq();  // (rs_write_back: the GPU is done with the copy once this submission is)
    if (e->frame == f) {  // (bound again this frame)
        if (cs_slot) e->wclass |= wclass_bit(snap_slot_class);
        if (e->mode == RS_PLACE && cs_slot) return addr;
        if (!cs_slot && e->mode != RS_COPY) {  // (a draw's storage read of a range probed / settled in place this frame: copied for good)
            e->mode = RS_COPY;
            rs_log(e, "-> copy (a draw's storage read)", cs_slot, f);
            c = rs_copy_make(e, range_hash(addr, size));
            return c ? c : addr;
        }
        if (e->copy) return e->copy;
        c = rs_copy_make(e, e->hash);
        return c ? c : addr;
    }
    // probe again on a new level or after 10 s unused - only the hash fallback's in-place ranges: a copied range stays
    // copied (a draw's storage read, a CPU store seen), a watched one just gets its pages armed again
    bool again = !watch_on() && e->mode == RS_PLACE && (e->level != rs_level_gen || f - e->frame > 600);
    if (e->mode == RS_PLACE && (e->level != rs_level_gen || f - e->frame > 8))  // (the watch's learning, again: the heap there may be reused)
        e->gpu_parts = 0, e->looks = 0, e->wclass = 0;
    if (cs_slot) e->wclass |= wclass_bit(snap_slot_class);  // (how its program uses the slot: the GPU's report)
    e->level = rs_level_gen;
    e->frame = f;
    if (!cs_slot && e->mode != RS_COPY) {  // a draw reads it as storage: copied for good (see above)
        e->mode = RS_COPY;
        rs_log(e, "-> copy (a draw's storage read)", cs_slot, f);
        c = rs_copy_make(e, range_hash(addr, size));
        return c ? c : addr;
    }
    if (e->mode == RS_PLACE && e->cs_bound && watch_on()) {  // (tracked: the OS's dirty bits decide, no hash)
        uint32_t since = e->wgen;
        if (watch_check(e) != 1) return addr;
        // A write once (an initialisation: BowWow's skinning buffers at his spawn) stays in place; writes that keep
        // coming (within 8 frames of the previous one) are the CPU rewriting it: copied from now on (renderer.m 1ea4b16)
        int k = (int)(e - rs_tab);
        if (!rs_store_frame[k] || f - rs_store_frame[k] > 8) { rs_store_frame[k] = f; e->wrun = f; return addr; }
        // Unless it is not a known input (wclass 2): a GPU output - or a range whose use isn't known yet - is copied
        // only once the writes kept coming for 30 frames (#555). Its copy is where the dispatch writes, but the draws
        // read the original through shader global memory, and the CPU reads it back (his chain): BowWow's skinning
        // outputs (22048 bytes; 1552, his teeth and eyes) drew the frozen pose of the moment the copy was made - teeth
        // gone, parts and chain misplaced, stray triangles - until a reload made new entries. His setup writes come in
        // bursts: a few frames apart at a level load, or squeezed into consecutive frames where that load stalls the
        // renderer (8.7 s on lavapipe, 4 frames: everything of his copied); first entering his room in the Moblins'
        // cave (Windows / AMD). The light / exposure lists the CPU rewrites every frame are copied 30 frames after
        // their first write (on the logo screens).
        if (e->wclass != 2 && f - e->wrun < 30) { rs_store_frame[k] = f; return addr; }
        e->mode = RS_COPY;
        {   // (written on a page wholly its own: the CPU rewrites the range itself - its allocation's other ranges count its pages now)
            uint64_t p1 = (addr + WATCH_PAGE - 1) & ~(WATCH_PAGE - 1), pe = (addr + size) & ~(WATCH_PAGE - 1);
            e->rewrites = p1 < pe && pages_seen_written(p1, pe - p1, since) == 1;
        }
        {
            char why[160];
            snprintf(why, sizeof why, "-> copy (CPU writes keep coming on its own pages: %s; %s)", watch_why,  // (wclass: is it a GPU output?)
                     e->wclass & 1 ? "a program stores into it" : e->wclass == 2 ? "an input" : "use not known yet");
            rs_log(e, why, cs_slot, f);
        }
        c = rs_copy_make(e, range_hash(addr, size));
        return c ? c : addr;
    }
    if (e->mode == RS_PLACE && !again && e->cs_bound) return addr;
    uint64_t h = range_hash(addr, size);
    if (again && !e->draw_bound) {  // (a draw-read range stays a copy across levels)
        e->mode = RS_PROBE;
        rs_log(e, "probe again (level / unused)", cs_slot, f);
        c = rs_copy_make(e, h);
        return c ? c : addr;
    }
    switch (e->mode) {
    case RS_PLACE:  // (never a compute slot's: a change can only be the CPU's)
        if (h == e->hash) return addr;
        e->mode = RS_COPY;
        rs_log(e, "in place -> copy (changed later)", cs_slot, f);
        break;
    case RS_PROBE:  // the use after the probe: did the CPU touch the original meanwhile?
        if (h == e->hash) { e->mode = RS_PLACE; e->copy = e->pristine = 0; rs_log(e, "probe -> in place (unchanged)", cs_slot, f); return addr; }
        e->mode = RS_COPY;
        rs_log(e, "probe -> copy (the CPU rewrote it)", cs_slot, f);
        break;
    default:  // RS_COPY
        if (h == e->hash && e->copy) return e->copy;  // unchanged: the copy (maybe GPU-written: its state) is current
        break;
    }
    c = rs_copy_make(e, h);
    return c ? c : addr;
}

// (debug) LARECOMP_LOG_BINDS=1: guest memory the GPU reads in place, per frame (bytes bound; distinct ranges once),
// and the ranges of the previous frame whose contents the game rewrote by the time this frame is translated: with
// the frame fence deferred (overlap) the GPU may still read them - the racing data. kind: 0 vertex, 1 index,
// 2 storage (a draw's read), 3 compute slot.
static void bind_note(int kind, uint64_t addr, uint64_t size) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LOG_BINDS") != NULL;
    if (!on || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || size < 8) return;
    extern int nvn_pool_flags_at(uint64_t addr);
    enum { REC = 8192 };
    static struct { uint64_t addr, size, hash; uint8_t kind; } rec[REC];
    static int nrec;
    static uint64_t frame, all[4], uniq[4], wr[4];
    static uint32_t n[4];
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    if (f != frame) {
        // the previous frame's ranges, rewritten since?
        uint64_t chg[4] = {0}, chgn[4] = {0};
        int shown = 0;
        for (int i = 0; i < nrec; i++) {
            if (range_hash(rec[i].addr, rec[i].size) == rec[i].hash) continue;
            chg[rec[i].kind] += rec[i].size; chgn[rec[i].kind]++;
            if (frame % 120 == 0 && shown++ < 12)
                LOG("[race] frame %llu %s %llx+%llu pool flags %#x\n", (unsigned long long)frame,
                    rec[i].kind == 0 ? "vertex" : rec[i].kind == 1 ? "index" : rec[i].kind == 2 ? "storage" : "compute",
                    (unsigned long long)rec[i].addr, (unsigned long long)rec[i].size, nvn_pool_flags_at(rec[i].addr));
        }
        if (frame % 120 == 0 || chgn[0] + chgn[1] + chgn[2] + chgn[3])
            LOG("[binds] frame %llu: vertex %llu KB (%llu KB distinct, %u binds), index %llu KB (%llu), storage %llu KB (%llu, %u), compute %llu KB (%llu) | in CPU-writable pools: %llu/%llu/%llu/%llu KB | rewritten since: vertex %llu KB/%llu, index %llu KB/%llu, storage %llu KB/%llu, compute %llu KB/%llu\n",
                (unsigned long long)frame, (unsigned long long)(all[0] >> 10), (unsigned long long)(uniq[0] >> 10), n[0], (unsigned long long)(all[1] >> 10), (unsigned long long)(uniq[1] >> 10),
                (unsigned long long)(all[2] >> 10), (unsigned long long)(uniq[2] >> 10), n[2], (unsigned long long)(all[3] >> 10), (unsigned long long)(uniq[3] >> 10),
                (unsigned long long)(wr[0] >> 10), (unsigned long long)(wr[1] >> 10), (unsigned long long)(wr[2] >> 10), (unsigned long long)(wr[3] >> 10),
                (unsigned long long)(chg[0] >> 10), (unsigned long long)chgn[0], (unsigned long long)(chg[1] >> 10), (unsigned long long)chgn[1],
                (unsigned long long)(chg[2] >> 10), (unsigned long long)chgn[2], (unsigned long long)(chg[3] >> 10), (unsigned long long)chgn[3]);
        nrec = 0; memset(all, 0, sizeof all); memset(uniq, 0, sizeof uniq); memset(n, 0, sizeof n); memset(wr, 0, sizeof wr);
        frame = f;
    }
    all[kind] += size; n[kind]++;
    for (int i = 0; i < nrec; i++) if (rec[i].addr == addr && rec[i].size == size) return;
    if (nrec == REC) return;
    rec[nrec].addr = addr; rec[nrec].size = size; rec[nrec].kind = (uint8_t)kind;
    rec[nrec].hash = range_hash(addr, size);
    nrec++;
    uniq[kind] += size;
    int pf = nvn_pool_flags_at(addr);
    if (pf < 0 || !(pf & 1)) wr[kind] += size;  // (distinct bytes in pools the CPU can write: what a snapshot would copy)
}

// Before a draw (stages 0 and 1: the slots the shader reads addresses of, si->ssbo_read) or a dispatch (stage 5: every
// bound slot): the stage's effective storage table, with the copies' addresses where a range is snapshotted. Every
// reader of the table in the draw / dispatch (drv_dedupe, cbuf_info, gmem_direct_pick, gmem_chunk_bind, gfast_prepare,
// vc_mark_sbufs) takes sbufs(stage); st.sbuf itself keeps the game's bindings (rehashed next frame).
static void snap_apply(int stage, uint32_t read_mask) {
    bool on = snap_on();
    // Frame interpolation (renderer.m): a replay's draw binds the table the frame's same draw had (its copies, made when
    // it ran) and never touches the snapshot table - run there, it released copies and remade them from live memory
    if (g_interp_replaying && stage < 2) {
        const Range *lg = interp_cbuf(4 + stage, 0, 0, st.sbuf[stage], sizeof st.sbuf[stage], 0);
        sb_eff_on = true;
        memcpy(sb_eff[stage], lg, sizeof sb_eff[stage]);
        return;
    }
    for (int i = 0; i < 16; i++)
        if (st.sbuf[stage][i].addr && ((read_mask >> i) & 1)) bind_note(stage == 5 ? 3 : 2, st.sbuf[stage][i].addr, st.sbuf[stage][i].size);
    if (!on) {
        sb_eff_on = false;
        if (g_interp_log && stage < 2) interp_cbuf(4 + stage, 0, 0, st.sbuf[stage], sizeof st.sbuf[stage], 0);
        if (heap_noncoherent())  // (the ranges read in place)
            for (int i = 0; i < 16; i++) if ((read_mask >> i) & 1) heap_clean(st.sbuf[stage][i].addr, st.sbuf[stage][i].size);
        return;
    }
    sb_eff_on = true;
    memcpy(sb_eff[stage], st.sbuf[stage], sizeof sb_eff[stage]);
    for (int i = 0; i < 16; i++) {
        Range *r = &sb_eff[stage][i];
        if (!r->addr || !((read_mask >> i) & 1)) continue;
        snap_slot_class = stage == 5 ? cs_slot_class(st.program->stages[5].code_addr, st_cs_stores, i) : -1;
        r->addr = snap_storage(r->addr, r->size, stage == 5);
        snap_slot_class = -1;
        heap_clean(r->addr, r->size);  // (the copy or the original, whichever the stage reads)
    }
    if (g_interp_log && stage < 2) interp_cbuf(4 + stage, 0, 0, sb_eff[stage], sizeof sb_eff[stage], 0);
}

// The driver constants of a graphics stage (cbuf 0, size bytes): zero but for the stage's storage buffer table at
// base (16 bytes an entry: address low, high, size). Compared by the entries within size.
static VkSpan drv_dedupe(int stage, uint64_t size) {
    static struct { uint64_t seq, size; int stage; Range sb[16]; VkSpan span; } last[2];
    int slot = stage == 1;
    uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
    int ne = size > base ? (int)((size - base + 15) / 16) : 0;
    if (ne > 16) ne = 16;
    uint64_t seq = vk_pending_seq();
    const Range *sb = sbufs(stage);  // (overlap: a snapshotted range's copy)
    if (last[slot].seq == seq && last[slot].size == size && last[slot].stage == stage &&
        !memcmp(last[slot].sb, sb, (size_t)ne * sizeof(Range))) {
        prof_cb_reused++;
        return last[slot].span;
    }
    uint32_t drv[0x800 / 4];
    memset(drv, 0, size);
    for (int i = 0; i < ne; i++) {  // (an entry may run past size: drv is 0x800 bytes, only size of them are copied)
        uint32_t *e = &drv[(base + 16 * i) / 4];
        e[0] = (uint32_t)sb[i].addr;
        e[1] = (uint32_t)(sb[i].addr >> 32);
        e[2] = (uint32_t)sb[i].size;
    }
    VkSpan s = vk_transient_copy(drv, size, 256);
    last[slot].seq = seq; last[slot].size = size; last[slot].stage = stage; last[slot].span = s;
    memcpy(last[slot].sb, sb, (size_t)ne * sizeof(Range));
    prof_cb_copied++;
    return s;
}

// (multiview) the range and size cbuf_info binds for constant buffer k >= 3 of a stage. false: nothing bound
static bool cbuf_range(int stage, const ShaderInfo *si, int k, Range *r, uint64_t *size) {
    int idx = k - 3;
    *r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    if (!r->addr) return false;
    uint64_t sz = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if ((si->cbuf_dynamic & (1u << k)) && r->size) sz = r->size > 0x10000 ? 0x10000 : r->size;
    if (sz > r->size && r->size) sz = r->size;
    if (sz < 16) sz = 16;
    *size = sz;
    return true;
}
// (multiview) eye `eye`'s substitute for a bound range as cbuf_info makes it (the main camera, or a block with its
// matrices patched); false: not the camera's. Shared by the draws of a submission (as cam_patched).
static bool cam_sub(int stage, Range r, uint64_t size, int eye, VkSpan *out) {
    if (!cam_override_active()) return false;
    bool hit = false;
    if (size <= 320) {
        static struct { uint64_t addr, size, seq; uint32_t epoch; int8_t eye; bool hit; VkSpan span; } memo[256];
        uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (r.addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
        uint32_t epoch = cam_override_epoch(), slot = (uint32_t)(h ^ (h >> 32)) & 255;
        if (memo[slot].seq == seq && memo[slot].addr == r.addr && memo[slot].size == size && memo[slot].epoch == epoch && memo[slot].eye == eye) {
            hit = memo[slot].hit;
            if (hit) *out = memo[slot].span;
        } else {
            uint8_t cb[320];
            cam_override_set_eye(eye);
            hit = cam_override_ubo(stage, r.addr, r.size, cb);
            cam_override_set_eye(g_eye == 1);
            if (hit) *out = vk_transient_copy(cb, size, 256);
            memo[slot].addr = r.addr, memo[slot].size = size, memo[slot].seq = seq, memo[slot].epoch = epoch, memo[slot].eye = (int8_t)eye;
            memo[slot].hit = hit, memo[slot].span = hit ? *out : (VkSpan){0};
        }
        if (hit) return true;
    }
    if (size <= 4096) {
        cam_override_set_eye(eye);
        hit = cam_patched_eye(r.addr, size, eye, out);
        cam_override_set_eye(g_eye == 1);
    }
    return hit;
}
// (multiview) the [eye 0 | eye 1] copy of a camera block: eye 1's `rows` rows (16 bytes) after eye 0's
static bool cam_pair(int stage, Range r, uint64_t size, uint32_t rows, VkDescriptorBufferInfo *out) {
    uint64_t stride = (uint64_t)rows * 16;
    if (!rows || size > stride || stride + size > 65536) return false;
    static struct { uint64_t addr, size, stride, seq; uint32_t epoch; VkSpan span; } memo[256];
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (r.addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full) ^ stride;
    uint32_t epoch = cam_override_epoch(), slot = (uint32_t)(h ^ (h >> 32)) & 255;
    if (memo[slot].seq == seq && memo[slot].addr == r.addr && memo[slot].size == size && memo[slot].stride == stride &&
        memo[slot].epoch == epoch) {
        *out = ubo_span(memo[slot].span, stride + size);
        return true;
    }
    VkSpan e0, e1;
    if (!cam_sub(stage, r, size, 0, &e0) || !cam_sub(stage, r, size, 1, &e1)) return false;
    VkSpan sp = vk_transient(stride + size, 256);
    memcpy(sp.ptr, e0.ptr, size);
    memcpy((uint8_t *)sp.ptr + stride, e1.ptr, size);
    memo[slot].addr = r.addr, memo[slot].size = size, memo[slot].stride = stride, memo[slot].seq = seq, memo[slot].epoch = epoch;
    memo[slot].span = sp;
    *out = ubo_span(sp, stride + size);
    return true;
}

static uint64_t early_n[2], share_n[2];  // ([seen] log) draws left out early: the eyes' colour pass, an in-between's shared targets; a replay's blocks: shared, copied
// (a replay) its uniform blocks come from the frame's log, where every draw has its own copy. Draws that bind the same guest
// range with the same bytes share one upload, as the frame's own draws do (guest_copy). The bytes are compared, so a block
// rewritten between two draws gets its own. LARECOMP_VR_REPLAY_SHARE=0: an upload per draw, as before.
static VkSpan replay_copy(uint64_t addr, const void *src, uint64_t size) {
    static struct { uint64_t addr, size, seq; const void *src; VkSpan span; } memo[2048];
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VR_REPLAY_SHARE"); on = !e || atoi(e) != 0; }
    if (!on || !g_interp_replaying || g_eye < 0) return vk_transient_copy(src, size, 256);
    uint64_t seq = vk_pending_seq(), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t k = (uint32_t)(h ^ (h >> 32)) & 2047;
    // (src lives as long as its replay, and a replay ends with a submission: another seq)
    if (memo[k].seq == seq && memo[k].addr == addr && memo[k].size == size && (memo[k].src == src || !memcmp(memo[k].src, src, size))) {
        share_n[0]++;
        return memo[k].span;
    }
    share_n[1]++;
    VkSpan s = vk_transient_copy(src, size, 256);
    memo[k].addr = addr, memo[k].size = size, memo[k].seq = seq, memo[k].src = src, memo[k].span = s;
    return s;
}

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into transient memory.
static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    static const uint8_t zeros[0x10000];
    if (k == 0) {
        if (stage != 5 && cbuf_lean()) {  // (the size as below)
            uint64_t size = si->cbuf_size[0] > 0x800 ? 0x800 : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
            return ubo_span(drv_dedupe(stage, size), size);
        }
        uint32_t drv[0x800 / 4] = {0};
        const Range *sb = sbufs(stage);  // (overlap: a snapshotted range's copy)
        if (stage == 5) {
            drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
            for (int i = 0; i < 16; i++) {
                uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
                uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                e[0] = (uint32_t)sb[i].addr; e[1] = (uint32_t)(sb[i].addr >> 32); e[2] = (uint32_t)sb[i].size;
            }
        } else {
            uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)sb[i].addr;
                e[1] = (uint32_t)(sb[i].addr >> 32);
                e[2] = (uint32_t)sb[i].size;
            }
        }
        uint64_t size = si->cbuf_size[0] > sizeof drv ? sizeof drv : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (size < 0x500 && stage == 5) size = 0x500;
        return ubo_span(copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256), size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, size, 256), size);
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
    if (held_blocks && stage < 2)
        for (int i = 0; i < HELD_BLOCKS; i++)
            if (held_blocks[i].size >= size && held_blocks[i].stage == stage && held_blocks[i].idx == idx) return ubo_span(vk_transient_copy(held_blocks[i].b, size, 256), size);
    if (g_mvp && stage < 2 && ((g_mv_bits[stage] >> k) & 1)) {  // (multiview: both eyes' copies, eye 1's rows apart)
        VkDescriptorBufferInfo pb;
        if (cam_pair(stage, r, size, si->cbuf_mv_rows[k], &pb)) { cc_mark(stage, idx); mvs.cam_draws++; return pb; }
    }
    if (cam_override_active() && size <= 320) {  // (free-camera probe, runtime/nvn/cam_override.c: the main camera's host copy)
        uint8_t cb[320];
        if (cam_override_ubo(stage, r.addr, r.size, cb)) { cc_mark(stage, idx); mv_cam_shared(stage, k); return ubo_span(vk_transient_copy(cb, size, 256), size); }
    }
    if (cam_override_active() && size <= 4096) {  // (the camera's matrices copied into the pass's other blocks: cam_override_patch)
        VkSpan ps;
        if (cam_patched(r.addr, size, &ps)) { cc_mark(stage, idx); mv_cam_shared(stage, k); return ubo_span(ps, size); }
    }
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    // (lazy heap chunks) pointers in it import their chunks: scanned once per shared copy (LARECOMP_VK_NO_SCAN_ONCE=1:
    // at every draw, as before)
    static int scan_once = -1;
    if (scan_once < 0) scan_once = getenv("LARECOMP_VK_NO_SCAN_ONCE") == NULL;
    if (g_interp_log && stage < 2) {  // (frame interpolation: logged / blended copy; compared over the bytes the shader reads)
        uint64_t used = si->cbuf_used[k] && si->cbuf_used[k] < size ? si->cbuf_used[k] : size;
        const void *src = interp_cbuf(stage, k, idx, (const void *)(uintptr_t)r.addr, size, used);
        if (src != (const void *)(uintptr_t)r.addr) return ubo_span(replay_copy(r.addr, src, size), size);
    }
    if (gc_lazy && si->uses_gmem && scan_once) return ubo_span(guest_copy_ex(r.addr, size, true), size);
    if (gc_lazy && si->uses_gmem) gc_scan_pointers((const uint32_t *)(uintptr_t)r.addr, size);
    return ubo_span(guest_copy(r.addr, size), size);
}

// Global memory (shader LDG/STG, maxwell_gmem_base = HEAP_BASE): the guest heap imported as a GPU buffer
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so compute results land in guest
// memory. The import pins its pages, so it covers only the heap the game set up (SetHeapSize), made on first use.
// LARECOMP_VK_NO_GMEM=1: no import, reads return zero.
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;

// Host memory [host, host + size) as a buffer (VK_EXT_external_memory_host; page-aligned). The allocation's result:
// out of memory tells whole_import_probe_oom to go lazy.
static VkResult host_import_ptr(void *host, uint64_t size, VkBuffer *out_buf, VkDeviceMemory *out_mem, bool bda) {
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &mp) != VK_SUCCESS || !mp.memoryTypeBits)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host};
    VkMemoryAllocateFlagsInfo fl = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = &imp, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = bda ? (void *)&fl : (void *)&imp, .allocationSize = size,
                               .memoryTypeIndex = (uint32_t)__builtin_ctz(mp.memoryTypeBits)};
    VkDeviceMemory mem;
    VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) return r;
    heap_note_type(ai.memoryTypeIndex);
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      (bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0)};
    VkBuffer buf;
    r = vkCreateBuffer(g_vk.dev, &bi, NULL, &buf);
    if (r != VK_SUCCESS) { vkFreeMemory(g_vk.dev, mem, NULL); return r; }
    r = vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    if (r != VK_SUCCESS) { vkDestroyBuffer(g_vk.dev, buf, NULL); vkFreeMemory(g_vk.dev, mem, NULL); return r; }
    *out_buf = buf;
    *out_mem = mem;
    return VK_SUCCESS;
}
// Heap bytes [off, off + size) as a buffer (a page-aligned range of the mapped heap).
static bool host_import(uint64_t off, uint64_t size, VkBuffer *out_buf, VkDeviceMemory *out_mem, bool bda) {
    // (soft page write tracking: the kernel driver pins the pages for writing, which fails on a page the tracking
    // protected read-only - Mali's kbase refused the whole import, at random when a query re-protected pages meanwhile.
    // Queries hold off while the import pins: plat_os_write_begin / _end.)
    plat_os_write_begin(HEAP_BASE + off, size);
    bool ok = host_import_ptr((void *)(uintptr_t)(HEAP_BASE + off), size, out_buf, out_mem, bda) == VK_SUCCESS;
    plat_os_write_end();
    if (!ok) LOG("[vk] host import of %llu MB at heap +%llu MB refused\n", (unsigned long long)(size >> 20), (unsigned long long)(off >> 20));
    return ok;
}

// One import of the whole heap, tried once at the start where it should fit but not by much (device.c
// whole_import_fits: g_vk.heap_probe): HEAP_MAX of scratch host memory imported and used by one submission, then
// freed. True: it ran out of memory (the import or the submission: issue #205's driver took the import and failed
// the first submission), and the heap is imported in lazy chunks instead - decided here, at device creation (vk_exec_init),
// before any shader is translated or the game starts. Costs: the import pins HEAP_MAX of RAM for a moment (well under a
// second). Any other failure: logged, and the heap is imported as one buffer as before.
// LARECOMP_VK_SIM_HEAP_OOM=1: the probe runs, then reports out of memory (tests the fallback on any GPU).
static bool whole_import_probe_oom(void) {
    const uint64_t size = HEAP_MAX, align = 64 << 10;  // (minImportedHostPointerAlignment: 4 KB here, 64 KB at most)
    const char *sim = getenv("LARECOMP_VK_SIM_HEAP_OOM");
    rec_drain();  // (the queue below is the recorder's: idle and empty while this runs)
    uint64_t t0 = plat_now_ns();
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    const char *step = "host memory";
    void *raw = malloc(size + align);
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    if (raw) {
        step = "import";
        r = host_import_ptr((void *)(((uintptr_t)raw + align - 1) & ~(uintptr_t)(align - 1)), size, &buf, &mem, false);
    }
    if (r == VK_SUCCESS) {  // a submission that uses it: where the driver makes it resident
        step = "submission";
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = g_vk.qfam};
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkCommandBuffer cb = VK_NULL_HANDLE;
        r = vkCreateCommandPool(g_vk.dev, &pi, NULL, &pool);
        if (r == VK_SUCCESS) r = vkCreateFence(g_vk.dev, &fi, NULL, &fence);
        if (r == VK_SUCCESS) {
            VkCommandBufferAllocateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                              .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            r = vkAllocateCommandBuffers(g_vk.dev, &ci, &cb);
        }
        if (r == VK_SUCCESS) {
            VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                           .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vkBeginCommandBuffer(cb, &bi);
            vkCmdFillBuffer(cb, buf, 0, 256, 0);         // (zeros into zeroed memory: the start and the end of it)
            vkCmdFillBuffer(cb, buf, size - 256, 256, 0);
            r = vkEndCommandBuffer(cb);
        }
        if (r == VK_SUCCESS) {
            VkCommandBufferSubmitInfo cbs = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
            VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbs};
            extern void vk_queue_lock(void), vk_queue_unlock(void);  // (the queue's external sync: record.c, runtime/xr)
            vk_queue_lock();
            r = vkQueueSubmit2(g_vk.queue, 1, &si, fence);
            vk_queue_unlock();
            if (r == VK_SUCCESS) r = vkWaitForFences(g_vk.dev, 1, &fence, VK_TRUE, 10000000000ull);
        }
    }
    if (r == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
    if (fence) vkDestroyFence(g_vk.dev, fence, NULL);
    if (pool) vkDestroyCommandPool(g_vk.dev, pool, NULL);
    if (buf) vkDestroyBuffer(g_vk.dev, buf, NULL);
    if (mem) vkFreeMemory(g_vk.dev, mem, NULL);
    free(raw);
    bool oom = r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY;
    if (r == VK_SUCCESS && sim && atoi(sim)) { oom = true; r = VK_ERROR_OUT_OF_DEVICE_MEMORY; step = "simulated (LARECOMP_VK_SIM_HEAP_OOM)"; }
    unsigned ms = (unsigned)((plat_now_ns() - t0) / 1000000);
    if (oom)
        LOG("[vk] guest heap: one import of %llu MB ran out of memory (%s, error %d, %u ms): falling back to chunks "
            "imported as the game binds them\n", (unsigned long long)(size >> 20), step, r, ms);
    else if (r != VK_SUCCESS)
        LOG("[vk] guest heap: one import of %llu MB failed to test (%s, error %d, %u ms): one buffer as before\n",
            (unsigned long long)(size >> 20), step, r, ms);
    else
        LOG("[vk] guest heap: one import of %llu MB works here (%u ms)\n", (unsigned long long)(size >> 20), ms);
    return oom;
}

static bool gmem_import(uint64_t size) {
    VkBuffer buf;
    VkDeviceMemory mem;
    if (!host_import(0, size, &buf, &mem, false)) return false;
    if (gmem_buf) vk_defer_buffer(gmem_buf, gmem_mem);  // the heap grew: the pending submission may still use the old import
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    LOG("[vk] guest heap imported for shader global memory: %llu MB\n", (unsigned long long)(size >> 20));
    return true;
}

// Linux, AMD (RADV): the import above is a userptr buffer, and amdgpu checks every page of a userptr buffer again on
// each submission - 3.2 GB of heap, ~45 ms of driver time a frame on a ROG Ally X, Steam Deck, Radeon laptops (issues
// #40, #51). Here the heap is instead allocated by the driver (cached system memory, exported as a dma-buf) and that
// memory is mapped at HEAP_BASE before the game starts, so the GPU sees an ordinary buffer. Called from boot (main.c)
// on the main thread before any guest thread exists; a reboot frees it with gmem_buf (vk_exec_reset) and the guest
// window's reset unmaps it, so the next boot gets fresh zeroed memory. Costs: the whole HEAP_MAX is committed once the
// GPU first uses it (not on Turnip: made lazily there, heap_lazy_try), and Linux write tracking can't watch this mapping (the heap is then re-checked like on Beta 4).
// Nothing writes the heap before boot (the start screen doesn't use guest memory): the mapping replaces it unseen.
// The mapping: where the driver has VK_EXT_map_memory_placed (RADV, Mesa 24.1+), it maps the memory at HEAP_BASE
// itself, through its own DRM file as for any vkMapMemory. Else the memory is exported as a dma-buf and that is
// mmapped there - which some systems refuse (issue #92: RX 6800 XT, Mesa 25.0.7, "Permission denied"), and then
// the whole heap was a userptr import again.
// Default on for RADV, Mesa's PanVK (issue #483) and Turnip; LARECOMP_VK_HEAP_DMABUF=0 off, =1 on any Linux driver with dma-buf
// export or placed maps. LARECOMP_VK_NO_GMEM: off.
// LARECOMP_VK_HEAP_PLACED=0: the dma-buf mapping even where placed maps exist (tests).
#ifdef __linux__
static bool gmem_dmabuf;  // the heap is the driver's memory mapped at HEAP_BASE
static bool gmem_placed;  // ... by the driver (vkMapMemory2KHR, placed): unmapped through it at a reboot
static uint32_t gmem_dmabuf_type;  // (its memory type)

// The driver maps `mem` (HEAP_MAX, one allocation) at HEAP_BASE. NULL, or why not; HEAP_BASE is ordinary guest
// memory again after a failure.
static const char *heap_map_placed(VkDeviceMemory mem) {
#ifndef VK_EXT_map_memory_placed
    (void)mem;
    return "built without VK_EXT_map_memory_placed";  // (g_vk.map_placed is never set then)
#else
    PFN_vkMapMemory2KHR map2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkMapMemory2KHR");
    PFN_vkUnmapMemory2KHR unmap2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkUnmapMemory2KHR");
    if (!map2 || !unmap2) return "no vkMapMemory2KHR";
    // First mapped anywhere, to know the driver can map it at all: a placed map replaces what's at HEAP_BASE before
    // the driver's own mmap can fail
    VkMemoryMapInfoKHR mi = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .memory = mem, .offset = 0, .size = VK_WHOLE_SIZE};
    VkMemoryUnmapInfoKHR ui = {.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .memory = mem};
    void *p = NULL;
    if (map2(g_vk.dev, &mi, &p) != VK_SUCCESS || !p) return "the driver can't map it";
    unmap2(g_vk.dev, &ui);
    VkMemoryMapPlacedInfoEXT pl = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = (void *)(uintptr_t)HEAP_BASE};
    mi.flags = VK_MEMORY_MAP_PLACED_BIT_EXT;
    mi.pNext = &pl;
    p = NULL;
    VkResult r = map2(g_vk.dev, &mi, &p);
    if (r == VK_SUCCESS && p == (void *)(uintptr_t)HEAP_BASE) return NULL;
    if (r == VK_SUCCESS) unmap2(g_vk.dev, &ui);
    // (the old mapping may be gone: plain zeroed memory again, registered for write tracking like a reboot's)
    if (!plat_reset_guest(HEAP_BASE, HEAP_BASE + HEAP_MAX)) FATAL("cannot restore the guest heap mapping\n");
    return "the driver's placed mapping failed";
#endif
}

// The driver memory heap at a reboot (vk_exec_reset, GPU idle, guest threads stopped): the driver's mapping is left
// as a reserved range (or unmapped), then HEAP_BASE gets fresh zeroed guest memory at once, so no hole is left in the
// guest window until the window's reset.
static void heap_unmap_placed(void) {
    if (!gmem_placed) return;
    PFN_vkUnmapMemory2KHR unmap2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkUnmapMemory2KHR");
    VkMemoryUnmapInfoKHR ui = {.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .memory = gmem_mem,
                               .flags = 0};
#ifdef VK_EXT_map_memory_placed
    if (g_vk.unmap_reserve) ui.flags = VK_MEMORY_UNMAP_RESERVE_BIT_EXT;
#endif
    if (unmap2) unmap2(g_vk.dev, &ui);
    gmem_placed = false;
}

// The heap as driver memory made lazily (Turnip: g_vk.heap_sparse). One driver allocation of HEAP_MAX is resident
// from the GPU's first use of it (msm allocates a buffer's pages all at once), 3.3 GB, though the game's own use is far
// less - and on the Steam Frame that ended the owner's game in an OOM kill at its start (2026-11-06). Instead gmem_buf
// is a sparse buffer over the heap (one device address, as the whole allocation's: the shaders and chunks above are
// unchanged), and each granule of the heap gets its own allocation, mapped at its place (placed map) and bound to
// the buffer there, when it is first used:
// - by the CPU: HEAP_BASE stays anonymous memory that nothing has touched, registered with a userfaultfd for missing
//   pages (platform/linux.c plat_lazy_range); a thread's first access to a granule waits while it is made;
// - by the GPU: the ranges draws and dispatches bind (gc_touch), what copies store into the heap (gmem_copy), and the
//   storage snapshots' ring. A granule neither has touched holds zeros, which is what the GPU reads where nothing is
//   bound (residencyNonResidentStrict); only a GPU store through a pointer into one would be lost.
// Granules of LARECOMP_VK_HEAP_GRANULE_MB (a power of two; default 2). LARECOMP_VK_HEAP_LAZY=0: one allocation as before.
#define LZ_GRAN_MAX (HEAP_MAX >> 20)  // (granules of 1 MB at least)
static bool gmem_lazy_heap;            // gmem_buf is the sparse buffer, made granule by granule
static VkDeviceMemory lz_mem[LZ_GRAN_MAX];
static uint64_t lz_gran;
static VkFence lz_fence;
static _Atomic uint64_t lz_made_bytes, lz_make_ns, lz_made_n;

static void lz_make(uint64_t addr, uint64_t size) {  // (plat_lazy_range: one at a time)
    uint64_t t0 = SDL_GetTicksNS(), g = (addr - HEAP_BASE) / lz_gran;
    VkMemoryAllocateFlagsInfo af = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = g_vk.bda ? &af : NULL,
                               .allocationSize = size, .memoryTypeIndex = gmem_dmabuf_type};
    VkDeviceMemory mem;
    VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) FATAL("the guest heap: no driver memory for %llu MB at %llx (%d)\n", (unsigned long long)(size >> 20), (unsigned long long)addr, r);
#ifdef VK_EXT_map_memory_placed
    static PFN_vkMapMemory2KHR map2;
    if (!map2) map2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkMapMemory2KHR");
    VkMemoryMapPlacedInfoEXT pl = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = (void *)(uintptr_t)addr};
    VkMemoryMapInfoKHR mi = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .pNext = &pl, .flags = VK_MEMORY_MAP_PLACED_BIT_EXT,
                             .memory = mem, .size = VK_WHOLE_SIZE};
    void *p = NULL;
    r = map2(g_vk.dev, &mi, &p);
    if (r != VK_SUCCESS || p != (void *)(uintptr_t)addr) FATAL("the guest heap: driver memory not mapped at %llx (%d)\n", (unsigned long long)addr, r);
#endif
    VkSparseMemoryBind b = {.resourceOffset = addr - HEAP_BASE, .size = size, .memory = mem};
    VkSparseBufferMemoryBindInfo bb = {.buffer = gmem_buf, .bindCount = 1, .pBinds = &b};
    VkBindSparseInfo bi = {.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .bufferBindCount = 1, .pBufferBinds = &bb};
    vkResetFences(g_vk.dev, 1, &lz_fence);
    extern void vk_queue_lock(void), vk_queue_unlock(void);
    if (g_vk.sparse_queue) r = vkQueueBindSparse(g_vk.sparse_queue, 1, &bi, lz_fence);
    else vk_queue_lock(), r = vkQueueBindSparse(g_vk.queue, 1, &bi, lz_fence), vk_queue_unlock();
    if (r == VK_SUCCESS) r = vkWaitForFences(g_vk.dev, 1, &lz_fence, VK_TRUE, 10000000000ull);
    if (r != VK_SUCCESS) FATAL("the guest heap: binding %llx for the GPU failed (%d)\n", (unsigned long long)addr, r);
    lz_mem[g] = mem;
    lz_made_bytes += size;
    lz_made_n++;
    lz_make_ns += SDL_GetTicksNS() - t0;
}

static void heap_lazy_touch(uint64_t addr, uint64_t size) {
    if (!gmem_lazy_heap) return;
    // (a binding's size can be "the rest of the heap": at most 64 MB from its start are made, the rest stays as it is)
    if (size > (64ull << 20)) {
        static int nlog;
        if (nlog++ < 8) LOG("[vk] lazy heap: a %llu MB GPU range at %llx: its first 64 MB made\n", (unsigned long long)(size >> 20), (unsigned long long)addr);
        size = 64ull << 20;
    }
    plat_lazy_touch(addr, size);
    // (logged here, on the render thread: lz_make may run on the fault thread while the faulting one holds the log's lock)
    static uint64_t logged;
    if (lz_made_bytes >> 28 != logged) {
        logged = lz_made_bytes >> 28;
        LOG("[vk] lazy heap: %llu MB made in %llu granules (%.1f ms)\n", (unsigned long long)(lz_made_bytes >> 20),
            (unsigned long long)lz_made_n, lz_make_ns / 1e6);
    }
}
void vk_heap_lazy_log(void) {  // (device.c vk_log_memory)
    if (gmem_lazy_heap)
        LOG("[vk] memory: the lazy heap holds %llu MB in %llu granules\n", (unsigned long long)(lz_made_bytes >> 20), (unsigned long long)lz_made_n);
}
static void heap_lazy_stats(char *out, size_t n) {
    if (gmem_lazy_heap)
        snprintf(out, n, ", lazy heap %llu MB in %llu granules (%.1f ms making them)", (unsigned long long)(lz_made_bytes >> 20),
                 (unsigned long long)lz_made_n, lz_make_ns / 1e6);
}

// The heap as granules made on first use (guest_heap_dmabuf_try, memory type `type`; buffer usage `usage`). False:
// not here (then one allocation as before).
static bool heap_lazy_try(int type, VkBufferUsageFlags usage) {
    const char *e = getenv("LARECOMP_VK_HEAP_LAZY"), *ge = getenv("LARECOMP_VK_HEAP_GRANULE_MB");
    if (!g_vk.heap_sparse || (e && !atoi(e)) || !g_vk.map_placed) return false;
    uint64_t gran = (ge && atoi(ge) > 0 ? (uint64_t)atoi(ge) : 2) << 20;
    if (gran & (gran - 1) || HEAP_MAX % gran || gran > HEAP_MAX) { LOG("[vk] lazy heap: granule %s MB is no power of two dividing the heap\n", ge); return false; }
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = HEAP_MAX, .usage = usage,
                              .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT};
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bci, NULL, &buf) != VK_SUCCESS) { LOG("[vk] lazy heap: no sparse buffer\n"); return false; }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, buf, &req);
    const char *why = !(req.memoryTypeBits & (1u << type)) ? "memory type not allowed" : gran % req.alignment ? "granule below the binding alignment" :
                      req.size != HEAP_MAX ? "buffer size" : NULL;
    if (!why && !lz_fence) {
        VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(g_vk.dev, &fci, NULL, &lz_fence) != VK_SUCCESS) why = "no fence";
    }
    if (!why) {
        plat_write_tracking_off("the guest heap is driver memory");  // (a range has one userfaultfd: the lazy range's)
        gmem_buf = buf;  // (lz_make binds to it, from the first touch on)
        lz_gran = gran;
        gmem_dmabuf_type = (uint32_t)type;
        if (!plat_lazy_range(HEAP_BASE, HEAP_BASE + HEAP_MAX, gran, lz_make)) why = "no userfaultfd";
    }
    if (why) {
        LOG("[vk] lazy heap: not possible here (%s): one allocation\n", why);
        gmem_buf = VK_NULL_HANDLE;
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        return false;
    }
    heap_note_type((uint32_t)type);
    gmem_mem = VK_NULL_HANDLE;
    gmem_size = HEAP_MAX;
    gmem_dmabuf = true;
    gmem_lazy_heap = true;
    lz_made_bytes = lz_make_ns = lz_made_n = 0;
    LOG("[vk] guest heap as driver memory, made lazily (memory type %d, %llu MB granules, sparse buffer%s): %llu MB at %llx\n",
        type, (unsigned long long)(gran >> 20), g_vk.sparse_queue ? ", binds on a sparse queue" : "",
        (unsigned long long)(HEAP_MAX >> 20), (unsigned long long)HEAP_BASE);
    return true;
}

// At a reboot (vk_exec_reset, GPU idle, guest threads stopped): the range is ordinary memory again, each granule's
// mapping left reserved and its memory freed; the caller then resets the range to fresh zeroed memory.
static void heap_lazy_free(void) {
    plat_lazy_off();
#ifdef VK_EXT_map_memory_placed
    PFN_vkUnmapMemory2KHR unmap2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkUnmapMemory2KHR");
#endif
    for (uint64_t g = 0; g < HEAP_MAX / lz_gran; g++) {
        if (!lz_mem[g]) continue;
#ifdef VK_EXT_map_memory_placed
        VkMemoryUnmapInfoKHR ui = {.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .memory = lz_mem[g],
                                   .flags = g_vk.unmap_reserve ? VK_MEMORY_UNMAP_RESERVE_BIT_EXT : 0};
        if (unmap2) unmap2(g_vk.dev, &ui);
#endif
        vkFreeMemory(g_vk.dev, lz_mem[g], NULL);
        lz_mem[g] = VK_NULL_HANDLE;
    }
    LOG("[vk] lazy heap: %llu granules (%llu MB) freed at the reboot\n", (unsigned long long)lz_made_n, (unsigned long long)(lz_made_bytes >> 20));
    gmem_lazy_heap = false;
}

// Whether the heap is to be the driver's memory (gmir_on asks this before the heap is set up: no copies then)
static bool heap_dmabuf_wanted(void) {
    if (!g_vk.dev || !(g_vk.dmabuf || g_vk.map_placed) || getenv("LARECOMP_VK_NO_GMEM")) return false;
    const char *e = getenv("LARECOMP_VK_HEAP_DMABUF");
    return e ? atoi(e) != 0 : g_vk.heap_dmabuf_default;
}
static bool guest_heap_dmabuf_try(void) {
    if (gmem_buf || !heap_dmabuf_wanted()) return false;
    const uint64_t size = HEAP_MAX;
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT;  // (cached: the game's CPU work runs in it)
    int type = -1, largest_type = -1;
    uint64_t largest = 0;  // (the largest heap with a cached host-visible type, for the log when none is big enough)
    for (uint32_t i = 0; i < mp.memoryTypeCount && type < 0; i++) {
        if ((mp.memoryTypes[i].propertyFlags & want) != want) continue;
        uint64_t hs = mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size;
        if (hs >= size) type = (int)i;
        else if (hs > largest) largest = hs, largest_type = (int)i;
    }
    // A heap's size is how the driver splits what the kernel lets the GPU map (RADV on an APU: part of GTT is reported
    // as device-local), not a limit of one allocation: the largest cached heap is tried anyway (a ROG Ally: 3305 MB for
    // 3328; a Steam Deck: 3072), and a refused allocation falls back below as before.
    if (type < 0 && largest_type >= 0) {
        LOG("[vk] heap as driver memory: the cached system memory heap (%llu MB) is smaller than the guest heap (%llu MB); "
            "trying it anyway\n", (unsigned long long)(largest >> 20), (unsigned long long)(size >> 20));
        type = largest_type;
    }
    // No cached coherent type (Mesa's PanVK on Mali: type 2 is HOST_VISIBLE | HOST_CACHED, not coherent): a cached one
    // that isn't. heap_note_type then turns on the CPU cache maintenance (DC CVAC / CIVAC around the GPU's use, as for
    // Arm's driver's host-pointer import). Cached matters: the game's CPU work runs in this memory, and its exclusive
    // loads / stores (locks, atomics) fault on uncached memory (#483, the uncached heap: SIGBUS on the first ldaxr).
    if (type < 0 && !largest) {
        const VkMemoryPropertyFlags want_nc = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        for (uint32_t i = 0; i < mp.memoryTypeCount && type < 0; i++) {
            if ((mp.memoryTypes[i].propertyFlags & want_nc) != want_nc) continue;
            uint64_t hs = mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size;
            if (hs >= size) type = (int)i;
        }
        if (type >= 0) LOG("[vk] heap as driver memory: memory type %d, cached but not coherent (CPU cache maintenance)\n", type);
    }
    if (type < 0) {
        if (largest)  // (Steam Deck: a 3072 MB system heap)
            LOG("[vk] heap as driver memory: the driver's cached system memory heap (%llu MB) is smaller than the guest heap "
                "(%llu MB)\n", (unsigned long long)(largest >> 20), (unsigned long long)(size >> 20));
        else LOG("[vk] heap as driver memory: no cached host-visible memory type\n");
        return false;
    }
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    const char *pe = getenv("LARECOMP_VK_HEAP_PLACED");
    bool placed = g_vk.map_placed && (!pe || atoi(pe));
    if (!placed && !g_vk.dmabuf) { LOG("[vk] heap as driver memory: no way to map it here\n"); return false; }
    bi.pNext = placed ? NULL : &eb;  // (an exportable buffer only for the dma-buf mapping)
    if (g_vk.bda) bi.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;  // (Turnip: chunks of it by address, gc_import)
    if (placed && heap_lazy_try(type, bi.usage)) return true;
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { LOG("[vk] heap as driver memory: buffer failed\n"); return false; }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, buf, &req);
    if (!(req.memoryTypeBits & (1u << type))) {
        LOG("[vk] heap as driver memory: memory type %d not allowed for the buffer\n", type);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        return false;
    }
    if (req.size != size) {  // (the mapping must cover exactly the heap: guest memory follows it)
        LOG("[vk] heap as driver memory: the allocation would be %llu bytes, not %llu\n", (unsigned long long)req.size,
            (unsigned long long)size);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        return false;
    }
    VkMemoryAllocateFlagsInfo af = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = g_vk.bda ? &af : NULL, .buffer = buf};
    VkExportMemoryAllocateInfo ex = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &ded,
                                     .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = placed ? (void *)&ded : (void *)&ex,
                               .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type};
    VkDeviceMemory mem;
    VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) { LOG("[vk] heap as driver memory: allocation failed (%d)\n", r); vkDestroyBuffer(g_vk.dev, buf, NULL); return false; }
    heap_note_type((uint32_t)type);
    gmem_dmabuf_type = (uint32_t)type;
    const char *why = NULL;
    if (placed) {
        why = vkBindBufferMemory(g_vk.dev, buf, mem, 0) != VK_SUCCESS ? "binding failed" : heap_map_placed(mem);
        if (why) {
            LOG("[vk] heap as driver memory: placed mapping at %llx failed (%s): the heap is shared as before\n",
                (unsigned long long)HEAP_BASE, why);
            vkDestroyBuffer(g_vk.dev, buf, NULL);
            vkFreeMemory(g_vk.dev, mem, NULL);
            return false;
        }
        gmem_placed = true;
        goto mapped;
    }
    PFN_vkGetMemoryFdKHR get_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryFdKHR");
    VkMemoryGetFdInfoKHR fi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = mem,
                               .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    int fd = -1;
    if (!get_fd || get_fd(g_vk.dev, &fi, &fd) != VK_SUCCESS || fd < 0) why = "no dma-buf for it";
    // First mapped anywhere, to know the driver lets it be mapped at all: MAP_FIXED unmaps what's at HEAP_BASE before
    // the driver is asked, so a refusal there would leave the heap unmapped (review of 2c27f3d)
    if (!why) {
        void *probe = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (probe == MAP_FAILED) why = strerror(errno);
        else munmap(probe, size);
        if (probe == MAP_FAILED) LOG("[vk] heap as driver memory: the dma-buf can't be mapped (%s)\n", why);
    }
    if (!why && mmap((void *)(uintptr_t)HEAP_BASE, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) !=
                    (void *)(uintptr_t)HEAP_BASE) {
        why = strerror(errno);
        // (the old mapping is gone: plain zeroed memory again, registered for write tracking like a reboot's)
        if (!plat_reset_guest(HEAP_BASE, HEAP_BASE + size)) FATAL("cannot restore the guest heap mapping\n");
    }
    if (fd >= 0) close(fd);  // (the mapping keeps the dma-buf)
    VkResult br = why ? VK_SUCCESS : vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    if (!why && br != VK_SUCCESS) {
        why = "binding failed";
        if (!plat_reset_guest(HEAP_BASE, HEAP_BASE + size)) FATAL("cannot restore the guest heap mapping\n");
    }
    if (why) {
        LOG("[vk] heap as driver memory: mapping at %llx failed (%s): the heap is shared as before\n",
            (unsigned long long)HEAP_BASE, why);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        vkFreeMemory(g_vk.dev, mem, NULL);
        return false;
    }
mapped:;
    // the game expects a zeroed heap; the kernel hands out zeroed pages, but 8 spread pages are checked to be sure
    static const uint8_t zero_page[4096];
    for (int i = 0; i < 8; i++)
        if (memcmp((const void *)(uintptr_t)(HEAP_BASE + size / 8 * i), zero_page, sizeof zero_page)) {
            LOG("[vk] heap as driver memory: not zeroed, clearing it\n");
            memset((void *)(uintptr_t)HEAP_BASE, 0, size);
            break;
        }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    gmem_dmabuf = true;
    LOG("[vk] guest heap as driver memory (%s, memory type %d): %llu MB at %llx - all of it is held in system memory "
        "once the GPU first uses it\n", gmem_placed ? "placed map" : "dma-buf", type, (unsigned long long)(size >> 20), (unsigned long long)HEAP_BASE);
    return true;
}
#else
static const bool gmem_lazy_heap = false;
static void heap_lazy_touch(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
static void heap_lazy_stats(char *out, size_t n) { (void)out, (void)n; }
void vk_heap_lazy_log(void) {}
#endif

// The guest heap's GPU memory on Linux: the driver's own (above) where it can be, else host-pointer imports - the
// whole heap (gmem_import) or 16 MB chunks as draws first bind them (gc_lazy: RADV without the dma-buf heap, Steam
// Deck; GPUs whose storage buffers can't span the heap). On Mesa's drivers every such import is a userptr buffer, and
// page write tracking (platform/linux.c: userfaultfd write protection, PAGEMAP_SCAN) changes the protection of pages
// inside them: each tracking query over vertex or texture memory is an MMU-notifier invalidation of the imports it
// overlaps, so the kernel driver waits for the GPU to finish with them and checks their pages again at the next
// submission (amdgpu; the CPU and GPU stop overlapping - Steam Deck, issue #181: 30 fps on Beta 4, 20 with tracking
// over the whole-heap import). Chunks only make the re-check smaller, not the wait. So with any userptr import,
// tracking is off, as on Beta 4 (the vertex cache and the texture checks go without it). NVIDIA's own driver pins
// the pages instead and keeps it. Decided here, at boot, before any query protected a page. LARECOMP_WRITE_TRACKING=1:
// on anyway.
static bool gmem_userptr;  // the heap is imported by host pointer: userptr (vertex cache default, vcache_lookup)
static bool heap_is_userptr(void) { return gmem_userptr; }  // (the storage write watch: off over a userptr import)
static const char *heap_tracking_reason(void) {  // (overlap_on: why there is no page write tracking here)
    if (gmem_userptr) return "the guest heap is a userptr import, which the OS can't track";
#ifdef __linux__
    if (gmem_dmabuf) return "the guest heap is driver memory (dma-buf), which the OS can't track";
    return "no userfaultfd write tracking or PAGEMAP_SCAN (Linux 6.7+)";
#else
    return "the guest window has no write watch";
#endif
}
// The whole heap as one userptr import (not chunks) on AMD: each submission has amdgpu check all of its pages
static bool heap_whole_userptr(void) { return gmem_userptr && !gc_lazy && g_vk.props.vendorID == 0x1002; }

#ifdef __linux__
// The heap as the driver's memory (LARECOMP_VK_HEAP_DMABUF), tried once per boot. gmir_on tries it when it decides
// (the copies are skipped only if the heap really is driver memory); a first failure keeps the copies and isn't
// retried. A later boot (title screen) must make it again: shaders were set up without copies by then.
static bool heap_dmabuf_failed, gmir_driver_heap;
static bool guest_heap_dmabuf(void) {
    if (gmem_buf || heap_dmabuf_failed || !heap_dmabuf_wanted()) return false;
    if (guest_heap_dmabuf_try()) return true;
    if (gmir_driver_heap) FATAL("the guest heap was the driver's memory and can't be made so again (see the log above)\n");
    heap_dmabuf_failed = true;
    return false;
}
#endif

void backend_guest_heap_prepare(void) {
    gmem_userptr = false;
#ifdef __linux__
    guest_heap_dmabuf();
#endif
    if (!g_vk.dev) return;
    gmem_chunk_shift();  // (the chunk / lazy decision, before the first draw binds anything)
#ifdef __linux__
    // driver memory: write tracking can't watch that mapping (its queries over the heap would fail; PAGEMAP_SCAN
    // refuses a range without userfaultfd write protection), so it's off there too
    if (gmem_dmabuf) {
        plat_write_tracking_off("the guest heap is driver memory");
        // Soft tracking protects single pages: mprotect splits the mapping, and a split drops a huge page entry of a
        // driver mapping, which then faults in again through the driver's handler - which on Linux 5.12+ GEM shmem
        // drivers (drm_gem_shmem_fault: Panthor / PanVK) maps it from the wrong place in the buffer, counting the page
        // from the split part's start: the game's data moved. So the heap never goes through that path: no huge pages,
        // and every page mapped now, while nothing has touched it yet; mprotect then only changes the entries'
        // permissions (and nothing here drops heap page entries later). About 2.5 s and 6.5 MB of page tables for
        // 3.3 GB. LARECOMP_VK_HEAP_PREFAULT=0: not done.
        const char *st = getenv("LARECOMP_SOFT_WRITE_TRACKING"), *pf = getenv("LARECOMP_VK_HEAP_PREFAULT");
        // Turnip (Steam Frame, Adreno 750, Linux 7.2): the msm driver's fault handler counts the page from the VMA's
        // start too (vmf->address - vma->vm_start), and the prefault below doesn't hold there: under memory pressure
        // its shrinker evicts an idle buffer and zaps the CPU's page entries, which then fault in again from the wrong
        // place in every part after a split (tools: a 3.3 GB placed map, one page protected, read back 25 s later -
        // every page above it held the buffer's first pages; in the game the heap allocator's header at the first save
        // load, the same crash every run). Without page protection the mapping stays one VMA and a refault is right.
        // So no soft tracking there: the overlap runs with the hash probe (overlap_on). LARECOMP_SOFT_WRITE_TRACKING=1:
        // on anyway (tests).
        if (g_vk.heap_no_split && !(st && atoi(st))) {
            gmem_mprotect_broken = true;
            LOG("[vk] heap as driver memory: no soft write tracking on this driver (a page fault after a split maps the "
                "wrong page); the overlap uses the hash probe\n");
            return;
        }
        if (!(st && !atoi(st)) && !(pf && !atoi(pf))) {
            uint64_t t0 = SDL_GetTicksNS();
            int r = madvise((void *)(uintptr_t)HEAP_BASE, HEAP_MAX, MADV_NOHUGEPAGE);
            // Mapped without leaving the data in the CPU's caches: a line read now would stay stale once the GPU writes
            // there (the memory is not coherent, and only the ranges known to be the GPU's are invalidated later).
            // MADV_POPULATE_READ maps without reading; where the driver mapping refuses it (VM_PFNMAP), each page is
            // touched and its line cleaned and invalidated at once.
#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#endif
            bool populated = !r && madvise((void *)(uintptr_t)HEAP_BASE, HEAP_MAX, MADV_POPULATE_READ) == 0;
            if (!r && !populated) {
                volatile const uint8_t *h = (volatile const uint8_t *)(uintptr_t)HEAP_BASE;
                for (uint64_t o = 0; o < HEAP_MAX; o += 4096) { (void)h[o]; plat_cache_op(HEAP_BASE + o, 64, true); }
            }
            LOG("[vk] heap as driver memory: every page mapped for soft tracking (%s), no huge pages%s (%llu ms)\n",
                populated ? "MADV_POPULATE_READ" : "touched, its cache line cleaned and invalidated",
                r ? " - madvise failed: soft tracking off" : "", (unsigned long long)((SDL_GetTicksNS() - t0) / 1000000));
            if (r) { gmem_mprotect_broken = true; return; }
        }
        plat_soft_write_tracking(HEAP_BASE, HEAP_BASE + HEAP_MAX);  // (no userptr: a protection change is the CPU's alone)
        return;
    }
    if (!g_vk.host_import || getenv("LARECOMP_VK_NO_GMEM") || g_vk.props.vendorID == 0x10DE) return;
    gmem_userptr = true;
    plat_write_tracking_off(gc_lazy ? "the guest heap is imported in userptr chunks" : "the guest heap is a userptr import");
    // ARM's Mali driver (kbase) pins an imported host allocation's pages and maps them in the GPU's own MMU: no MMU
    // notifier, nothing checks the CPU's page table again at a submission, so changing the CPU's protection of the
    // pages costs the GPU nothing (unlike amdgpu's userptr above). There the soft tracking (mprotect + SIGSEGV, as over
    // the dma-buf heap) gives the storage write watch, and with it the GPU overlap, also on kernels without
    // userfaultfd / PAGEMAP_SCAN (Rockchip's 6.1). Private anonymous pages keep their physical page across the
    // protect / fault / unprotect cycle (an exclusive anonymous page is reused, not copied), so the GPU keeps reading
    // what the CPU wrote. LARECOMP_SOFT_WRITE_TRACKING=1: the same over any userptr import (tests), =0: off.
    const char *st = getenv("LARECOMP_SOFT_WRITE_TRACKING");
    if (st ? atoi(st) != 0 : g_vk.props.vendorID == 0x13B5) plat_soft_write_tracking(HEAP_BASE, HEAP_BASE + HEAP_MAX);
#endif
}

static uint64_t gmem_tried;  // heap size the import was last attempted for (gmem_info imports / re-imports)

static VkDescriptorBufferInfo gmem_info(void) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_GMEM") != NULL || !g_vk.host_import || gc_lazy;  // (lazy: chunks instead)
    uint64_t want = gmem_heap_size();
    if (!off && want > gmem_size && !gmem_import(want)) {
        LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
        off = 1;
    }
    if (gmem_buf) return (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size};
    static uint32_t zero[1024];
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}

// ---- the guest heap for shaders in chunks (shader.h maxwell_gmem_chunk_shift)
// Chunks for two reasons:
// - a GPU whose storage buffers can't span HEAP_MAX (maxStorageBufferRange: 1 GB on Intel): binding one range past
//   that limit is out of spec, and the UHD 630's driver then read garbage beyond 1 GB: dark lighting, black objects
//   (issue #8). Lazy chunks as below (device.c lazy_heap_predicted); where they aren't possible (or with
//   LARECOMP_VK_GMEM_LAZY=0), windows of the one imported heap, one binding each;
// - lazy import (gmem_lazy): on Linux/AMD the import is a userptr buffer and amdgpu checks every page of such a buffer
//   again on each submission - 3.2 GB of heap, ~45 ms of driver time a frame (issues #40, #51). The dma-buf heap
//   (guest_heap_dmabuf) avoids that, but needs a cached host-visible memory type that can hold HEAP_MAX, and APUs
//   have none (Steam Deck: a 3072 MB system heap; Ryzen 3200G: 3172 MB, so the 3220 MB import is also over its GTT
//   budget: issues #40, #92). The GPU itself reads only a little of the heap in place: 73 MB over a four-area tour
//   (vertex and index data 67 MB, storage buffers 9 MB), 15-28 MB a frame, scattered over the whole 3.25 GB (measured
//   on the Metal backend, which binds the same ranges). So each 16 MB chunk is imported on its own when a draw or
//   dispatch first binds a range in it (23 chunks, 368 MB, over that tour), and only the imported chunks exist for the
//   driver to check: a fraction of the pages, under the GTT budget, and still the game's own memory (nothing to copy
//   back). Vertex and index data bind their chunk directly; shaders (LDG/STG) take the chunk's device address and
//   size from a table (GChunks, rewritten when a chunk is imported) and go through a buffer reference after a bounds
//   check: a chunk not imported has size 0, the access reads 0 / drops the store, and the shader counts it in GMiss
//   with the lowest word index hit: such a chunk (a pointer the game keeps in a uniform buffer, which no bind told us
//   about) is imported for the next frame, and the count is in the stats (after a chunk's first use it should stay 0).
//   Buffer device addresses are enabled only where this mode will be used (device.c lazy_heap_predicted): on RADV
//   they put every allocation on the driver's global BO list.
//   Default on RADV when the dma-buf heap doesn't apply, wherever one storage buffer can't span the heap and where the
//   system memory heap (or its budget) can't hold one import of it (8 GB laptops: issue #205), and where one import
//   was tried at the start and ran out of memory (whole_import_probe_oom; LARECOMP_VK_SIM_HEAP_OOM=1 simulates it);
//   LARECOMP_VK_GMEM_LAZY=1 anywhere (tests), =0 off.
// LARECOMP_VK_GMEM_CHUNK_MB=<n> forces chunks of n MB (a power of two, 1 GB at most), =0 one buffer.
#define GC_MAX GMEM_CHUNKS_MAX
static struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint64_t size, addr;  // (addr: the chunk's device address, lazy mode)
    uint64_t boff;        // the chunk's offset in buf: 0 for an import, its heap offset in the driver memory heap (gmem_buf)
} gc[GC_MAX];
static int gc_n;             // chunks over HEAP_MAX
static uint32_t gc_shift;    // 0: one buffer
static bool gc_lazy;         // imports per chunk (else windows of gmem_buf)
static VkBuffer gc_dummy, gc_miss_buf;
static VmaAllocation gc_dummy_mem, gc_miss_mem;
static uint32_t *gc_miss;    // GMiss, host-visible: per chunk, accesses that found no chunk, then the lowest word index
static VkDescriptorSetLayout gc_layout;
static VkDescriptorSet gc_set;
static uint64_t gc_set_seq;
static uint32_t gc_gen, gc_set_gen;  // (gen: bumped when a chunk is imported; the set is rebuilt per submission and gen)
static int gc_scanned;                // chunks imported for a pointer found in a uniform buffer
static uint8_t gc_remembered[GC_MAX]; // chunks shaders reached without a bind (a miss, a pointer): imported again after a reboot
                                      // and, through cache/gmem_chunks.txt, at the next start (a machine misses a chunk once)
static bool gc_file_loaded;
static uint64_t gc_remembered_heap;   // the heap size the remembered chunks were imported at this boot (0: not yet)

// cache/gmem_chunks.txt: one heap byte offset (hex) per line of a chunk shaders reached without a bind. Offsets, not
// chunk numbers: the chunk size depends on the GPU. Loaded once, into gc_remembered; written whenever one is added.
static void gc_remembered_load(void) {
    if (gc_file_loaded) return;
    gc_file_loaded = true;
    FILE *f = fopen("cache/gmem_chunks.txt", "r");
    if (!f) return;
    char line[64];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long off = strtoull(line, NULL, 16);
        int k = (int)(off >> gc_shift);
        if (k >= 0 && k < gc_n && !gc_remembered[k]) { gc_remembered[k] = 1; n++; }
    }
    fclose(f);
    if (n) LOG("[vk] guest heap: %d chunks shaders reached without a bind last time (cache/gmem_chunks.txt): imported at the start\n", n);
}
static void gc_remembered_save(void) {
    mkdir("cache", 0755);
    FILE *f = fopen("cache/gmem_chunks.txt.tmp", "w");
    if (!f) return;
    for (int k = 0; k < gc_n; k++)
        if (gc_remembered[k]) fprintf(f, "%llx\n", (unsigned long long)((uint64_t)k << gc_shift));
    bool ok = !ferror(f);
    ok &= fclose(f) == 0;
    // (replaced in one step: removing the old list first lost it whenever the rename then failed)
    if (!ok || !plat_replace_file("cache/gmem_chunks.txt.tmp", "cache/gmem_chunks.txt")) remove("cache/gmem_chunks.txt.tmp");
}
static void gc_remember(int k) {
    if (gc_remembered[k]) return;
    gc_remembered[k] = 1;
    gc_remembered_save();
}
static int gc_imported;
static uint64_t gc_imported_bytes, stat_gc_misses;

// The heap as driver memory where one storage buffer can't span it (Turnip: 128 MB): the lazy chunks' path over
// ranges of the one buffer instead of windows - each access takes its chunk's device address from the table - where
// a window is picked with one branch per window in every access (26 here, against 1-4 on the GPUs windows were made
// for: VR at 120 Hz, Mabe held at 30 with the GPU at 20.1 ms a frame; chunks: 60 fps, 16.0 ms). Every chunk is there
// from the start, so shaders count no misses and the draw's chunks aren't push constants (maxwell_gmem_whole: those
// would overlap the constant buffer words Turnip gets as push constants).
static bool gmem_driver_chunks(void) {
#ifdef __linux__
    return gc_lazy && gmem_dmabuf;
#else
    return false;
#endif
}
static bool gmem_lazy(void) {
    static int lazy = -1;
    if (lazy >= 0) return lazy;
    lazy = g_vk.lazy_heap;
    if (!lazy && g_vk.heap_probe && !getenv("LARECOMP_VK_NO_GMEM")) lazy = whole_import_probe_oom();
    bool driver_heap = false;
#ifdef __linux__
    driver_heap = gmem_dmabuf && g_vk.bda;  // (gmem_chunk_decide runs after the heap is made: gmir_on)
#endif
    if (lazy && (!(g_vk.host_import || driver_heap) || !g_vk.bda || !g_vk.ssbo_chunks)) {
        LOG("[vk] lazy heap import: not possible here (%s)\n", !(g_vk.host_import || driver_heap) ? "no host memory import" : !g_vk.bda ? "no buffer device addresses" : "no stores from fragment / vertex shaders");
        lazy = 0;
    }
    return lazy;
}

// Decided once (pthread_once): the render thread's draws, the translation and pipeline workers and the boot
// (backend_guest_heap_prepare) all ask, and a second caller must not see a half-made decision (shift is 0 until the
// fit loop below ends - a shader translated then would use one buffer while draws bind chunks).
static int gc_shift_decided = -1;
static void gmem_chunk_decide(void);
static pthread_once_t gc_decide_once = PTHREAD_ONCE_INIT;
static uint32_t gmem_chunk_shift(void) {
    pthread_once(&gc_decide_once, gmem_chunk_decide);
    return (uint32_t)gc_shift_decided;
}
static void gmem_chunk_decide(void) {
    if (gmir_on()) {  // (copies: no heap binding at all, every stage goes through the table)
        gc_lazy = false, gc_shift = 0, gc_n = 0;
        maxwell_gmem_lazy = maxwell_gmem_fs_miss = maxwell_gmem_whole = false;
        maxwell_gmem_mirror = true;
        gc_shift_decided = 0;
        return;
    }
    int shift;
    const char *e = getenv("LARECOMP_VK_GMEM_CHUNK_MB");
    uint64_t lim = g_vk.props.limits.maxStorageBufferRange;
    gc_lazy = gmem_lazy();
    shift = 0;
    if (e) { uint64_t b = strtoull(e, NULL, 10) << 20; if (b) shift = 63 - __builtin_clzll(b); }
    else if (gc_lazy && gmem_driver_chunks() && lim && lim < (1ull << 30)) shift = 63 - __builtin_clzll(lim);  // (as large as a storage buffer)
    else if (gc_lazy) shift = 24;
    else if (HEAP_MAX > lim && lim) shift = 63 - __builtin_clzll(lim);
    if (shift > 30) shift = 30;  // (1 GB at most: NVIDIA computes a block's length in signed 32 bits, a 2 GB range reads as negative)
    // The table holds GC_MAX chunks at most, and a stage's storage buffers (the windows, gfast, binding 17) its limit
    // (Intel: 200): a chunk size that doesn't fit grows until it does (4 MB asked for -> 16 MB). One buffer only where
    // one buffer is within maxStorageBufferRange.
    int asked = shift, n = 0;
    uint32_t per_stage = g_vk.props.limits.maxPerStageDescriptorStorageBuffers, per_set = g_vk.props.limits.maxDescriptorSetStorageBuffers;
    if (shift && gc_lazy && !g_vk.ssbo_chunks) {
        LOG("[vk] guest heap chunks: not possible here (no stores from fragment / vertex shaders): one buffer\n");
        shift = 0;
    }
    while (shift) {
        n = (int)((HEAP_MAX + (1ull << shift) - 1) >> shift);
        bool fits = n <= GC_MAX && (gc_lazy || ((uint32_t)n + 8 <= per_stage && (uint32_t)n + 1 <= per_set));
        if (fits) break;
        if ((1ull << shift) >= HEAP_MAX) { shift = 0; break; }  // (not even one chunk fits: one buffer)
        shift++;
    }
    if (shift != asked && asked)
        LOG("[vk] guest heap chunks of %llu MB don't fit here (%d chunks at most, %u storage buffers a stage, %u a set): %s\n",
            (unsigned long long)(1ull << asked) >> 20, GC_MAX, per_stage, per_set, shift ? "larger chunks" : "one buffer");
    if (!shift && HEAP_MAX > lim && lim) LOG("[vk] warning: one storage buffer over the heap exceeds this GPU's %llu MB range\n", (unsigned long long)lim >> 20);
    if (!shift) gc_lazy = false;
    gc_shift = (uint32_t)shift;
    gc_n = shift ? n : 0;
    maxwell_gmem_lazy = gc_lazy;
    maxwell_gmem_whole = gmem_driver_chunks();
    maxwell_gmem_fs_miss = gc_lazy && getenv("LARECOMP_VK_GMEM_FS_MISS") && atoi(getenv("LARECOMP_VK_GMEM_FS_MISS")) != 0;
    if (maxwell_gmem_fs_miss) LOG("[vk] lazy chunks: every fragment shader counts misses, no early tests (LARECOMP_VK_GMEM_FS_MISS)\n");
    if (shift) LOG("[vk] guest heap bound to shaders in %llu MB %s (storage buffers up to %llu MB here)\n",
                   (unsigned long long)(1ull << shift) >> 20, maxwell_gmem_whole ? "chunks of the driver memory, by device address" :
                   gc_lazy ? "chunks, imported as the game binds them" : "windows", (unsigned long long)lim >> 20);
    gc_shift_decided = shift;
}

// The heap mapped so far, as the imports see it (SetHeapSize; pages beyond it don't exist yet).
static uint64_t gmem_heap_size(void) {
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    uint64_t ring = snap_ring_end();  // (overlap: the storage copies' ring right after the heap is the GPU's too)
    if (ring > want) want = ring;
    return want > HEAP_MAX ? HEAP_MAX : want;
}

static bool host_import(uint64_t off, uint64_t size, VkBuffer *buf, VkDeviceMemory *mem, bool bda);

// Lazy mode: chunk k imported (again, if the heap grew into it since). False: not mapped yet / the import failed.
static bool gc_import(int k) {
    uint64_t off = (uint64_t)k << gc_shift, heap = gmem_heap_size();
#ifdef __linux__
    // The heap as driver memory (Turnip: storage buffers of 128 MB at most): a chunk is a range of the one buffer,
    // its device address and offset - nothing imported, the whole chunk there whatever the heap's size
    if (gmem_dmabuf && gmem_buf) {
        if (k < 0 || k >= gc_n) return false;
        if (gc[k].buf) return true;
        static uint64_t base;
        static VkBuffer base_of;
        if (base_of != gmem_buf) {
            VkBufferDeviceAddressInfo ai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = gmem_buf};
            base = vkGetBufferDeviceAddress(g_vk.dev, &ai);
            base_of = gmem_buf;
        }
        gc[k].buf = gmem_buf; gc[k].mem = VK_NULL_HANDLE; gc[k].boff = off;
        gc[k].size = gmem_size - off < (1ull << gc_shift) ? gmem_size - off : 1ull << gc_shift;
        gc[k].addr = base + off;
        gc_imported++;
        gc_imported_bytes += gc[k].size;
        gc_gen++;
        return true;
    }
#endif
    if (k < 0 || k >= gc_n || off >= heap) return false;
    uint64_t size = heap - off < (1ull << gc_shift) ? heap - off : 1ull << gc_shift;
    if (gc[k].buf && gc[k].size >= size) return true;
    VkBuffer buf;
    VkDeviceMemory mem;
    if (!host_import(off, size, &buf, &mem, true)) {
        static int warned;
        if (warned++ < 8) LOG("[vk] guest heap chunk %d (%llu MB at +%llu MB): import failed\n", k, (unsigned long long)size >> 20, (unsigned long long)off >> 20);
        return false;
    }
    if (gc[k].buf) {  // (the heap grew into the chunk: the pending submission may still use the old import)
        vk_defer_buffer(gc[k].buf, gc[k].mem);
        gc_imported_bytes -= gc[k].size;
    } else {
        gc_imported++;
    }
    VkBufferDeviceAddressInfo ai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf};
    gc[k].buf = buf; gc[k].mem = mem; gc[k].size = size; gc[k].boff = 0;
    gc[k].addr = vkGetBufferDeviceAddress(g_vk.dev, &ai);
    gc_imported_bytes += size;
    gc_gen++;
    return true;
}

// (snap_on, lazy chunks) The chunk holding the end of the game's heap may have been imported before the ring was
// decided, short of it: imported again over the ring (gc_import replaces it; the old import goes once its submissions
// are done). snap_state is set before this runs, so gmem_heap_size's answer includes the ring here.
static void snap_ring_import_tail(void) {
    if (!gc_lazy || !gc_shift) return;
    for (int k = (int)(snap_base >> gc_shift); k <= (int)((snap_base + SNAP_RING - 1) >> gc_shift) && k < gc_n; k++)
        if (gc[k].buf && gc[k].size < gmem_heap_size() - ((uint64_t)k << gc_shift)) gc_import(k);
}

// Pointers the game keeps in its uniform buffers (the lighting pass's light list, the grass's instance tables): the
// chunk a shader reaches that way has no storage buffer bound over it, so it is imported from the uniform buffer's
// contents - which the per-draw copy reads anyway - before the draw. Without this the first frame in such a chunk
// read 0 (chunk 47 at +752 MB at every scene entry, chunk 50 at the first grass cut: 576 misses over a tour). An
// 8-byte-aligned word pair that happens to look like a heap address imports a chunk for nothing: bounded, and logged.
#define GC_SCAN_MAX 48
static int gc_scan_warned;
static void gc_scan_pointers(const uint32_t *w, uint64_t bytes) {
    uint64_t heap = gmem_heap_size();
    prof_scan_calls++;
    prof_scan_bytes += bytes;
    for (uint64_t i = 0; i + 1 < bytes / 4; i += 2) {
        uint64_t v = (uint64_t)w[i] | (uint64_t)w[i + 1] << 32;
        if (v < HEAP_BASE || v - HEAP_BASE >= heap) continue;
        int k = (int)((v - HEAP_BASE) >> gc_shift);
        if (k >= gc_n || gc[k].buf) continue;
        if (gc_scanned >= GC_SCAN_MAX) {
            if (!gc_scan_warned++) LOG("[vk] guest heap: %d chunks imported for pointers in uniform buffers: no more\n", gc_scanned);
            return;
        }
        if (gc_import(k)) {
            gc_scanned++;
            gc_remember(k);
            LOG("[vk] guest heap chunk %d (+%llu MB): a pointer in a uniform buffer (%llx): imported\n", k,
                (unsigned long long)((uint64_t)k << gc_shift) >> 20, (unsigned long long)v);
        }
    }
}

// Whether a pointer scan can still import anything: some chunk of the heap mapped so far isn't imported (and the
// scan's import limit isn't used up). Once every chunk is in, the scans are skipped (guest_copy_ex).
static bool gc_scan_needed(void) {
    static uint64_t c_heap;
    static uint32_t c_gen;
    static int c_scanned = -1, c_warned;
    static bool c_need = true;
    uint64_t heap = gmem_heap_size();
    if (heap != c_heap || gc_gen != c_gen || gc_scanned != c_scanned || gc_scan_warned != c_warned) {
        c_heap = heap; c_gen = gc_gen; c_scanned = gc_scanned; c_warned = gc_scan_warned;
        c_need = false;
        if (gc_scanned < GC_SCAN_MAX || !gc_scan_warned) {
            int n = (int)((heap + (1ull << gc_shift) - 1) >> gc_shift);
            if (n > gc_n) n = gc_n;
            for (int k = 0; k < n && !c_need; k++) c_need = !gc[k].buf;
        }
    }
    return c_need;
}

// A heap range a draw or dispatch binds: its chunks get imported (lazy mode), and the chunk after it as well - the
// game's storage buffers are bound with sizes the shaders read past (the lighting pass's tile list: the misses sat
// 1-9 MB into the chunk after the bound range), and a size of 0 means "the rest of the buffer".
static void gc_touch(uint64_t off, uint64_t size) {
    if (!gc_lazy || off >= HEAP_MAX) return;
    heap_lazy_touch(HEAP_BASE + off, size ? size : 1);  // (the lazy heap: the range itself)
    int k0 = (int)(off >> gc_shift), k1 = (int)((off + (size ? size : 1) - 1) >> gc_shift) + 1;
    if (k1 >= gc_n) k1 = gc_n - 1;
    for (int k = k0; k <= k1; k++) if (!gc[k].buf) gc_import(k);
}

// The chunk set's layout: lazy mode the table (GChunks), GMiss and the draw's chunks (GDir<k>); windows one storage
// binding each (shader.h).
// (once: pipeline layouts are made on the build workers, sets on the render thread)
static pthread_once_t gc_layout_once = PTHREAD_ONCE_INIT;
static void gmem_chunk_layout_make(void);
static VkDescriptorSetLayout gmem_chunk_layout(void) {
    pthread_once(&gc_layout_once, gmem_chunk_layout_make);
    return gc_layout;
}
static void gmem_chunk_layout_make(void) {
    gmem_chunk_shift();  // (gc_lazy / gc_n decided)
    VkShaderStageFlags st_ = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    static VkDescriptorSetLayoutBinding lb[GC_MAX];
    uint32_t nb = 0;
    if (gc_lazy) {
        lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_CHUNK_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, st_, NULL};
        lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_MISS_BINDING, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st_, NULL};
        for (int k = 0; k < GMEM_DIRECT_MAX; k++)
            lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_DIRECT_BINDING + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st_, NULL};
    } else {
        for (int k = 0; k < gc_n; k++) lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_CHUNK_BINDING + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st_, NULL};
    }
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = nb, .pBindings = lb};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &gc_layout));
}

// The chunk set for the pending submission: the table of imported chunks, GMiss and the draw's chunks dk[k] (-1: none)
// as GDir<k> (lazy), or the windows. Lazy sets are kept per submission and chunk generation, keyed by dk: a frame has a
// handful of storage buffer chunk combinations, so a draw binds a set it already has (no allocation, no update).
#define GC_SET_CACHE 32
static uint64_t gc_direct_bytes(int k) {  // (GDir<k>'s range: the chunk, within the storage buffer range limit)
    uint64_t lim = g_vk.props.limits.maxStorageBufferRange;
    return lim && gc[k].size > lim ? lim & ~3ull : gc[k].size;
}
static VkDescriptorSet gmem_chunk_set(const int dk[GMEM_DIRECT_MAX]) {
    if (!gc_dummy) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gc_dummy, &gc_dummy_mem, &info));
        memset(info.pMappedData, 0, 4096);
        bi.size = sizeof(uint32_t) * 2 * GC_MAX;  // n[GC_MAX] accesses, w[GC_MAX] lowest word index hit
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gc_miss_buf, &gc_miss_mem, &info));
        gc_miss = info.pMappedData;
        memset(gc_miss, 0, sizeof(uint32_t) * GC_MAX);
        memset(gc_miss + GC_MAX, 0xFF, sizeof(uint32_t) * GC_MAX);
    }
    uint64_t seq = vk_pending_seq();
    // A boot, or a reboot: the chunks shaders reached without a bind last time (this process, or cache/gmem_chunks.txt),
    // before they miss again. Once a boot per heap size (a chunk beyond the heap mapped so far comes when it grows) -
    // not "while nothing is imported": copies and storage buffers import chunks before the first set is built.
    if (gc_lazy && gc_remembered_heap != gmem_heap_size()) {
        gc_remembered_heap = gmem_heap_size();
        gc_remembered_load();
        for (int k = 0; k < gc_n; k++) if ((gc_remembered[k] || gmem_driver_chunks()) && !gc[k].buf) gc_import(k);
    }
    static struct { VkDescriptorSet set; int dk[GMEM_DIRECT_MAX]; } cache[GC_SET_CACHE];
    static int ncache, next;
    static VkSpan tab_span;  // (the table for this submission and generation, shared by its sets)
    // (windows: also when the heap was imported again since - guest_direct / gfast_prepare re-import as it grows
    // mid-submission, and a set still on the old import read zeros past its end for the rest of the submission)
    static VkBuffer gc_set_heap;
    if (gc_set_seq != seq || gc_set_gen != gc_gen || (!gc_lazy && gc_set_heap != gmem_buf)) { ncache = 0; next = 0; gc_set = VK_NULL_HANDLE; }
    if (!gc_lazy) {
        if (gc_set) return gc_set;
    } else {
        for (int j = 0; j < ncache; j++)
            if (!memcmp(cache[j].dk, dk, sizeof cache[j].dk)) return cache[j].set;
    }
    static VkDescriptorBufferInfo bi[GC_MAX + 2 + GMEM_DIRECT_MAX];
    static VkWriteDescriptorSet w[GC_MAX + 2 + GMEM_DIRECT_MAX];
    VkDescriptorSet set = vk_alloc_set(gmem_chunk_layout());
    uint32_t nw = 0;
    if (gc_lazy) {  // GChunks: uvec4 per chunk = device address lo, hi, words (0: not imported), 0
        if (!ncache) {
            static uint32_t tab[GC_MAX * 4];
            for (int k = 0; k < gc_n; k++) {
                tab[k * 4 + 0] = (uint32_t)gc[k].addr; tab[k * 4 + 1] = (uint32_t)(gc[k].addr >> 32);
                tab[k * 4 + 2] = gc[k].buf ? (uint32_t)(gc[k].size >> 2) : 0; tab[k * 4 + 3] = 0;
            }
            tab_span = vk_transient_copy(tab, sizeof tab, 256);
        }
        bi[0] = (VkDescriptorBufferInfo){tab_span.buf, tab_span.off, sizeof(uint32_t) * GC_MAX * 4};
        bi[1] = (VkDescriptorBufferInfo){gc_miss_buf, 0, sizeof(uint32_t) * 2 * GC_MAX};
        w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_CHUNK_BINDING,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[0]};
        w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_MISS_BINDING,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1]};
        for (int j = 0; j < GMEM_DIRECT_MAX; j++) {  // (GDir<j>: the chunk's own import, whole; unused: the zero buffer)
            int k = dk[j];
            bi[2 + j] = k >= 0 && k < gc_n && gc[k].buf ? (VkDescriptorBufferInfo){gc[k].buf, gc[k].boff, gc_direct_bytes(k)}
                                                       : (VkDescriptorBufferInfo){gc_dummy, 0, 4096};
            w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_DIRECT_BINDING + j,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[2 + j]};
        }
        int slot = ncache < GC_SET_CACHE ? ncache++ : (next++ % GC_SET_CACHE);
        cache[slot].set = set;
        memcpy(cache[slot].dk, dk, sizeof cache[slot].dk);
    } else {  // windows of the one import; one past it is the dummy (reads 0, as the zero buffer before the import)
        VkDescriptorBufferInfo all = gmem_info();
        for (int k = 0; k < gc_n; k++) {
            uint64_t off = (uint64_t)k << gc_shift;
            if (all.buffer == gmem_buf && gmem_buf && off < gmem_size)
                bi[k] = (VkDescriptorBufferInfo){gmem_buf, off, gmem_size - off < (1ull << gc_shift) ? gmem_size - off : 1ull << gc_shift};
            else bi[k] = (VkDescriptorBufferInfo){gc_dummy, 0, 4096};
            w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_CHUNK_BINDING + k,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[k]};
        }
    }
    rec_UpdateDescriptorSets(nw, w);
    gc_set = set; gc_set_seq = seq; gc_set_gen = gc_gen; gc_set_heap = gmem_buf;
    return set;
}

// Lazy mode, a draw: the imported chunks under its vertex / fragment storage buffers, in slot order (shader.h
// GMEM_DIRECT_MAX): gd[] for the shaders' GDirect push constants (the range each GDir<k> covers), dk[] the chunks for
// the set's GDir<k> bindings. A range over two chunks gives both. Accesses there are storage buffer loads, not the table.
// LARECOMP_VK_GMEM_DIRECT=0: none (every access through the table, as before; no shader change).
static void gmem_direct_pick(uint32_t stages, uint32_t gd[GMEM_DIRECT_MAX * 4], int dk[GMEM_DIRECT_MAX]) {
    static int on = -1;
    if (on < 0) {
        on = !getenv("LARECOMP_VK_GMEM_DIRECT") || atoi(getenv("LARECOMP_VK_GMEM_DIRECT")) != 0;
        if (!on) LOG("[vk] lazy chunks: storage buffer chunks through the table too (LARECOMP_VK_GMEM_DIRECT=0)\n");
    }
    memset(gd, 0, sizeof(uint32_t) * GMEM_DIRECT_MAX * 4);
    for (int j = 0; j < GMEM_DIRECT_MAX; j++) dk[j] = -1;
    int n = 0;
    for (int stage = 0; on && stage < 2; stage++) {
        if (!(stages & (1u << stage))) continue;
        for (int i = 0; i < 16 && n < GMEM_DIRECT_MAX; i++) {
            uint64_t a = sbufs(stage)[i].addr, sz = sbufs(stage)[i].size;  // (overlap: a snapshotted range's copy)
            if (a < HEAP_BASE || a - HEAP_BASE >= HEAP_MAX) continue;
            uint64_t off = a - HEAP_BASE;
            int k0 = (int)(off >> gc_shift), k1 = (int)((off + (sz ? sz : 1) - 1) >> gc_shift);
            for (int k = k0; k <= k1 && k < gc_n && n < GMEM_DIRECT_MAX; k++) {
                if (!gc[k].buf) continue;
                int j = 0;
                while (j < n && dk[j] != k) j++;
                if (j < n) continue;
                dk[n] = k;
                gd[n * 4 + 0] = (uint32_t)(((uint64_t)k << gc_shift) >> 2);
                gd[n * 4 + 1] = (uint32_t)(gc_direct_bytes(k) >> 2);
                gd[n * 4 + 2] = (uint32_t)gc[k].addr;
                gd[n * 4 + 3] = (uint32_t)(gc[k].addr >> 32);
                n++;
            }
        }
    }
}

// Binds the chunk set for a draw / dispatch whose shaders (stages: a mask of 1 << stage) use global memory: their storage
// buffers' chunks first.
static void gmem_chunk_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set_index, uint32_t stages) {
    static int log_sb = -1;  // LARECOMP_LOG_GMEM_SBUF=1: each distinct storage buffer bound to a gmem shader, once
    if (log_sb < 0) log_sb = getenv("LARECOMP_LOG_GMEM_SBUF") != NULL;
    for (int stage = 0; stage < 6; stage++) {
        if (!(stages & (1u << stage))) continue;
        for (int i = 0; i < 16; i++) {
            uint64_t a = sbufs(stage)[i].addr, sz = sbufs(stage)[i].size;  // (overlap: a snapshotted range's copy - its chunk)
            if (a < HEAP_BASE || a - HEAP_BASE >= HEAP_MAX) continue;
            if (log_sb) {
                static uint64_t seen[64]; static int nseen;
                uint64_t key = a ^ (sz << 40) ^ ((uint64_t)(stage * 16 + i) << 56);
                int j = 0; while (j < nseen && seen[j] != key) j++;
                if (j == nseen && nseen < 64) { seen[nseen++] = key; LOG("[vk] gmem sbuf stage %d slot %d: %llx + %llx (chunk %d)\n", stage, i, (unsigned long long)a, (unsigned long long)sz, (int)((a - HEAP_BASE) >> gc_shift)); }
            }
            gc_touch(a - HEAP_BASE, sz);
        }
    }
    uint32_t gd[GMEM_DIRECT_MAX * 4];
    int dk[GMEM_DIRECT_MAX] = {-1, -1, -1, -1};
    bool direct = gc_lazy && !maxwell_gmem_whole && bp == VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (direct) gmem_direct_pick(stages, gd, dk);
    VkDescriptorSet set = gmem_chunk_set(dk);
    rec_CmdBindDescriptorSets(cb, bp, layout, set_index, 1, &set, 0, NULL);
    if (direct) rec_CmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof gd, gd);
}

// Once a frame (the present's submission): a chunk shaders missed is imported for the next frame; the lowest address
// that missed is logged (a pointer the game keeps in a uniform buffer, which no bind told us about).
static void gc_frame(void) {
    if (!gc_shift || !gc_miss || !gc_lazy) return;
    for (int k = 0; k < gc_n; k++) {
        uint32_t m = gc_miss[k], w = gc_miss[GC_MAX + k];
        if (!m) continue;
        gc_miss[k] = 0;
        gc_miss[GC_MAX + k] = 0xFFFFFFFFu;
        stat_gc_misses += m;
        static int nlog;
        if (nlog++ < 40) LOG("[vk] guest heap chunk %d (+%llu MB): %u shader accesses before its import, lowest %llx: imported for the next frame\n", k,
                             (unsigned long long)((uint64_t)k << gc_shift) >> 20, m, (unsigned long long)HEAP_BASE + ((uint64_t)w << 2));
        gc_touch((uint64_t)k << gc_shift, 1);
        gc_remember(k);
    }
}

// In lazy mode the heap-side offsets of a copy are in chunks: one vkCmdCopyBuffer per chunk piece. other = the GPU side.
static void gmem_copy(VkCommandBuffer cb, VkBuffer other, const VkBufferCopy *cp, int n, bool to_heap) {
    if (to_heap && gmem_lazy_heap)  // (the lazy heap: what the GPU stores there must exist)
        for (int i = 0; i < n; i++) heap_lazy_touch(HEAP_BASE + cp[i].dstOffset, cp[i].size);
    if (!to_heap && heap_noncoherent())  // (the GPU's copies out of the heap - the vertex cache, gfast - read memory)
        for (int i = 0; i < n; i++) heap_clean(HEAP_BASE + cp[i].srcOffset, cp[i].size);
    if (!gc_lazy) {
        if (to_heap) rec_CmdCopyBuffer(cb, other, gmem_buf, (uint32_t)n, cp);
        else rec_CmdCopyBuffer(cb, gmem_buf, other, (uint32_t)n, cp);
        return;
    }
    for (int i = 0; i < n; i++) {
        uint64_t h = to_heap ? cp[i].dstOffset : cp[i].srcOffset, o = to_heap ? cp[i].srcOffset : cp[i].dstOffset, left = cp[i].size;
        while (left) {
            int k = (int)(h >> gc_shift);
            uint64_t in = h - ((uint64_t)k << gc_shift), piece = (1ull << gc_shift) - in < left ? (1ull << gc_shift) - in : left;
            if (k < gc_n && (gc[k].buf || gc_import(k)) && in + piece <= gc[k].size) {
                VkBufferCopy c = to_heap ? (VkBufferCopy){o, gc[k].boff + in, piece} : (VkBufferCopy){gc[k].boff + in, o, piece};
                if (to_heap) rec_CmdCopyBuffer(cb, other, gc[k].buf, 1, &c);
                else rec_CmdCopyBuffer(cb, gc[k].buf, other, 1, &c);
            }
            h += piece; o += piece; left -= piece;
        }
    }
}

// The heap is there for the GPU over this range (one import, or lazy chunks: imported on demand).
static bool gmem_covers(uint64_t off, uint64_t size) {
    if (gc_lazy) {
        if (off + size > gmem_heap_size()) return false;
        gc_touch(off, size);
        for (int k = (int)(off >> gc_shift); k <= (int)((off + size - 1) >> gc_shift); k++) if (!gc[k].buf) return false;
        return true;
    }
    return gmem_buf && off + size <= gmem_size;
}


// Compute dispatches that use global memory: the imported heap is host memory across PCIe on a discrete GPU, and a
// shader storing to it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660
// Super and on an RTX 3080 Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). Before
// such a dispatch its bound storage buffers (sorted, merged) are copied into a device-local buffer, the address table
// (binding GMAP_BUFFER_INDEX) tells the shader (translate.c, GLSL compute) where each range sits, loads and stores
// inside them use that copy, and a shader that stores gets the ranges copied back to the heap right after it (the
// game alternates its buffer sets per frame: the CPU isn't writing them meanwhile). Accesses outside the table use
// the heap as before. LARECOMP_VK_GMEM_FAST=0: no copy (empty table: everything goes to the heap, the old behaviour).
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];  // this dispatch's table (stage_set copies it into binding 20)
static VkBufferCopy gfast_cp[GMAP_MAX];       // its copies heap -> gfast_buf (reversed after a storing dispatch)
static int gfast_n;
static uint16_t gfast_slots[GMAP_MAX];        // the storage slots each table range holds
static VkBufferCopy gfast_back[GMAP_MAX];     // each range's exact bytes, gfast_buf -> heap (the copy back)
static uint32_t gfast_stamp;                  // this dispatch's stamp (gmap[GMAP_MAX].y: translate.c gfindw)

// The GPU's report of the table ranges each storing dispatch stored into (#355): the stamps gfindw leaves at
// GFAST_FLAG_WORD are copied after the dispatch into a host-visible ring, read once the submission is done
// (gfast_flags_poll) and noted per program and slot (csw_note: snap_storage's classes; gfast_finish's copy back).
#define GFR_N 4096  // (reports in flight: hundreds of dispatches a frame, two frames)
static VkBuffer gfr_buf;
static VmaAllocation gfr_mem;
static uint32_t *gfr_ptr;
static struct { uint64_t seq, code; uint32_t stamp; uint16_t slots[GMAP_MAX]; uint8_t n; bool busy; } gfr[GFR_N];
static int gfr_next, gfr_tail;  // (allocated in submission order: read from the tail while done)
static void gfast_flags_poll(void) {
    if (!gfr_ptr) return;
    uint64_t done = vk_completed_seq();
    bool inv = false;
    for (; gfr[gfr_tail].busy && gfr[gfr_tail].seq <= done; gfr_tail = (gfr_tail + 1) % GFR_N) {
        int r = gfr_tail;
        if (!inv) { vmaInvalidateAllocation(g_vk.vma, gfr_mem, 0, VK_WHOLE_SIZE); inv = true; }
        uint16_t covered = 0, written = 0;
        for (int i = 0; i < gfr[r].n; i++) {
            covered |= gfr[r].slots[i];
            if (gfr_ptr[r * GMAP_MAX + i] == gfr[r].stamp) written |= gfr[r].slots[i];
        }
        csw_note(gfr[r].code, covered, written);
        gfr[r].busy = false;
    }
}

static VkDescriptorBufferInfo gfast_info(void) {
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    return (VkDescriptorBufferInfo){gfast_buf, 0, GFAST_SIZE};
}

// ---- gmap_build (tools/test_vulkan_overlap.py extracts this block)
// The fast-copy table of a dispatch's storage slots: off[i] / size[i] the heap offset and size of slot i (size 0: not
// in the table). Each entry is one slot's range, 256-aligned for the loads (lo..hi) - overlapping ranges share one
// entry - with the slots it holds (bit i = storage slot i, the bit gfast_flags reports) and the exact bound bytes
// (xlo..xhi: what gets copied back, and where a store counts as the slot's - gmap[i].w, translate.c gfindw: the
// bytes before xlo in the low 8 bits, the words up to xhi above). Only overlaps merge: the report is per slot, and
// the copy back must not cover the memory between buffers, which the CPU may be writing meanwhile (one frame ahead
// with the overlap; gaps of up to 4 KB merged were copied back over its stores, #355). Fills tab[] (count / stamp
// left to the caller); returns the entries, -1 when they don't fit (GMAP_MAX, `room` bytes of gfast).
typedef struct { uint64_t lo, hi, xlo, xhi, off; uint16_t slots; } GmapEnt;
static int gmap_build(const uint64_t *off, const uint64_t *size, uint64_t top, uint64_t room, GmapEnt *r, uint32_t *tab, uint64_t *used) {
    int n = 0;
    for (int i = 0; i < 16; i++) {
        if (!size[i]) continue;
        uint64_t lo = off[i] & ~255ull, hi = (off[i] + size[i] + 255) & ~255ull, xhi = off[i] + size[i];
        if (hi > top) hi = top;
        if (xhi > top) xhi = top;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k] = (GmapEnt){lo, hi, off[i], xhi, 0, (uint16_t)(1u << i)};
    }
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (m && r[i].lo < r[m - 1].hi) {
            if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi;
            if (r[i].xlo < r[m - 1].xlo) r[m - 1].xlo = r[i].xlo;
            if (r[i].xhi > r[m - 1].xhi) r[m - 1].xhi = r[i].xhi;
            r[m - 1].slots |= r[i].slots;
        } else r[m++] = r[i];
    }
    if (m > GMAP_MAX) return -1;
    uint64_t o = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (o + len > room) return -1;
        r[i].off = o;
        tab[i * 4 + 0] = (uint32_t)r[i].lo;
        tab[i * 4 + 1] = (uint32_t)len;
        tab[i * 4 + 2] = (uint32_t)(o >> 2);
        tab[i * 4 + 3] = (uint32_t)(r[i].xlo - r[i].lo) | (uint32_t)((r[i].xhi - r[i].lo + 3) >> 2) << 8;
        o += (len + 255) & ~255ull;
    }
    *used = o;
    return m;
}
// ---- end gmap_build

static void gfast_prepare(VkCommandBuffer cb) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    if (!gc_lazy) gmem_info();  // (the heap import, made on first use)
    gfast_info();
    if (!on || (!gmem_buf && !gc_lazy)) return;
    gfast_flags_poll();
    uint64_t sa[16], ss[16], top = gc_lazy ? gmem_heap_size() : gmem_size;
    for (int i = 0; i < 16; i++) {  // heap offsets of the bound storage buffers (overlap: a snapshotted range's copy)
        uint64_t a = sbufs(5)[i].addr, sz = sbufs(5)[i].size;
        bool use = a && sz && a >= HEAP_BASE && gmem_covers(a - HEAP_BASE, sz);
        sa[i] = use ? a - HEAP_BASE : 0, ss[i] = use ? sz : 0;
    }
    GmapEnt r[16];
    uint64_t off = 0;
    int m = gmap_build(sa, ss, top, (uint64_t)GFAST_FLAG_WORD * 4, r, gmap_tab, &off);
    if (m < 0) { memset(gmap_tab, 0, sizeof gmap_tab); return; }  // (too much: the heap as before; the flags sit above)
    VkBufferCopy cp[16];
    for (int i = 0; i < m; i++) {
        cp[i] = (VkBufferCopy){r[i].lo, r[i].off, r[i].hi - r[i].lo};
        gfast_back[i] = (VkBufferCopy){r[i].off + (r[i].xlo - r[i].lo), r[i].xlo, r[i].xhi - r[i].xlo};
        gfast_slots[i] = r[i].slots;
    }
    if (!m) return;
    if (!++gfast_stamp) gfast_stamp = 1;
    gmap_tab[GMAP_MAX * 4 + 1] = gfast_stamp;
    if (getenv("LARECOMP_LOG_GFAST")) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == strtoull(getenv("LARECOMP_LOG_GFAST"), NULL, 16) && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges, %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, (unsigned long long)(off >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + HEAP_BASE), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    gmem_copy(cb, gfast_buf, cp, m, false);
    vk_full_barrier(cb);
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    memcpy(gfast_cp, cp, (size_t)m * sizeof cp[0]);
    gfast_n = m;
}

// After a storing dispatch: its ranges back to the heap (before anything else reads them: draws, the CPU after the fence).
// The stamps go to the report ring first, then each range's bound bytes back to the heap.
static void gfast_finish(VkCommandBuffer cb) {
    if (!gfast_n) return;
    vk_full_barrier(cb);
    uint64_t code = st.program->stages[5].code_addr;
    if (!gfr_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFR_N * GMAP_MAX * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfr_buf, &gfr_mem, &info) == VK_SUCCESS) gfr_ptr = info.pMappedData;
    }
    int rr = gfr_next;
    if (gfr_ptr && code && !gfr[rr].busy) {  // (the ring full of pending reports: none from this dispatch)
        gfr_next = (gfr_next + 1) % GFR_N;
        VkBufferCopy fc = {(uint64_t)GFAST_FLAG_WORD * 4, (uint64_t)rr * GMAP_MAX * 4, (uint64_t)gfast_n * 4};
        rec_CmdCopyBuffer(cb, gfast_buf, gfr_buf, 1, &fc);
        gfr[rr].seq = vk_pending_seq(), gfr[rr].code = code, gfr[rr].stamp = gfast_stamp, gfr[rr].n = (uint8_t)gfast_n, gfr[rr].busy = true;
        memcpy(gfr[rr].slots, gfast_slots, sizeof gfast_slots);
    }
    gmem_copy(cb, gfast_buf, gfast_back, gfast_n, true);  // (every range: a slot written only now and then is never skipped)
    vk_full_barrier(cb);
    gfast_n = 0;
}

// ---- shader global memory as copies (no heap import: panvk on an Orange Pi 5, Honeykrisp on Apple M1 - issue #483)
// Without VK_EXT_external_memory_host the GPU can't see the guest heap, and driver memory can't stand in for it there
// (panvk: no cached coherent type, and the game's exclusive loads fault on uncached memory; Honeykrisp: the heap lost
// the game's writes). So every stage reaches its storage buffers through the address table (translate.c
// maxwell_gmem_mirror), which points into one host-visible buffer:
//  - ranges only read: copied from guest memory when the draw or dispatch is recorded, once per submission (a ring,
//    reused once the submissions that read it are done);
//  - ranges a compute dispatch stores to: a slot, the GPU's own copy, which later draws, dispatches and vertex fetches
//    use. The CPU writes such buffers too (the game resets a list the GPU fills), so the two are merged by word: what
//    the CPU changed since the last merge goes into the slot in GPU order before its next use, and after each storing
//    dispatch the slot is copied to a readback area; once that submission is done, the words the GPU changed go to
//    guest memory (gmir_writeback: at the game's fence waits).
// A compute dispatch's uniform buffers are in its table too (read only): the light culling reads its parameters
// through pointers the driver constants hand it. Anything outside the table reads 0 and drops its stores.
// LARECOMP_VK_GMEM_MIRROR=0: off (reads return zero, as before); LARECOMP_VK_NO_HOST_IMPORT=1 (device.c) tests it on any GPU.
#define GMIR_SIZE (96ull << 20)
#define GMIR_RING (64ull << 20)  // [0, GMIR_RING): the read-only copies; the rest: slots
#define GMIR_SLOTS 128
#define GMIR_RB 4                // readbacks of a slot in flight
#define GMIR_FIFO 4096
typedef struct {
    uint64_t lo, hi, off;              // guest range (word-aligned) and its copy's offset in gmir_buf
    uint64_t gpu_seq, last_use;        // last submission that stored to it / used it
    uint64_t checked_seq;              // submission whose CPU changes went in (gmir_cpu_changes: once each)
    uint8_t *base;                     // guest memory as of the last merge
    uint64_t rb_off[GMIR_RB], rb_seq[GMIR_RB];  // readback areas: the slot after a storing dispatch, until merged
    uint8_t *rb_base[GMIR_RB];         // ... and the base each started from
    uint8_t *rb_cpu[GMIR_RB];          // ... and a bit per word the CPU's changes went in after it (gmir_merge_words)
    bool used;
} GmirSlot;
static VkBuffer gmir_buf;
static VmaAllocation gmir_mem;
static uint8_t *gmir_ptr;
static pthread_mutex_t gmir_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t lo, hi, seq; } gmir_fifo[GMIR_FIFO];  // ring allocations in order
static int gmir_fh, gmir_ft;
static uint64_t gmir_head;
static GmirSlot gmir_slot[GMIR_SLOTS];
static GmirSlot *gmir_stored[16];  // the slots the dispatch being recorded stores to (gmir_after_dispatch)
static int gmir_nstored;
static struct { uint64_t lo, hi, seq, off; } gmir_memo[64];  // this submission's read-only copies
static int gmir_memo_at;
// A merge into guest memory with no new submission (a wait for earlier ones): this submission's shared copies of guest
// memory (guest_copy, the read-only copies above) are from before it
static void gmir_merged_now(void) {
    guest_copy_flush();
    for (int k = 0; k < 64; k++) gmir_memo[k].seq = 0;
}

static bool gmir_on(void) {
    static int on = -1;
    if (on < 0) {
        if (!g_vk.dev) return false;  // (not decided before the device)
        const char *e = getenv("LARECOMP_VK_GMEM_MIRROR");
        on = !g_vk.host_import && !getenv("LARECOMP_VK_NO_GMEM") && (!e || atoi(e) != 0);
#ifdef __linux__
        // The heap as the driver's memory: shaders read it directly, no copies - decided on the heap itself, made now
        // (else right after this, in backend_guest_heap_prepare, still before any game thread). If it fails, copies.
        if (on && heap_dmabuf_wanted()) {
            guest_heap_dmabuf();
            if (gmem_dmabuf) {
                on = 0, gmir_driver_heap = true;
                LOG("[vk] shader global memory: the heap as driver memory, no copies\n");
                return on;
            }
            LOG("[vk] shader global memory: the heap couldn't be driver memory (see above), copies instead\n");
        }
#endif
        if (on) LOG("[vk] shader global memory: copies of the bound buffers (no host memory import here)\n");
        else if (!g_vk.host_import) LOG("[vk] shader global memory: no host memory import and no copies: reads return zero\n");
    }
    return on;
}

static void gmir_init(void) {
    if (gmir_buf) return;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GMIR_SIZE,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gmir_buf, &gmir_mem, &info));
    gmir_ptr = info.pMappedData;
    VkMemoryPropertyFlags fl;
    vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &fl);
    LOG("[vk] shader global memory copies: %llu MB, memory type %u (%s%s)\n", (unsigned long long)(GMIR_SIZE >> 20), info.memoryType,
        fl & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local, " : "", fl & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "uncached");
}

// size bytes of the read-only ring for the pending submission (waits for older submissions still reading that part);
// ~0: no room (too big, or this submission's own copies fill it)
static uint64_t gmir_ring_alloc(uint64_t size) {
    size = (size + 255) & ~255ull;
    if (size > GMIR_RING / 4) return ~0ull;
    uint64_t pending = vk_pending_seq(), done = vk_completed_seq(), wait = 0;
    while (gmir_ft != gmir_fh && gmir_fifo[gmir_ft].seq <= done) gmir_ft = (gmir_ft + 1) % GMIR_FIFO;
    if ((gmir_fh + 1) % GMIR_FIFO == gmir_ft) return ~0ull;
    if (gmir_head + size > GMIR_RING) gmir_head = 0;
    uint64_t lo = gmir_head, hi = lo + size;
    for (int i = gmir_ft; i != gmir_fh; i = (i + 1) % GMIR_FIFO) {
        if (gmir_fifo[i].seq <= done || gmir_fifo[i].hi <= lo || hi <= gmir_fifo[i].lo) continue;
        if (gmir_fifo[i].seq >= pending) return ~0ull;
        if (gmir_fifo[i].seq > wait) wait = gmir_fifo[i].seq;
    }
    if (wait) {
        wait_why = "gmem copies ring";
        vk_wait_seq(wait);
    }
    gmir_fifo[gmir_fh].lo = lo, gmir_fifo[gmir_fh].hi = hi, gmir_fifo[gmir_fh].seq = pending;
    gmir_fh = (gmir_fh + 1) % GMIR_FIFO;
    gmir_head = hi;
    return lo;
}

static uint64_t gmir_stride(const GmirSlot *m) { return (m->hi - m->lo + 255) & ~255ull; }
static uint64_t gmir_slot_end(const GmirSlot *m) { return m->off + (uint64_t)(GMIR_RB + 1) * gmir_stride(m); }

// ---- gmir_merge_words (tools/test_vulkan_overlap.py)
// One readback (n words: gpu, the slot after a storing dispatch; was, the base it started from) into guest memory.
// A word the GPU changed goes in unless the CPU wrote it since: the CPU's write is the later one (with the overlap the
// game builds the next frame while the GPU runs this one - it resets a list the GPU fills, for that next frame - and
// as with the storage snapshots' merge, rs_copy_make, the CPU wins where both changed). Two ways the CPU wrote since:
//  - its change already went into the slot after this readback (cpu, a bit per word, gmir_cpu_changes): skipped;
//  - not yet (guest differs from base, what the slot was last given): guest keeps it, and base takes the slot's value,
//    so the next gmir_cpu_changes sees the CPU's word as a change and puts it in the slot. The compare and the store
//    are one atomic step: the game thread may write the word meanwhile (this runs at submissions too).
// The newer readbacks started from an older base: what this one brings in is theirs too, or they'd take these words
// for GPU changes again and undo what the CPU wrote in between.
static void gmir_merge_words(uint64_t n, const uint32_t *gpu, const uint32_t *was, const uint8_t *cpu, uint32_t *guest,
                             uint32_t *base, uint32_t *const *newer, int nn) {
    for (uint64_t w = 0; w < n; w++) {
        if (gpu[w] == was[w] || (cpu[w >> 3] >> (w & 7) & 1)) continue;
        uint32_t expect = base[w];
        __atomic_compare_exchange_n(&guest[w], &expect, gpu[w], false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        base[w] = gpu[w];
        for (int j = 0; j < nn; j++) newer[j][w] = gpu[w];
    }
}
// ---- end gmir_merge_words

// The readbacks whose submission is done, oldest first per slot: the words the GPU changed, into guest memory (gmir_lock)
static void gmir_merge_locked(void) {
    uint64_t done = vk_completed_seq();
    for (int i = 0; i < GMIR_SLOTS; i++) {
        GmirSlot *m = &gmir_slot[i];
        if (!m->used) continue;
        for (;;) {
            int k = -1;
            for (int j = 0; j < GMIR_RB; j++)
                if (m->rb_seq[j] && m->rb_seq[j] <= done && (k < 0 || m->rb_seq[j] < m->rb_seq[k])) k = j;
            if (k < 0) break;
            uint64_t n = (m->hi - m->lo) / 4;
            vmaInvalidateAllocation(g_vk.vma, gmir_mem, m->rb_off[k], n * 4);
            const uint32_t *gpu = (const uint32_t *)(gmir_ptr + m->rb_off[k]), *was = (const uint32_t *)m->rb_base[k];
            uint32_t *newer[GMIR_RB];
            int nn = 0;
            for (int j = 0; j < GMIR_RB; j++)
                if (j != k && m->rb_seq[j] > m->rb_seq[k]) newer[nn++] = (uint32_t *)m->rb_base[j];
            gmir_merge_words(n, gpu, was, m->rb_cpu[k], (uint32_t *)(uintptr_t)m->lo, (uint32_t *)m->base, newer, nn);
            m->rb_seq[k] = 0;
        }
    }
}

static void gmir_writeback(void) {
    if (!gmir_buf) return;
    pthread_mutex_lock(&gmir_lock);
    gmir_merge_locked();
    pthread_mutex_unlock(&gmir_lock);
}

static bool gmir_slot_idle(const GmirSlot *m, uint64_t done) {
    bool busy = m->last_use > done;
    for (int j = 0; j < GMIR_RB; j++) busy |= m->rb_seq[j] != 0;
    return m->used && !busy;
}
static void gmir_slot_drop(GmirSlot *m) {
    free(m->base);
    for (int j = 0; j < GMIR_RB; j++) free(m->rb_base[j]), free(m->rb_cpu[j]);
    memset(m, 0, sizeof *m);
}
// Idle slots unused since before submission `before` go; none of those and lru: the least recently used idle one
static bool gmir_slot_reclaim(uint64_t before, bool lru) {
    uint64_t done = vk_completed_seq();
    GmirSlot *oldest = NULL;
    bool any = false;
    for (int i = 0; i < GMIR_SLOTS; i++) {
        GmirSlot *m = &gmir_slot[i];
        if (!gmir_slot_idle(m, done)) continue;
        if (m->last_use < before) gmir_slot_drop(m), any = true;
        else if (!oldest || m->last_use < oldest->last_use) oldest = m;
    }
    if (!any && lru && oldest) gmir_slot_drop(oldest), any = true;
    return any;
}
// Room for a slot of size bytes and its readbacks after the ring: first fit
static uint64_t gmir_slot_place(uint64_t size) {
    size = (uint64_t)(GMIR_RB + 1) * ((size + 255) & ~255ull);
    for (uint64_t at = GMIR_RING; at + size <= GMIR_SIZE;) {
        bool clash = false;
        for (int i = 0; i < GMIR_SLOTS && !clash; i++) {
            GmirSlot *m = &gmir_slot[i];
            if (m->used && m->off < at + size && at < gmir_slot_end(m)) at = gmir_slot_end(m), clash = true;
        }
        if (!clash) return at;
    }
    return ~0ull;
}

// What the CPU changed in a slot's range since the last merge, into the slot, recorded on cb; once a submission
// (the draws of a list see guest memory as of their recording, like every other copy) (gmir_lock)
static void gmir_cpu_changes(GmirSlot *m, VkCommandBuffer cb) {
    uint64_t n = (m->hi - m->lo) / 4, pending = vk_pending_seq();
    if (m->checked_seq == pending) return;
    m->checked_seq = pending;
    const uint32_t *guest = (const uint32_t *)(uintptr_t)m->lo;
    uint32_t *base = (uint32_t *)m->base;
    if (!memcmp(guest, base, n * 4)) return;
    // Readbacks still to be merged: the slot holds the GPU's stores, which base doesn't have yet. Only the words the CPU
    // changed go in then (a joined gap would put base's stale words over them), each marked in those readbacks: they
    // were stored before the CPU's word, which wins (gmir_merge_words).
    uint8_t *mark[GMIR_RB];
    int nm = 0;
    bool exact = false;
    for (int j = 0; j < GMIR_RB; j++) {
        exact |= m->rb_seq[j] != 0;
        if (m->rb_seq[j] && m->rb_seq[j] < pending) mark[nm++] = m->rb_cpu[j];  // (this submission's come after: none)
    }
    bool any = false;
    for (uint64_t w = 0; w < n;) {
        if (guest[w] == base[w]) { w++; continue; }
        uint64_t e = w;
        while (e < n && (guest[e] != base[e] || (!exact && e + 16 < n && memcmp(guest + e, base + e, 64)))) e++;  // (small gaps join)
        VkSpan sp = vk_transient_copy(guest + w, (e - w) * 4, 16);
        VkBufferCopy c = {sp.off, m->off + w * 4, (e - w) * 4};
        rec_CmdCopyBuffer(cb, sp.buf, gmir_buf, 1, &c);
        memcpy(base + w, guest + w, (e - w) * 4);
        for (int j = 0; j < nm; j++)
            for (uint64_t x = w; x < e; x++) mark[j][x >> 3] |= (uint8_t)(1u << (x & 7));
        stat_upload_bytes += (e - w) * 4;
        any = true;
        w = e;
    }
    if (any) vk_full_barrier(cb);
}

// The address table of a stage's storage buffers (gmap_tab's layout) for the draw or dispatch being recorded. store: a
// dispatch that stores (its slots go to gmir_stored). cb: where CPU changes to slots can be recorded now (outside a
// render pass), or NULL (a draw: the submission's upload buffer, while no dispatch of this submission stored there).
static void gmir_table(int stage, bool store, VkCommandBuffer cb, uint32_t *tab) {
    gmir_init();
    memset(tab, 0, sizeof(uint32_t) * (GMAP_MAX + 1) * 4);
    if (store) gmir_nstored = 0;
    struct { uint64_t lo, hi; bool ro; } r[34];
    int n = 0, m = 0;
    for (int pass = 0; pass < 2; pass++) {  // (with the uniform buffers; too many ranges: the storage buffers alone)
        n = 0;
        for (int i = 0; i < (stage == 5 && !pass ? 34 : 16); i++) {
            bool ubo = i >= 16;
            Range b = ubo ? st.ubuf[5][i - 16] : sbufs(stage)[i];
            if (!b.addr || !b.size) continue;
            if (b.addr < HEAP_BASE || b.addr + b.size > HEAP_BASE + HEAP_MAX) {
                static int nlog;
                if (!ubo && nlog++ < 20)
                    LOG("[vk] gmem copies: stage %d buffer %d %llx+%llx outside the heap: reads zero\n", stage, i,
                        (unsigned long long)b.addr, (unsigned long long)b.size);
                continue;
            }
            uint64_t lo = b.addr & ~3ull, hi = (b.addr + b.size + 3) & ~3ull;
            int k = n++;
            while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
            r[k].lo = lo, r[k].hi = hi, r[k].ro = ubo;
        }
        m = 0;
        for (int i = 0; i < n; i++) {
            if (m && r[i].lo < r[m - 1].hi) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; r[m - 1].ro &= r[i].ro; }
            else r[m++] = r[i];
        }
        if (m <= GMAP_MAX) break;
    }
    if (m > GMAP_MAX) m = GMAP_MAX;
    uint64_t pending = vk_pending_seq();
    pthread_mutex_lock(&gmir_lock);
    int out = 0;
    for (int i = 0; i < m; i++) {
        uint64_t lo = r[i].lo, hi = r[i].hi, off = ~0ull;
        GmirSlot *slot = NULL;
        for (int k = 0; k < GMIR_SLOTS && !slot; k++)
            if (gmir_slot[k].used && gmir_slot[k].lo <= lo && hi <= gmir_slot[k].hi) slot = &gmir_slot[k];
        if (!slot && store && !r[i].ro) {  // a new GPU copy, starting from the CPU's
            // (slots unused for ~600 submissions make room first - a level's buffers, gone; full: the least recently
            // used idle one goes - some dispatches store to small buffers at a new address each frame)
            if (pending > 600) gmir_slot_reclaim(pending - 600, false);
            int k = 0;
            uint64_t at = ~0ull;
            bool waited = false;
            for (int tries = 0; tries < 8; tries++) {
                for (k = 0; k < GMIR_SLOTS && gmir_slot[k].used; k++) {}
                if (k < GMIR_SLOTS && (at = gmir_slot_place(hi - lo)) != ~0ull) break;
                if (gmir_slot_reclaim(0, true)) continue;
                // No idle slot: the slots of the submissions already made come free once those are done and merged (often
                // done already, only not merged yet). Wait for them (not this recording, which isn't submitted: the slots
                // it uses, this dispatch's too, have last_use pending and stay), merge, and try again.
                if (waited || pending < 2) break;
                waited = true;
                pthread_mutex_unlock(&gmir_lock);
                wait_why = "gmem copies slots";
                vk_wait_seq(pending - 1);
                pthread_mutex_lock(&gmir_lock);
                gmir_merge_locked();
                gmir_merged_now();
                tries--;
            }
            if (at != ~0ull) {
                slot = &gmir_slot[k];
                *slot = (GmirSlot){.lo = lo, .hi = hi, .off = at, .used = true, .base = malloc(hi - lo)};
                for (int j = 0; j < GMIR_RB; j++)
                    slot->rb_off[j] = at + (uint64_t)(j + 1) * gmir_stride(slot), slot->rb_base[j] = malloc(hi - lo),
                    slot->rb_cpu[j] = malloc((hi - lo) / 32 + 1);
                memcpy(slot->base, (const void *)(uintptr_t)lo, hi - lo);
                memcpy(gmir_ptr + at, slot->base, hi - lo);
                vmaFlushAllocation(g_vk.vma, gmir_mem, at, hi - lo);
                slot->checked_seq = pending;
                stat_upload_bytes += hi - lo;
            } else {
                static uint64_t nlost;
                nlost++;
                if (nlost <= 20 || !(nlost & (nlost - 1)))
                    LOG("[vk] gmem copies: no slot for %llx+%llx: its stores are lost (%llu so far)\n", (unsigned long long)lo,
                        (unsigned long long)(hi - lo), (unsigned long long)nlost);
            }
        }
        if (slot) {
            if (cb) gmir_cpu_changes(slot, cb);
            else if (slot->gpu_seq < pending) gmir_cpu_changes(slot, vk_upload_cmd());
            off = slot->off + (lo - slot->lo);
            slot->last_use = pending;
            if (store && !r[i].ro && gmir_nstored < 16) gmir_stored[gmir_nstored++] = slot;
        } else {
            for (int k = 0; k < 64 && off == ~0ull; k++)  // (the same range again in this submission: its copy)
                if (gmir_memo[k].seq == pending && gmir_memo[k].lo == lo && gmir_memo[k].hi == hi) off = gmir_memo[k].off;
            if (off == ~0ull) {
                off = gmir_ring_alloc(hi - lo);
                if (off == ~0ull) {
                    static int nlog;
                    if (nlog++ < 20) LOG("[vk] gmem copies: stage %d range %llx+%llx doesn't fit: reads zero\n", stage,
                                         (unsigned long long)lo, (unsigned long long)(hi - lo));
                    continue;
                }
                memcpy(gmir_ptr + off, (const void *)(uintptr_t)lo, hi - lo);
                vmaFlushAllocation(g_vk.vma, gmir_mem, off, hi - lo);
                stat_upload_bytes += hi - lo;
                gmir_memo[gmir_memo_at].lo = lo, gmir_memo[gmir_memo_at].hi = hi, gmir_memo[gmir_memo_at].seq = pending;
                gmir_memo[gmir_memo_at].off = off;
                gmir_memo_at = (gmir_memo_at + 1) % 64;
            }
        }
        tab[out * 4 + 0] = (uint32_t)(lo - HEAP_BASE);
        tab[out * 4 + 1] = (uint32_t)(hi - lo);
        tab[out * 4 + 2] = (uint32_t)(off >> 2);
        out++;
    }
    pthread_mutex_unlock(&gmir_lock);
    tab[GMAP_MAX * 4] = (uint32_t)out;
}

// After a storing dispatch: its slots copied to readback areas (merged into guest memory once done)
static void gmir_after_dispatch(VkCommandBuffer cb) {
    if (!gmir_nstored) return;
    uint64_t pending = vk_pending_seq();
    vk_full_barrier(cb);
    pthread_mutex_lock(&gmir_lock);
    for (int i = 0; i < gmir_nstored; i++) {
        GmirSlot *m = gmir_stored[i];
        bool dup = false;
        for (int j = 0; j < i; j++) dup |= gmir_stored[j] == m;
        if (dup || !m->used) continue;
        int k = -1;
        for (int j = 0; j < GMIR_RB; j++) if (m->rb_seq[j] == pending) k = j;  // (again this submission: the same area)
        while (k < 0) {
            for (int j = 0; j < GMIR_RB && k < 0; j++) if (!m->rb_seq[j]) k = j;
            if (k >= 0) break;
            uint64_t oldest = ~0ull;  // (all in flight: the oldest must be done and merged first)
            for (int j = 0; j < GMIR_RB; j++) if (m->rb_seq[j] < oldest) oldest = m->rb_seq[j];
            if (oldest >= pending) break;
            pthread_mutex_unlock(&gmir_lock);
            wait_why = "gmem copies readback";
            vk_wait_seq(oldest);
            pthread_mutex_lock(&gmir_lock);
            gmir_merge_locked();
        }
        if (k < 0) continue;
        if (m->rb_seq[k] != pending) {
            memcpy(m->rb_base[k], m->base, m->hi - m->lo);
            memset(m->rb_cpu[k], 0, (m->hi - m->lo) / 32 + 1);
        }
        VkBufferCopy c = {m->off, m->rb_off[k], m->hi - m->lo};
        rec_CmdCopyBuffer(cb, gmir_buf, gmir_buf, 1, &c);
        m->rb_seq[k] = pending;
        m->gpu_seq = pending;
    }
    gmir_nstored = 0;
    pthread_mutex_unlock(&gmir_lock);
    vk_full_barrier(cb);
}

// (guest_direct) vertex / index data a slot holds: the GPU's copy (the game fills some vertex buffers by compute)
static bool gmir_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (!gmir_buf) return false;
    bool hit = false;
    pthread_mutex_lock(&gmir_lock);
    for (int k = 0; k < GMIR_SLOTS && !hit; k++) {
        GmirSlot *m = &gmir_slot[k];
        if (!m->used || addr < m->lo || addr + size > m->hi) continue;
        uint64_t pending = vk_pending_seq();
        if (m->gpu_seq < pending) gmir_cpu_changes(m, vk_upload_cmd());  // (what the CPU wrote there too)
        m->last_use = pending;
        *buf = gmir_buf, *off = m->off + (addr - m->lo);
        hit = true;
    }
    pthread_mutex_unlock(&gmir_lock);
    return hit;
}

// A reboot (GPU idle): the guest memory behind every slot is replaced
static void gmir_reset(void) {
    pthread_mutex_lock(&gmir_lock);
    for (int i = 0; i < GMIR_SLOTS; i++) if (gmir_slot[i].used) gmir_slot_drop(&gmir_slot[i]);
    gmir_fh = gmir_ft = 0;
    gmir_head = 0;
    memset(gmir_memo, 0, sizeof gmir_memo);
    gmir_nstored = 0;
    pthread_mutex_unlock(&gmir_lock);
}

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. LARECOMP_VK_VCACHE=0: off.
#define VC_PAGE 4096ull
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
#define VC_BUDGET (768ull << 20)      // device-local bytes kept; the least recently used go first
typedef struct { uint64_t lo, hi, used_seq; uint32_t gen, epoch; VkBuffer buf; VmaAllocation mem; bool gpu; } VcEnt;
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
    }
    vc_ndead = k;
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq;
    vc_bytes -= e->hi - e->lo;
    memset(e, 0, sizeof *e);
    return true;
}

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
    int n = plat_written_pages(TRACK_PROBE_PAGE, VC_PAGE, &one, 1, &pg);  // (is there write tracking?)
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_page_gen = calloc(HEAP_MAX / VC_PAGE, sizeof *vc_page_gen);
    vc_page_gpu = calloc(HEAP_MAX / VC_PAGE, 1);
    vc_page_gen[0] = ++vc_gen;  // (the probe took page 0's tracking)
    return true;
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside the heap, or pages the GPU writes).
// *now: the generation to pass next time.
// (gpu_unknown: pages the GPU writes answer -1 - the upload checks; the storage write watch asks about the CPU alone)
static int pages_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now, bool gpu_unknown) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
    if (n < 0) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
    *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (gpu_unknown && vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) { return pages_written(addr, size, since, now, true); }
// The storage write watch (watch_check): CPU writes only; the GPU's own writes to the range (DMA) don't count
static int pages_cpu_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) { return pages_written(addr, size, since, now, false); }
// Pages [addr, addr+size) stamped written after generation `since` by the looks so far (no OS query: the caller just
// looked at them). 1 yes, 0 no, -1 no tracking.
static int pages_seen_written(uint64_t addr, uint64_t size, uint32_t since) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    for (uint64_t p = (addr - HEAP_BASE) / VC_PAGE; p < (addr - HEAP_BASE + size + VC_PAGE - 1) / VC_PAGE; p++)
        if (vc_page_gen[p] > since) return 1;
    return 0;
}

// Heap pages [lo, hi) (offsets) written by the GPU: never cached from now on.
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!pt_init()) return;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < HEAP_MAX / VC_PAGE; p++) vc_page_gpu[p] = 1;
    vc_epoch++;
}

// (non-coherent heap) the ranges a storing shader has bound: written back and invalidated when it is recorded and
// again once its submission is done (see heap_note_type)
#define GW_INV_MAX 8192
static struct { uint64_t lo, hi, seq; } gw_inv[GW_INV_MAX];
static int ngw_inv;
static pthread_mutex_t gw_inv_lock = PTHREAD_MUTEX_INITIALIZER;
static void gw_inval_add(uint64_t a, uint64_t sz) {
    plat_cache_op(a, sz, true);
    pthread_mutex_lock(&gw_inv_lock);
    // (full - not seen in play: this range only gets the write-back above)
    if (ngw_inv < GW_INV_MAX) gw_inv[ngw_inv].lo = a, gw_inv[ngw_inv].hi = a + sz, gw_inv[ngw_inv].seq = vk_pending_seq(), ngw_inv++;
    pthread_mutex_unlock(&gw_inv_lock);
}
static void gw_inval_done(uint64_t done) {
    if (!heap_noncoherent() || !ngw_inv) return;
    pthread_mutex_lock(&gw_inv_lock);
    int o = 0;
    for (int i = 0; i < ngw_inv; i++) {
        if (gw_inv[i].seq <= done) plat_cache_op(gw_inv[i].lo, gw_inv[i].hi - gw_inv[i].lo, true);
        else gw_inv[o++] = gw_inv[i];
    }
    ngw_inv = o;
    pthread_mutex_unlock(&gw_inv_lock);
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = sbufs(stage)[i].addr, sz = sbufs(stage)[i].size;  // (overlap: the copy, where the shader wrote)
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX) vc_mark_gpu(a - HEAP_BASE, a - HEAP_BASE + sz);
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX && heap_noncoherent()) gw_inval_add(a, sz);
    }
}

static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = getenv("LARECOMP_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        // integrated GPU with a userptr heap (only with LARECOMP_WRITE_TRACKING=1: tracking is off there otherwise): the
        // heap already is the GPU's memory, no bus to save - the copies would only cost. LARECOMP_VK_VCACHE=1: on.
        if (vc_on && !e && gmem_userptr && g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            LOG("[vk] vertex cache off: integrated GPU\n");
            vc_on = 0;
        }
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
    if (!vc_on || (!gmem_buf && !gc_lazy) || size > VC_MAX_RANGE) return false;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    if (!gmem_covers(lo, hi - lo)) return false;
    uint64_t pend = vk_pending_seq();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) return false;
        if (vc_ndead) vc_free_dead(false);
        if (free_slot == ~0u) {
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) return false;
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < pend && (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) return false;
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); return false; }
        e->lo = lo; e->hi = hi;
        vc_bytes += hi - lo;
    }
    if (e->epoch != vc_epoch) {  // (pages turned GPU-written since: is this range one of them?)
        e->gpu = false;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && !e->gpu; p++) e->gpu = vc_page_gpu[p];
        e->epoch = vc_epoch;
    }
    if (e->gpu) { prof_vc_bypass++; return false; }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    prof_vc_hits++;
    *buf = e->buf;
    *off = addr - HEAP_BASE - lo;
    return true;
}

static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + 64 * VC_PAGE; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = vk_upload_cmd();
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[64];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            if (e->gen && vc_page_gen[p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE;
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 64) { nc = 1; cp[0] = (VkBufferCopy){e->lo, 0, e->hi - e->lo}; break; }  // (scattered: the whole range)
            cp[nc++] = (VkBufferCopy){o, o - e->lo, VC_PAGE};
        }
        if (nc) {
            gmem_copy(cb, e->buf, cp, nc, false);
            for (int k = 0; k < nc; k++) prof_vc_copied += cp[k].size;
        }
        e->gen = g;
    }
    vc_npend = 0;
}

// Vertex / index data from the imported guest heap (renderer.m bind_guest reads g_guest_buffer the same way): the
// device-local cache above, else read in place - no per-draw copy, no index scan for the copy size. The game fences its
// CPU writes as on the Switch. Falls back to copies outside the heap or without the import; LARECOMP_VK_COPY_VERTICES=1
// forces copies.
// Frame interpolation (runtime/nvn/interp.c; renderer.m iv_geometry / tape_copy_small): vertex / index data a frame
// read in place that the game may rewrite for its next frame before an in-between runs - its per-frame pools
// (CPU_UNCACHED | GPU_UNCACHED) up to 1 MB and anything up to 64 KB (quads, on Metal drawn half-written as thin
// black lines across the screen) - is copied at the bind into chunks of their own, and a replay's same bind takes the
// copy. A chunk is kept until the last submission that bound it is done (the transient ring recycles a chunk once
// the frame's own submission is done: before its in-betweens ran). LARECOMP_INTERP_GEO_COPY=0: in place (research).
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq, serial; } IvChunk;
typedef struct { uint64_t addr, size, off; int chunk; } IvRec;
static IvChunk ivc[64];
static int nivc, iv_active = -1;
static IvRec *iv_log;
static uint32_t iv_n, iv_cap, iv_rp;
static uint64_t iv_serial = ~0ull, iv_binds, iv_missed;
static int iv_chunk_for(uint64_t size) {
    uint64_t serial = interp_frame_serial(), done = vk_completed_seq();
    if (iv_active >= 0 && ivc[iv_active].serial == serial && ivc[iv_active].used + size + 256 <= ivc[iv_active].size) return iv_active;
    for (int i = 0; i < nivc; i++)
        if (ivc[i].serial != serial && ivc[i].seq <= done && ivc[i].size >= size) {
            ivc[i].used = 0, ivc[i].serial = serial;
            return iv_active = i;
        }
    if (nivc == 64) return -1;
    IvChunk *c = &ivc[nivc];
    uint64_t want = size > (2u << 20) ? size : (2u << 20);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = want,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info) != VK_SUCCESS) return -1;
    c->ptr = info.pMappedData, c->size = want, c->used = 0, c->seq = 0, c->serial = serial;
    return iv_active = nivc++;
}
static void iv_note(uint64_t addr, uint64_t size) {  // (the frame: a copy for its in-betweens)
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_INTERP_GEO_COPY") || atoi(getenv("LARECOMP_INTERP_GEO_COPY"));
    // (the VR mode's in-betweens too: inbetween.c, a frame logged under the stereo executor)
    if (!on || !g_interp_log || g_interp_replaying || !size || size > (1u << 20) || (interp_wanted() != INTERP_ON && g_eye < 0)) return;
    extern int nvn_pool_flags_at(uint64_t addr);
    if (size > 65536 && (nvn_pool_flags_at(addr) & 0x13) != 0x12) return;  // (big and cached: a static mesh)
    if (interp_frame_serial() != iv_serial) iv_serial = interp_frame_serial(), iv_n = 0;
    int ci = iv_chunk_for(size);
    if (ci < 0) return;
    IvChunk *c = &ivc[ci];
    uint64_t o = (c->used + 255) & ~255ull;
    memcpy(c->ptr + o, (const void *)(uintptr_t)addr, size);
    c->used = o + size;
    c->seq = vk_pending_seq();
    if (iv_n == iv_cap) { iv_cap = iv_cap ? iv_cap * 2 : 1024; iv_log = realloc(iv_log, sizeof *iv_log * iv_cap); }
    iv_log[iv_n++] = (IvRec){addr, size, o, ci};
}
static bool iv_find(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {  // (a replay: the frame's copy)
    if (interp_replay_serial() != iv_serial) return false;
    for (uint32_t j = iv_rp; j < iv_n && j < iv_rp + 32; j++)
        if (iv_log[j].addr == addr && iv_log[j].size == size) {
            iv_rp = j + 1;
            IvChunk *c = &ivc[iv_log[j].chunk];
            if (c->serial != iv_serial) return false;
            c->seq = vk_pending_seq();  // (kept until this replay's submission is done)
            *buf = c->buf, *off = iv_log[j].off;
            iv_binds++;
            return true;
        }
    iv_missed++;
    return false;
}

static bool guest_direct_(int kind, uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off);
static bool guest_direct(int kind, uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {  // kind: 0 vertex, 1 index (bind_note)
    if (g_interp_replaying && addr >= HEAP_BASE && iv_find(addr, size, buf, off)) return true;
    bool r = guest_direct_(kind, addr, size, buf, off);
    if (r) iv_note(addr, size);
    return r;
}
static bool guest_direct_(int kind, uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    static int copy = -1;
    if (copy < 0) copy = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
    if (copy || addr < HEAP_BASE) return false;
    bind_note(kind, addr, size);
    if (gmir_on()) return gmir_direct(addr, size, buf, off);  // (else copied)
    if (gc_lazy) {
        uint64_t o = addr - HEAP_BASE;
        if (!size || o + size > HEAP_MAX) return false;
        int k = (int)(o >> gc_shift);
        if ((int)((o + size - 1) >> gc_shift) != k || !gmem_covers(o, size)) return false;  // (crossing chunks: copied)
        if (vcache_lookup(addr, size, buf, off)) return true;
        heap_clean(addr, size);
        *buf = gc[k].buf;
        *off = gc[k].boff + o - ((uint64_t)k << gc_shift);
        return true;
    }
    if (addr + size > HEAP_BASE + gmem_size && kernel_heap_size() != gmem_tried) { gmem_tried = kernel_heap_size(); gmem_info(); }
    if (!gmem_buf || addr + size > HEAP_BASE + gmem_size) return false;
    if (vcache_lookup(addr, size, buf, off)) return true;
    heap_clean(addr, size);  // (read in place)
    *buf = gmem_buf;
    *off = addr - HEAP_BASE;
    return true;
}

static int g_cs_n;  // (compute program table below)

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address (the old Prog / Pipe objects are leaked, so pipeline keys holding their pointers can't collide), compute
// programs, shared copies - and the heap import: its pages are replaced (re-imported on first use).
void vk_exec_reset(void) {
    memset(prog_tab, 0, sizeof prog_tab);
    memset(pipe_tab, 0, sizeof pipe_tab);
    key_gen++;  // (the key memo: the tables' answers are gone)
    ds_gen++;   // (set reuse: the heap import below is destroyed at once)
    g_cs_n = 0;
    gcopy_gen++;
    gmir_reset();
    if (gmem_buf) {
#ifdef __linux__
        bool placed = gmem_placed || gmem_lazy_heap;
        if (gmem_lazy_heap) heap_lazy_free();
        heap_unmap_placed();
#endif
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
#ifdef __linux__
        if (placed && !plat_reset_guest(HEAP_BASE, HEAP_BASE + HEAP_MAX)) FATAL("cannot restore the guest heap mapping\n");
        gmem_dmabuf = false;  // (the next boot decides again)
#endif
    }
    gmem_size = gmem_tried = 0;
    for (int k = 0; k < gc_n; k++) {  // (lazy chunks: their pages are replaced too)
        if (gc[k].buf && gc[k].mem) { vkDestroyBuffer(g_vk.dev, gc[k].buf, NULL); vkFreeMemory(g_vk.dev, gc[k].mem, NULL); }
        memset(&gc[k], 0, sizeof gc[k]);
    }
    gc_imported = 0; gc_scanned = 0; gc_imported_bytes = 0; gc_gen++;  // (gc_remembered stays: the same heap layout next boot)
    gc_remembered_heap = 0;  // (imported again at the next boot's first chunk set)
    if (gc_miss) { memset(gc_miss, 0, sizeof(uint32_t) * GC_MAX); memset(gc_miss + GC_MAX, 0xFF, sizeof(uint32_t) * GC_MAX); }
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, HEAP_MAX / VC_PAGE);
    vc_epoch++;
    snap_reset();  // (overlap: the storage copies' ring follows the heap, decided again once it is set up)
    st_defaults();
}

// Shadow (sampler*Shadow) slots need a depth view whose format can be compared (VUID-vkCmdDrawIndexed-None-06479):
// the colour dummy or a colour texture there is replaced by a 1x1 depth dummy at 1.0 (lit, textures.c). Each cause is
// logged once (LARECOMP_SHADOW_SLOT_LOG=1: every change of cause / handle, up to 200 lines), with the texture's
// address, size and format, so a run shows why the slot had nothing usable.
static void shadow_slot_check(int stage, const ShaderTexture *st_, int i, uint64_t h, uint32_t tic, const NvnTexEntry *e,
                              NvnTexture *t, VkImageView *view) {
    VkImageView dummy = vk_dummy_view(st_->type);
    if (*view && *view != dummy && t && vk_tex_depth_compare(t)) return;
    enum { HANDLE0, NO_ENTRY, FINALIZED, UNREGISTERED, MULTISAMPLE, FEEDBACK_ARRAY, VIEW_FAILED, TYPE_MISMATCH,
           DEPTH_NO_COMPARE, COLOUR, NCAUSE };
    static const char *names[NCAUSE] = {"handle 0 (nothing bound)", "handle past the texture pool", "texture finalized",
                                        "pool slot not registered", "multisample texture", "feedback snapshot as array",
                                        "view creation failed", "type mismatch", "depth format without compare support",
                                        "colour format"};
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    int why;
    if (!h) why = HANDLE0;
    else if (!e) why = NO_ENTRY;
    else if (!t) why = e->dead_format ? FINALIZED : UNREGISTERED;
    else if (*view == dummy || !*view) {
        bool fb = false;
        for (int k = 0; k < nfeedback; k++) fb |= feedback_tex[k] == e->tex;
        why = b && b->samples > 1 ? MULTISAMPLE : fb && st_->type == TEXTYPE_2D_ARRAY ? FEEDBACK_ARRAY : !*view ? VIEW_FAILED : TYPE_MISMATCH;
    } else why = b && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? DEPTH_NO_COMPARE : COLOUR;
    static int verbose = -1, nverbose;
    static bool logged[NCAUSE];
    static int last_why = -1;
    static uint64_t last_h;
    if (verbose < 0) verbose = getenv("LARECOMP_SHADOW_SLOT_LOG") != NULL;
    bool log = !logged[why] || (verbose && nverbose < 200 && (why != last_why || h != last_h));
    if (log) {
        logged[why] = true;
        if (verbose) nverbose++;
        last_why = why; last_h = h;
        if (t)
            LOG("[vk] shadow slot t%d (stage %d, type %d) f%llu fs %016llx: %s - handle %#llx tic %u, texture %#llx %ux%ux%u "
                "target %u nvn fmt %#x vk fmt %d aspect %#x samples %u: 1x1 depth dummy instead%s\n",
                i, stage, st_->type, (unsigned long long)vk_frame_counter(), (unsigned long long)g_cur_fs_hash, names[why],
                (unsigned long long)h, tic, (unsigned long long)t->addr, t->width, t->height, t->depth, t->target, t->format,
                b ? b->format : 0, b ? b->aspect : 0, b ? b->samples : 0, verbose ? "" : " (once per cause)");
        else
            LOG("[vk] shadow slot t%d (stage %d, type %d) f%llu fs %016llx: %s - handle %#llx tic %u (finalized nvn fmt %#x): "
                "1x1 depth dummy instead%s\n", i, stage, st_->type, (unsigned long long)vk_frame_counter(),
                (unsigned long long)g_cur_fs_hash, names[why], (unsigned long long)h, tic, e && e->dead_format ? e->dead_format - 1 : 0,
                verbose ? "" : " (once per cause)");
    }
    *view = vk_dummy_depth_view(st_->type);
}

static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2], float fr[2]) {
    ShaderTexture *st_ = &si->tex[i];
    int slot = ((int)st_->handle_offset - 0x20) / 8;  // 64-bit handles from offset 0x20
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    fr[0] = fr[1] = 1;
    NvnTexEntry *ent = NULL;  // (shadow slots: what the view came from)
    bool arr = stage == 1 && i < 24 && ((g_tex_amask >> i) & 1);  // (multiview: both eyes' layers as a 2D array)
    if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *e = ent = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (g_interp_log) e = ent = (NvnTexEntry *)interp_texentry(stage, i, e, sizeof *e);  // (frame interpolation: the frame's entry)
        if (e->tex) {
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. LARECOMP_VK_NO_TEX_MEMO=1 disables.
            extern uint32_t vk_view_gen;
            extern uint64_t vk_frame_counter(void);
            static int nomemo = -1;
            if (nomemo < 0) nomemo = getenv("LARECOMP_VK_NO_TEX_MEMO") != NULL;
            static struct { NvnTexture *tex; uint64_t vh, frame; uint32_t gen; uint8_t type, has_view; VkImageView view; } memo[1024];
            uint64_t vh = e->has_view ? hash_words(0, &e->view, sizeof e->view) : 0, frame = vk_frame_counter();
            uint8_t mtype = (uint8_t)(st_->type | (arr ? 0x80 : 0));
            uint32_t ms = (uint32_t)((((uintptr_t)e->tex >> 4) ^ vh ^ (uint64_t)mtype * 0x9E3779B97F4A7C15ull) & 1023);
            if (!nomemo && memo[ms].tex == e->tex && memo[ms].vh == vh && memo[ms].frame == frame && memo[ms].gen == vk_view_gen &&
                memo[ms].type == mtype && memo[ms].has_view == e->has_view) {
                view = memo[ms].view;
            } else {
                NvnTexture *rt_ = naliases ? alias_read(e->tex) : e->tex;  // (a copy alias: its source's image)
                view = arr ? vk_view_mv(rt_, &e->view, e->has_view, false) : vk_view(rt_, &e->view, e->has_view, false, st_->type);
                memo[ms].tex = e->tex; memo[ms].vh = vh; memo[ms].frame = frame; memo[ms].gen = vk_view_gen;
                memo[ms].type = mtype; memo[ms].has_view = e->has_view; memo[ms].view = view;
            }
            renderer_texture_scale(e->tex, &sc[0], &sc[1]);
            renderer_texture_fraction(e->tex, &fr[0], &fr[1]);
            wh[0] = e->tex->width; wh[1] = e->tex->height;
            for (int k = 0; k < nfeedback; k++)
                if (e->tex == feedback_tex[k] && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY)) {
                    view = arr ? feedback_view_mv[k] : feedback_view[k];
                    if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);  // (2D snapshot as array: rare)
                }
        } else if (e->dead_format) {
            nvn_dead_slot_sampled(e, tic);
        }
    }
    if (h && st.spool && tsc < (uint32_t)st.spool->count) smp = vk_sampler(&((NvnSamplerDesc *)st.spool->entries)[tsc]);
    if (arr && !view) view = vk_dummy_view(TEXTYPE_2D_ARRAY);
    if (st_->shadow && !arr)
        shadow_slot_check(stage, st_, i, h, tic, ent, ent && ent->tex ? (naliases ? alias_read(ent->tex) : ent->tex) : NULL, &view);
    if (!view) view = vk_dummy_view(st_->type);
    if (!smp) smp = vk_default_sampler(true);
    *out = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)
static float g_ao_taps;   // the AO's blurs: its scale (rscale[65].y, maxwell/translate.c ao_grid_fix; 0 otherwise)

// (set reuse) what a set holds, one entry per descriptor written, in stage_set's order (fixed per program)
typedef struct { uint32_t binding, type; uint64_t a, b, c; } SetEnt;
typedef struct SetCache { uint64_t seq; uint32_t view_gen, ds_gen; int n; VkDescriptorSet set; SetEnt e[MAX_BIND]; } SetCache;

// dyn / ndyn: the set's dynamic offsets are appended at dyn[*ndyn] (binding order, as vkCmdBindDescriptorSets takes
// them); NULL for programs without dynamic buffers (compute).
static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[RECOLOUR_TINT_FLOATS], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                 uint32_t *dyn, uint32_t *ndyn) {
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    uint32_t dbind[MAX_BIND], doff[MAX_BIND];
    int n = 0, nd = 0;
    int sg = stage == 1 ? 1 : 0;
    bool lean = cbuf_lean();
    float rs[66][4];  // ([65]: mirror mode, renderer.m) (lean: only rows 0, 1..ntex and 65 are set and read)
    if (!lean) memset(rs, 0, sizeof rs);
    rs[0][0] = rs[0][1] = 1; rs[0][2] = rs[0][3] = 0;
    if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
    rs[65][0] = g_mirror_w; rs[65][1] = g_ao_taps; rs[65][2] = g_settings.ao_quality == AO_OFF; rs[65][3] = 0;  // ([65].z: AO Off)
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            float sc[2], fr[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) {
                ii[n] = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1];
                fr[0] = tex_fr[sg][ti][0]; fr[1] = tex_fr[sg][ti][1];
            }
            else if (ti < si->ntex) texture_info(stage, si, ti, &ii[n], sc, wh, fr);
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; fr[0] = fr[1] = 1; }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
                tex_fr[sg][ti][0] = fr[0]; tex_fr[sg][ti][1] = fr[1];
            }
            w[n].pImageInfo = &ii[n];
        } else if (is_ubo(b->type) && b->binding < 17) {
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            bi[n] = b->binding != GFAST_BUFFER_INDEX ? gmem_info()
                    : gmir_on() ? (gmir_init(), (VkDescriptorBufferInfo){gmir_buf, 0, GMIR_SIZE}) : gfast_info();
            w[n].pBufferInfo = &bi[n];
        } else {
            continue;  // rscale / tint: written below, once the textures (and their scales) are known
        }
        n++;
    }
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set || !is_ubo(b->type) || (b->binding != 18 && b->binding != 19 && b->binding != GMAP_BUFFER_INDEX)) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
            uint32_t mt[(GMAP_MAX + 1) * 4];      // (copies: every stage; a dispatch's was made before, gmir_table)
            if (gmir_on() && stage != 5) gmir_table(stage, false, NULL, mt);
            bi[n] = ubo_span(vk_transient_copy(gmir_on() && stage != 5 ? mt : gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
        } else if (b->binding == 18) {
            for (int t = 0; t < si->ntex && t < 64; t++) {  // scale x, y, content part x, y
                rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; rs[1 + t][2] = tex_fr[sg][t][0]; rs[1 + t][3] = tex_fr[sg][t][1];
            }
            if (p->fold && sg) memcpy(rs[POST_ROW], post_rows(), POST_ROWS * 16);
            if (lean) bi[n] = ubo_span(rscale_dedupe(sg, (const float (*)[4])rs, p->fold && sg ? POST_ROW + POST_ROWS - 1 : si->ntex < 64 ? si->ntex : 64), sizeof rs);
            else bi[n] = ubo_span(copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256), sizeof rs);
        } else {
            float zero[RECOLOUR_TINT_FLOATS] = {0};
            bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, sizeof zero, 256), sizeof zero);
        }
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    // dynamic buffers: the offset moves to the bind (the descriptor keeps buffer and range)
    for (int i = 0; i < n; i++)
        if (w[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            int j = nd++;  // (insertion by binding: the order vkCmdBindDescriptorSets takes the offsets in)
            while (j > 0 && dbind[j - 1] > w[i].dstBinding) { dbind[j] = dbind[j - 1]; doff[j] = doff[j - 1]; j--; }
            dbind[j] = w[i].dstBinding;
            doff[j] = (uint32_t)bi[i].offset;
            bi[i].offset = 0;
        }
    if (nd) {
        if (!dyn || !ndyn) FATAL("stage_set: dynamic buffers without an offset array\n");
        memcpy(dyn + *ndyn, doff, (size_t)nd * sizeof doff[0]);
        *ndyn += (uint32_t)nd;
    }
    extern uint32_t vk_view_gen;
    SetCache *c = NULL;
    SetEnt e[MAX_BIND];
    if (p->reuse && set < 2) {  // the same contents as this program's last set of this index: bind that one again
        if (!p->scache[set]) p->scache[set] = calloc(1, sizeof *p->scache[set]);
        c = p->scache[set];
        memset(e, 0, (size_t)n * sizeof e[0]);  // (padding: compared with memcmp)
        for (int i = 0; i < n; i++) {
            e[i].binding = w[i].dstBinding;
            e[i].type = (uint32_t)w[i].descriptorType;
            if (w[i].pImageInfo) {
                e[i].a = (uint64_t)(uintptr_t)ii[i].sampler; e[i].b = (uint64_t)(uintptr_t)ii[i].imageView; e[i].c = (uint64_t)ii[i].imageLayout;
            } else {
                e[i].a = (uint64_t)(uintptr_t)bi[i].buffer; e[i].b = bi[i].offset; e[i].c = bi[i].range;
            }
        }
        if (c->set && c->seq == vk_pending_seq() && c->view_gen == vk_view_gen && c->ds_gen == ds_gen && c->n == n &&
            !memcmp(c->e, e, (size_t)n * sizeof e[0])) {
            prof_sets_reused++;
            return c->set;
        }
    }
    VkDescriptorSet ds = vk_alloc_set(layout);
    for (int i = 0; i < n; i++) w[i].dstSet = ds;
    if (n) rec_UpdateDescriptorSets((uint32_t)n, w);
    prof_sets_new++;
    if (c) {
        c->set = ds; c->seq = vk_pending_seq(); c->view_gen = vk_view_gen; c->ds_gen = ds_gen; c->n = n;
        memcpy(c->e, e, (size_t)n * sizeof e[0]);
    }
    return ds;
}

// ================================================================== compute
// (fold) a 1x1x1 compute shader's packed form: its workgroups as the lanes of 64-wide workgroups (cs_fold_glsl), one
// pipeline per grid size (the counts are specialization constants 3-5)
typedef struct CsFold { struct CsProg *cp; uint32_t g[3]; VkPipeline pipe; _Atomic int state; } CsFold;
#define CS_FOLD_MAX 4
#define CS_FOLD_LOCAL 64u
typedef struct CsProg { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; uint64_t code;
                        VkShaderModule fold_mod; CsFold fold[CS_FOLD_MAX]; int nfold; } CsProg;

// A compute shader with 1x1x1 workgroups runs one lane of each wave: on Adreno (64 / 128 lanes) and Mali the field's
// tile pass (30x17 groups) took 1 ms of an Adreno 650's 720p frame. If the workgroups can't see each other - no shared
// memory, barriers, subgroup functions or group counts - each becomes one lane of a 64-wide group: the GLSL takes its
// workgroup ID from the global index (lanes past the grid return) and its local ID is 0. Default on Adreno and Mali;
// LARECOMP_VK_CS_FOLD=1 / =0 overrides.
static bool cs_fold_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_VK_CS_FOLD");
        on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x5143 || g_vk.props.vendorID == 0x13B5;
        LOG("[vk] 1x1x1 compute workgroups packed into %u-wide ones: %s (%s)\n", CS_FOLD_LOCAL, on ? "on" : "off",
            e ? "LARECOMP_VK_CS_FOLD" : "default for this GPU");
    }
    return on;
}
static char *cs_fold_glsl(const char *src) {  // NULL: not foldable
    const char *main_ = strstr(src, "void main() {\n");
    if (!main_ || strstr(src, "shared ") || strstr(src, "barrier(") || strstr(src, "gl_NumWorkGroups") ||
        strstr(src, "gl_GlobalInvocationID") || strstr(src, "gl_Subgroup") || strstr(src, "gl_WorkGroupSize"))
        return NULL;
    for (const char *p = strstr(src, "subgroup"); p; p = strstr(p + 1, "subgroup"))
        if (p < src + 14 || strncmp(p - 14, "GL_KHR_shader_", 14)) return NULL;  // (a call, not the #extension lines)
    static const char *const from[] = {"gl_WorkGroupID", "gl_LocalInvocationIndex", "gl_LocalInvocationID"};
    static const char *const to[] = {"lg_wg", "0u", "uvec3(0u)"};
    size_t cap = strlen(src) * 2 + 1024, n = 0;
    char *o = malloc(cap);
    for (const char *p = src; *p;) {
        if (p == main_) {
            n += (size_t)sprintf(o + n, "layout(constant_id = 3) const uint LG_GX = 1u;\nlayout(constant_id = 4) const uint LG_GY = 1u;\n"
                                        "layout(constant_id = 5) const uint LG_GZ = 1u;\nvoid main() {\n"
                                        "  uint lg_i = gl_GlobalInvocationID.x;\n  if (lg_i >= LG_GX * LG_GY * LG_GZ) return;\n"
                                        "  uvec3 lg_wg = uvec3(lg_i %% LG_GX, (lg_i / LG_GX) %% LG_GY, lg_i / (LG_GX * LG_GY));\n");
            p += strlen("void main() {\n");
            continue;
        }
        int k = -1;
        for (int i = 0; i < 3 && k < 0; i++) if (!strncmp(p, from[i], strlen(from[i]))) k = i;
        if (k >= 0) { n += (size_t)sprintf(o + n, "%s", to[k]); p += strlen(from[k]); }
        else o[n++] = *p++;
        if (n + 512 > cap) { cap *= 2; o = realloc(o, cap); }
    }
    o[n] = 0;
    return o;
}
static void build_cs_fold(void *arg) {
    CsFold *f = arg;
    CsProg *cp = f->cp;
    uint32_t sv[6] = {CS_FOLD_LOCAL, 1, 1, f->g[0], f->g[1], f->g[2]};
    VkSpecializationMapEntry me[6] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4}, {4, 16, 4}, {5, 20, 4}};
    VkSpecializationInfo spec = {6, me, sizeof sv, sv};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cp->fold_mod, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    VkResult r = vk_create_compute_pipeline(&ci, &f->pipe);
    if (r != VK_SUCCESS) LOG("[compute] cs %llx: packed pipeline failed: %d\n", (unsigned long long)cp->code, r);
    atomic_store(&f->state, r == VK_SUCCESS ? 1 : 2);
}

static void build_compute(void *arg) {
    CsProg *cp = arg;
    uint64_t t0 = SDL_GetTicksNS();
    int bs = build_begin("pipeline cs", cp->code, 0);
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
    if (!spv) { atomic_store(&cp->p.state, 2); build_end(bs); return; }
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    if (!m) {
        LOG("[compute] cs %llx: shader module creation failed\n", (unsigned long long)cp->code);
        atomic_store(&cp->p.state, 2);
        build_end(bs);
        return;
    }
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, cp->local};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    SLOW_FEEDBACK(ci);
    extern bool g_shader_stats;
    extern __thread char g_stats_label[128];
    if (g_shader_stats) snprintf(g_stats_label, sizeof g_stats_label, "cs %llx", (unsigned long long)cp->code);
    VkResult r = vk_create_compute_pipeline(&ci, &cp->pipe);
    SLOW_FEEDBACK_HIT();
    atomic_fetch_add(&stat_compiles, 1);
    if (r == VK_SUCCESS && cp->local[0] == 1 && cp->local[1] == 1 && cp->local[2] == 1 && cs_fold_on()) {
        char *fg = cs_fold_glsl(cp->si->msl);  // (the packed module before the state says ready: dispatch reads it then)
        size_t fn = 0;
        uint32_t *fs = fg ? vk_glsl_to_spirv(fg, STAGE_COMPUTE, "cs fold", &fn) : NULL;
        if (fs) cp->fold_mod = vk_module(fs, fn);
        free(fs);
        free(fg);
        LOG("[compute] cs %llx: 1x1x1 workgroups %s\n", (unsigned long long)cp->code, cp->fold_mod ? "packed" : "not packed (they share state)");
    }
    atomic_store(&cp->p.state, r == VK_SUCCESS ? 1 : 2);
    build_end(bs);
    if (r != VK_SUCCESS) LOG("[compute] cs %llx: pipeline failed: %d\n", (unsigned long long)cp->code, r);
    slow_build(t0, "pipeline cs", cp->code, 0);
}

static struct CsEnt { uint64_t addr; CsProg *cp; } g_cs_tab[256];  // compute programs by code address

static uint64_t cs_content_key(uint64_t code_hash, const uint32_t local[3]) {
    uint64_t h = code_hash;
    for (int i = 0; i < 3; i++) { h ^= local[i]; h *= 0x100000001B3ull; }
    return h;
}

static bool translate_compute(CsProg *cp, const uint8_t *code, size_t max, uint64_t addr) {
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    maxwell_gmem_chunk_shift = gmem_chunk_shift();
    ShaderKey k = {0};
    k.glsl = 1;
    pthread_mutex_lock(&translate_lock);
    cp->si = maxwell_translate(code, max, STAGE_COMPUTE, &k);
    pthread_mutex_unlock(&translate_lock);
    cp->p.vi = cp->si;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)addr);
        atomic_store(&cp->p.state, 2);
        return false;
    }
    return true;
}

static CsProg *compute_program(NvnProgram *np) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    struct CsEnt *tab = g_cs_tab;
    int n = g_cs_n;
    for (int i = 0; i < n; i++)
        if (tab[i].addr == ss->code_addr) {
            shader_fp_check(&tab[i].cp->p.fp[0], ss, "cs");  // (keyed by code address: shader_prep.h)
            return tab[i].cp;
        }
    uint32_t local[3];
    for (int i = 0; i < 3; i++) {
        local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!local[i]) local[i] = 1;
    }
    if (shader_rec_recording()) {
        ShaderRec rec = {.kind = 'C', .vs = shader_stage_hash(ss), .local = {local[0], local[1], local[2]}};
        shader_rec_note(&rec);
    }
    uint64_t ch = shader_stage_hash(ss);
    CsProg *cp = ch && prep_cs_n ? PREP_GET(prep_cs, cs_content_key(ch, local)) : NULL;  // prepared before the game
    if (cp) {
        if (n < 256) { tab[n].addr = ss->code_addr; tab[n].cp = cp; g_cs_n = n + 1; }
        shader_fp_check(&cp->p.fp[0], ss, "cs");
        return cp;
    }
    shader_first_visit("compute", ch, 0, cs_content_key(ch, local));
    cp = calloc(1, sizeof *cp);
    shader_fp_check(&cp->p.fp[0], ss, "cs");  // (takes the fingerprint)
    cp->code = ss->code_addr;  // (for the build logs)
    if (n < 256) { tab[n].addr = ss->code_addr; tab[n].cp = cp; g_cs_n = n + 1; }
    memcpy(cp->local, local, sizeof local);
    if (!translate_compute(cp, (const uint8_t *)(uintptr_t)ss->code_addr, ss->const_offset ? ss->const_offset : 0x10000, ss->code_addr))
        return cp;
    save_glsl(cp->si->msl, ss->code_addr, "cs");
    run_job(build_compute, cp);
    return cp;
}

// ================================================================== shader preparation (shader_prep.h)
// Each record: translated here (one thread, the translator isn't re-entrant), compiled and built on the worker
// threads (run_job), kept in the prep_* tables for the game.
typedef struct { void (*fn)(void *); void *arg; } PrepJob;
static void prep_job_run(void *a) {
    PrepJob *j = a;
    j->fn(j->arg);
    free(j);
    prep_pending--;
}
// At most PREP_IN_FLIGHT jobs queued or running (as Metal's g_prep_slots): enough to keep every worker busy, while
// the translating thread waits for room. Unbounded, the whole list was queued within the first minutes (a record is up
// to two jobs), so the start screen's bar (records done - jobs pending) sat at 0% until the queue nearly drained, and a
// Skip left thousands of builds in the worker queue ahead of the game's own: a black screen at boot (issue #1145).
enum { PREP_IN_FLIGHT = 32 };
static void prep_job(void (*fn)(void *), void *arg) {
    while (atomic_load(&prep_pending) >= PREP_IN_FLIGHT) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); }
    PrepJob *j = malloc(sizeof *j);
    j->fn = fn, j->arg = arg;
    prep_pending++;
    run_job(prep_job_run, j);
}

static _Atomic int prep_pipe_dups;  // records whose pipeline another record already made
bool renderer_prepare_begin(void) { return g_vk.dev != VK_NULL_HANDLE; }
int renderer_prepare_pending(void) { return prep_pending; }
// (shader_prep.h) the multiview records (SR_MV / SR_MVP) can be built and are what this run's eye passes draw
bool renderer_prepare_multiview(void) { return mv_passes_on(); }
static void gpl_probe(void);
static void gpl_probe_note(Pipe *pp);
void renderer_prepare_end(void) {
    vk_pipeline_cache_save();  // (otherwise only kept at exit)
    static bool logged;        // (the counts: once per process, the background preparation runs once)
    if (!logged) {
        logged = true;
        pthread_mutex_lock(&prep_lock);
        size_t n = prep_pipes_n;
        pthread_mutex_unlock(&prep_lock);
        LOG("[vk] prepared %zu pipelines (%d records shared one, vertex input %s)\n", n, atomic_load(&prep_pipe_dups),
            g_vk.vids ? "dynamic" : "in each pipeline");
        if (g_vk.gpl_probe) gpl_probe();
    }
}

typedef struct { Pipe *pp; ShaderRec r; } PrepPipe;
static void prep_pipeline(void *arg) {
    PrepPipe *a = arg;
    Prog *pr = a->pp->k.prog;
    // its program's compile was queued before (the queue is first in, first out): wait for it to finish
    while (atomic_load(&pr->state) == 0) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); }
    if (atomic_load(&pr->state) != 1) { atomic_store(&a->pp->state, 2); free(a); return; }
    const ShaderRec *r = &a->r;
    // the pass's attachment formats as begin_pass makes them for these targets
    VkFormat color[8] = {0}, depth = VK_FORMAT_UNDEFINED, stencil = VK_FORMAT_UNDEFINED;
    uint32_t ncolor = r->ncolor;
    for (uint32_t i = 0; i < ncolor && i < 8; i++) {
        if (!r->color[i]) continue;
        VkFormat b = vk_image_format(r->color[i], NULL);
        color[i] = r->cview[i] && vk_format(r->color[i]) == b ? vk_format(r->cview[i]) : b;
    }
    while (ncolor && !r->color[ncolor - 1]) ncolor--;
    if (r->depth && renderer_format_is_depth(r->depth)) {
        VkImageAspectFlags asp;
        VkFormat b = vk_image_format(r->depth, &asp);
        if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) depth = b;
        if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) stencil = b;
    }
    const PipeIn in = {r->attrib, r->nattrib, r->stream, r->nstream, r->color, r->channel_mask, r->blend_on, r->blend,
                       r->a2c, r->topo, r->poly_fill, (r->flags & SR_DEPTH_CLAMP) != 0};
    pipe_key_fill(&a->pp->k, pr, &in, color, ncolor, depth, stencil, r->samples ? r->samples : 1, NULL);
    a->pp->k.view_mask = (r->flags & SR_MV) ? 3 : 0;
    uint64_t ph = hash_words(0xcbf29ce484222325ull, &a->pp->k, sizeof a->pp->k);
    if (!ph) ph = 1;
    // Another record makes the same pipeline (with dynamic vertex input: every record differing only in its vertex
    // layout): built once. Claimed before the build, so records on other worker threads at the same time see it too
    // (the game skips a draw whose prepared pipeline is still building or failed, as with one it builds itself).
    pthread_mutex_lock(&prep_lock);
    bool dup = prep_get(prep_pipes, prep_pipes_cap, ph) != NULL;
    if (!dup) prep_put(&prep_pipes, &prep_pipes_cap, &prep_pipes_n, ph, a->pp);
    pthread_mutex_unlock(&prep_lock);
    if (dup) { atomic_fetch_add(&prep_pipe_dups, 1); free(a->pp); free(a); return; }
    build_pipeline(a->pp);
    if (g_vk.gpl_probe) gpl_probe_note(a->pp);
    free(a);
}

bool renderer_prepare(const ShaderRec *r, const ShaderBlob *vsb, const ShaderBlob *fsb) {
    if (r->kind == 'C') {
        uint64_t ck = cs_content_key(r->vs, r->local);
        if (PREP_GET(prep_cs, ck)) return true;
        CsProg *cp = calloc(1, sizeof *cp);
        cp->code = r->vs;  // (prepared: its content hash, for the build logs)
        memcpy(cp->local, r->local, sizeof cp->local);
        if (!translate_compute(cp, vsb->code, vsb->const_offset ? vsb->const_offset : 0x10000, 0)) return false;
        PREP_PUT(prep_cs, ck, cp);
        prep_job(build_compute, cp);
        return true;
    }
    // the keys the draw path makes for this state (draw_)
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = (r->flags & SR_FLIP_Y) != 0;
    vkey.depth_minus_one = (r->flags & SR_DEPTH_MINUS_ONE) != 0;
    vkey.flip_x = fkey.flip_x = (r->flags & SR_FLIP_X) != 0;
    if (r->flags & SR_MVP) {  // (a multiview program, mv_program)
        if (!g_vk.multiview) return false;
        vkey.mv = r->mv_cb[0], fkey.mv = r->mv_cb[1];
        for (int b = 0; b < 3; b++) vkey.tex_amask[b] = fkey.tex_amask[b] = (uint8_t)(r->mv_amask >> (b * 8));
    }
    if ((r->flags & SR_MV) && !g_vk.multiview) return false;
    for (int i = 0; i < r->nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(r->attrib[i] & 0xFF);
    for (int i = 0; i < r->ncolor && i < 8; i++) if (r->color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(r->color[i]);
    uint64_t ck = prog_content_key(r->vs, r->fs, &vkey, &fkey);
    Prog *p = PREP_GET(prep_progs, ck);
    if (!p) {
        p = calloc(1, sizeof *p);
        p->code[0] = (uintptr_t)vsb->code;
        p->code[1] = (uintptr_t)fsb->code;
        p->cmax[0] = vsb->const_offset ? vsb->const_offset : 0x10000;
        p->cmax[1] = fsb->const_offset ? fsb->const_offset : 0x10000;
        p->csize[0] = vsb->const_size, p->csize[1] = fsb->const_size;
        p->vkey = vkey;
        p->fkey = fkey;
        p->prep_vh = r->vs, p->prep_fh = r->fs;
        p->fs_rt_hash = hmix(1469598103934665603ull, (const void *)(uintptr_t)(p->code[1] + 0x30), 0x200);
        bool ok = translate_program_now(p);
        if (ok) {  // (LARECOMP_SAVE_MSL: named by the profile's fragment hash, prepared programs having no addresses)
            save_glsl(p->vi->msl, p->fs_rt_hash, "pvs");
            save_glsl(p->fi->msl, p->fs_rt_hash, "pfs");
        }
        p->code[0] = p->code[1] = 0;  // (the game files' copies are gone after this call)
        PREP_PUT(prep_progs, ck, p);  // (failed ones too: the game then skips them as it would its own)
        if (!ok) return false;
        prep_job(compile_program, p);
    }
    if (atomic_load(&p->state) == 2) return false;
    PrepPipe *a = calloc(1, sizeof *a);
    a->pp = calloc(1, sizeof *a->pp);
    a->pp->k.prog = p;
    a->r = *r;
    prep_job(prep_pipeline, a);
    return true;
}

// ================================================================== graphics pipeline library probe (measurement only)
// LARECOMP_VK_GPL_PROBE=1 (or =<N>): after shader preparation, the first N prepared pipelines (20; in the order the
// list's records built them) are built again three ways and timed, on the preparing thread, one at a time:
//   full:      one vkCreateGraphicsPipelines, as the game builds them;
//   libraries: the four VK_EXT_graphics_pipeline_library parts (vertex input, pre-rasterization with the vertex shader,
//              fragment shader, fragment output) plus a fast link (no link-time optimization);
//   optimized: the same parts linked again with link-time optimization (what would replace a fast-linked pipeline).
// Every build is cold: no pipeline cache, and a specialization constant no shader reads (a new value per build and
// run) makes each one new to the driver's own caches. The results are destroyed; only [gpl] log lines remain.
// Nothing else uses the extension: the device enables it only with this variable set (device.c).
#ifdef VK_EXT_graphics_pipeline_library
#define GPL_PROBE_MAX 256
static Pipe *gpl_sample[GPL_PROBE_MAX];
static int gpl_nsample;
static void gpl_probe_note(Pipe *pp) {
    if (atomic_load(&pp->state) != 1) return;
    pthread_mutex_lock(&prep_lock);
    if (gpl_nsample < GPL_PROBE_MAX) gpl_sample[gpl_nsample++] = pp;
    pthread_mutex_unlock(&prep_lock);
}

static double gpl_ms_since(uint64_t t0) { return (double)(SDL_GetTicksNS() - t0) / 1e6; }

// One pipeline: [0] full, [1] vertex input, [2] pre-rasterization, [3] fragment shader, [4] fragment output, [5] fast
// link, [6] optimized link (ms). false: a build failed (logged).
static bool gpl_probe_one(const PipeKey *k, uint32_t nonce, double t[7]) {
    PipeCI c;
    pipe_ci_fill(&c, k);
    VkSpecializationMapEntry me = {0x7fff, 0, 4};  // (no shader declares this id: it only makes the build unique)
    VkSpecializationInfo spec = {1, &me, 4, &nonce};
    c.stages[0].pSpecializationInfo = c.stages[1].pSpecializationInfo = &spec;
    VkPipeline full = VK_NULL_HANDLE, lib[4] = {0}, fast = VK_NULL_HANDLE, opt = VK_NULL_HANDLE;
    const char *fail = NULL;
    VkResult r;
    uint64_t t0 = SDL_GetTicksNS();
    r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &c.pi, NULL, &full);
    t[0] = gpl_ms_since(t0);
    if (r != VK_SUCCESS) { fail = "full"; goto out; }
    nonce ^= 0x80000000u;  // (the libraries: new to the caches too, not the full pipeline's shaders again)
    static const VkGraphicsPipelineLibraryFlagsEXT part[4] = {
        VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT};
    static const char *part_name[4] = {"vertex input", "pre-rasterization", "fragment shader", "fragment output"};
    for (int i = 0; i < 4; i++) {
        VkGraphicsPipelineLibraryCreateInfoEXT li = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
                                                     .pNext = &c.ri, .flags = part[i]};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li,
            .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT,
            .pDynamicState = &c.dy, .layout = c.pi.layout};
        switch (i) {
        case 0: pi.pVertexInputState = c.pi.pVertexInputState; pi.pInputAssemblyState = &c.ia; break;
        case 1: pi.stageCount = 1; pi.pStages = &c.stages[0]; pi.pViewportState = &c.vs; pi.pRasterizationState = &c.rs; break;
        case 2: pi.stageCount = 1; pi.pStages = &c.stages[1]; pi.pDepthStencilState = &c.ds; pi.pMultisampleState = &c.ms; break;
        case 3: pi.pColorBlendState = &c.cb; pi.pMultisampleState = &c.ms; break;
        }
        t0 = SDL_GetTicksNS();
        r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, &lib[i]);
        t[1 + i] = gpl_ms_since(t0);
        if (r != VK_SUCCESS) { fail = part_name[i]; goto out; }
    }
    for (int o = 0; o < 2; o++) {
        VkPipelineLibraryCreateInfoKHR li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = 4,
                                             .pLibraries = lib};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li,
            .flags = o ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : 0, .layout = c.pi.layout};
        t0 = SDL_GetTicksNS();
        r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, o ? &opt : &fast);
        t[5 + o] = gpl_ms_since(t0);
        if (r != VK_SUCCESS) { fail = o ? "optimized link" : "fast link"; goto out; }
    }
out:
    if (fail) LOG("[gpl] probe: %s build failed (%d)\n", fail, r);
    VkPipeline all[7] = {full, lib[0], lib[1], lib[2], lib[3], fast, opt};
    for (int i = 0; i < 7; i++) if (all[i]) vkDestroyPipeline(g_vk.dev, all[i], NULL);
    return !fail;
}

static void gpl_probe(void) {
    const char *e = getenv("LARECOMP_VK_GPL_PROBE");
    int want = e && atoi(e) > 1 ? atoi(e) : 20;
    if (want > GPL_PROBE_MAX) want = GPL_PROBE_MAX;
    pthread_mutex_lock(&prep_lock);
    int n = gpl_nsample < want ? gpl_nsample : want;
    pthread_mutex_unlock(&prep_lock);
    if (!n) { LOG("[gpl] probe: no prepared pipelines to measure\n"); return; }
    LOG("[gpl] probe: building %d prepared pipelines three ways (cold, one at a time; vertex input %s)\n", n,
        g_vk.vids ? "dynamic" : "in each pipeline");
    double sum[7] = {0}, mx[7] = {0};
    int ok = 0;
    uint32_t nonce = (uint32_t)SDL_GetTicksNS() & 0x7fffffffu;
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < n; i++) {
        const PipeKey *k = &gpl_sample[i]->k;
        double t[7] = {0};
        if (!gpl_probe_one(k, nonce + (uint32_t)i, t)) continue;
        ok++;
        for (int j = 0; j < 7; j++) { sum[j] += t[j]; if (t[j] > mx[j]) mx[j] = t[j]; }
        LOG("[gpl] %2d vs/fs %016llx %016llx: full %.1f ms; libraries %.1f + %.1f + %.1f + %.1f ms, fast link %.2f ms; "
            "optimized link %.1f ms\n", i, (unsigned long long)k->prog->prep_vh, (unsigned long long)k->prog->prep_fh,
            t[0], t[1], t[2], t[3], t[4], t[5], t[6]);
    }
    if (!ok) { LOG("[gpl] probe: every build failed\n"); return; }
    double libs = sum[1] + sum[2] + sum[3] + sum[4];
    LOG("[gpl] probe summary, %d pipelines (%.0f ms in all): full %.0f ms (avg %.1f, max %.1f); "
        "libraries %.0f ms (vertex input %.1f, pre-rasterization %.0f, fragment shader %.0f, fragment output %.1f) "
        "+ fast link %.1f ms (avg %.2f, max %.2f); optimized link %.0f ms (avg %.1f, max %.1f)\n",
        ok, gpl_ms_since(t0), sum[0], sum[0] / ok, mx[0], libs, sum[1], sum[2], sum[3], sum[4], sum[5], sum[5] / ok, mx[5],
        sum[6], sum[6] / ok, mx[6]);
}
#else
static void gpl_probe_note(Pipe *pp) { (void)pp; }
static void gpl_probe(void) {}
#endif

static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    snap_reason = "compute"; snapshots_invalidate(NULL);
    if (!st.program || !gx || !gy || !gz) return;
    CsProg *cp = compute_program(st.program);
    if (!cp || atomic_load(&cp->p.state) != 1) { SKIP_CS(!cp ? SK_NO_STAGES : atomic_load(&cp->p.state) == 2 ? SK_CS_FAILED : SK_CS_BUILDING); return; }
    {   // LARECOMP_SKIP_CS=<code address hex> (debug): skip that compute shader's dispatches, to see what it does
        static uint64_t skip = ~0ull;
        if (skip == ~0ull) { const char *e = getenv("LARECOMP_SKIP_CS"); skip = e ? strtoull(e, NULL, 16) : 0; }
        if (skip && st.program->stages[5].code_addr == skip) { SKIP_CS(SK_DEBUG_SKIP); return; }
    }
    if (cp->si->uses_gmem && getenv("LARECOMP_LOG_CS_SBUF")) {  // (debug) the storage buffers bound to gmem dispatches
        static uint64_t seen_cs[16];
        static int seen_n[16];
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        seen_cs[k] = st.program->stages[5].code_addr;
        if (seen_n[k]++ < 24) {
            LOG("[cs] %llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" sb%d %llx+%llx", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG("\n");
        }
    }
    st_cs_stores = cp->si->uses_gmem_store;
    for (int i = 0; i < cp->si->ntex && npclr; i++) pclr_flush_tex(shader_texture_object(5, &cp->si->tex[i]));  // (CLEAR_DEFER)
    for (int i = 0; i < cp->si->ntex && lazy.n; i++) lazy_read(shader_texture_object(5, &cp->si->tex[i]));
    for (int i = 0; i < cp->si->ntex; i++) post_read(shader_texture_object(5, &cp->si->tex[i]), false);
    ring_split();  // (before anything of this dispatch is recorded)
    snap_apply(5, 0xFFFF);  // (overlap) every bound slot: the probe / copy decision per range, before gfast and the sets read the table
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx gmem %d", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2],
            (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    nfeedback = 0;
    if (ct_on()) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %s%p/%#x", cp->si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
    if (pl_any()) {
        NvnTexture *pt[32];
        bool im[32];
        int np = 0;
        for (int i = 0; i < cp->si->ntex && np < 32; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) im[np] = cp->si->tex[i].is_image, pt[np++] = t;
        }
        pl_dispatch(st.program->stages[5].code_addr, gx, gy, gz, np, pt, im);
    }
    if (cp->si->uses_gmem_map && gmir_on()) gmir_table(5, cp->si->uses_gmem_store, cb, gmap_tab);
    else if (cp->si->uses_gmem_map) gfast_prepare(cb);
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, NULL, NULL);
    CsFold *fold = NULL;  // (cs_fold_on) this grid's packed pipeline, once built
    if (cp->fold_mod) {
        for (int i = 0; i < cp->nfold && !fold; i++)
            if (cp->fold[i].g[0] == gx && cp->fold[i].g[1] == gy && cp->fold[i].g[2] == gz) fold = &cp->fold[i];
        if (!fold && cp->nfold < CS_FOLD_MAX) {
            fold = &cp->fold[cp->nfold++];
            fold->cp = cp; fold->g[0] = gx; fold->g[1] = gy; fold->g[2] = gz;
            run_job(build_cs_fold, fold);
        }
        if (fold && atomic_load(&fold->state) != 1) fold = NULL;  // (building, or failed: the plain pipeline)
    }
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, fold ? fold->pipe : cp->pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    if (gc_shift && cp->si->uses_gmem) gmem_chunk_bind(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, GMEM_CHUNK_SET(STAGE_COMPUTE), 1u << STAGE_COMPUTE);
    if (fold) rec_CmdDispatch(cb, (gx * gy * gz + CS_FOLD_LOCAL - 1) / CS_FOLD_LOCAL, 1, 1);
    else rec_CmdDispatch(cb, gx, gy, gz);
    if (cp->si->uses_gmem_map && cp->si->uses_gmem_store) {
        if (gmir_on()) gmir_after_dispatch(cb);  // (its slots: readbacks; what follows reads the slots)
        else gfast_finish(cb);
    }
    if (cp->si->uses_gmem_store) vc_mark_sbufs(5);
    stat_dispatches++;
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

// A draw into the game's shadow map: depth clamped, not clipped at the light's near plane (output_scale_shadow_clamp)
static bool shadow_clamp(void) {
    NvnTexture *d = st.rt.depth;
    return d && output_scale_is_shadow_map(d->target, d->samples, d->width, d->height, d->format, (d->flags & 8) != 0) &&
           output_scale_shadow_clamp();
}

// The draw's state as a variant record (shader_prep.h; as renderer.m: both backends record the same lines)
static void rec_from_state(ShaderRec *r, bool flip_x, uint32_t mode) {
    memset(r, 0, sizeof *r);
    r->kind = 'G';
    r->vs = shader_stage_hash(&st.program->stages[0]);
    r->fs = shader_stage_hash(&st.program->stages[1]);
    r->flags = (nvn_window_origin() == 0 ? SR_FLIP_Y : 0) | (nvn_depth_mode() == 0 ? SR_DEPTH_MINUS_ONE : 0) | (flip_x ? SR_FLIP_X : 0) |
               (pass_view_mask ? SR_MV : 0) | (g_mvp ? SR_MVP : 0) | (shadow_clamp() ? SR_DEPTH_CLAMP : 0);
    r->mv_amask = g_mvp ? g_tex_amask : 0;
    r->mv_cb[0] = g_mvp ? (uint8_t)(g_mv_bits[0] >> 3) : 0, r->mv_cb[1] = g_mvp ? (uint8_t)(g_mv_bits[1] >> 3) : 0;
    r->nattrib = (uint8_t)(st.nattrib < 16 ? st.nattrib : 16);
    memcpy(r->attrib, st.attrib, sizeof r->attrib[0] * r->nattrib);
    r->nstream = (uint8_t)(st.nstream < 16 ? st.nstream : 16);
    memcpy(r->stream, st.stream, sizeof r->stream[0] * r->nstream);
    r->ncolor = (uint8_t)(st.rt.ncolor < 8 ? st.rt.ncolor : 8);
    r->samples = 1;
    for (int i = 0; i < r->ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        if (!t) continue;
        r->color[i] = t->format;
        if (st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4)) r->cview[i] = st.rt.cview[i].format;
        if (t->samples > 1) r->samples = t->samples;
        r->channel_mask |= st.channel_mask & (0xFu << (i * 4));
        if (((st.color_state[0] >> i) & 1) && !rt_kind(t->format)) {
            r->blend_on |= (uint8_t)(1u << i);
            memcpy(r->blend[i], st.blend[i], 8);
        }
    }
    if (st.rt.depth) {
        r->depth = st.rt.depth->format;
        if (!r->ncolor && st.rt.depth->samples > 1) r->samples = st.rt.depth->samples;
    }
    r->a2c = st.ms[0xC] != 0;
    r->topo = shader_topo_class(mode);
    r->poly_fill = st.poly[2] != 1;
}

// LARECOMP_PREP_CHECK=1 (diagnostics): a pipeline the game builds although its shaders were prepared - logs the
// fields its key differs in from the closest prepared pipeline of the same shaders (and the draw's variant record)
static bool prep_check_on(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_PREP_CHECK") && atoi(getenv("LARECOMP_PREP_CHECK"));
    return v;
}

// Fields of two pipeline keys that differ: their number, and (out) "field: prepared / draw" for each
static int pk_diff(const PipeKey *a, const PipeKey *b, char *out, size_t n) {
    int d = 0;
    size_t o = 0;
    if (out && n) out[0] = 0;
#define PKD(cond, ...) do { if (cond) { d++; if (out && o < n) o += (size_t)snprintf(out + o, n - o, __VA_ARGS__); } } while (0)
    PKD(a->prog != b->prog, " program %p/%p (ready %d/%d);", (void *)a->prog, (void *)b->prog, a->prog ? (int)a->prog->state : -1,
        b->prog ? (int)b->prog->state : -1);
    PKD(a->ncolor != b->ncolor, " ncolor %u/%u;", a->ncolor, b->ncolor);
    for (int i = 0; i < 8; i++) PKD(a->color[i] != b->color[i], " color%d %d/%d;", i, a->color[i], b->color[i]);
    PKD(a->depth != b->depth, " depth %d/%d;", a->depth, b->depth);
    PKD(a->stencil != b->stencil, " stencil %d/%d;", a->stencil, b->stencil);
    PKD(a->samples != b->samples, " samples %u/%u;", a->samples, b->samples);
    PKD(a->attr_mask != b->attr_mask, " attr_mask %#x/%#x;", a->attr_mask, b->attr_mask);
    for (int i = 0; i < 32; i++) {
        PKD(a->attr_fmt[i] != b->attr_fmt[i], " attr%d fmt %u/%u;", i, a->attr_fmt[i], b->attr_fmt[i]);
        PKD(a->attr_off[i] != b->attr_off[i], " attr%d off %u/%u;", i, a->attr_off[i], b->attr_off[i]);
        PKD(a->attr_bind[i] != b->attr_bind[i], " attr%d bind %u/%u;", i, a->attr_bind[i], b->attr_bind[i]);
    }
    PKD(a->used_streams != b->used_streams, " streams %#x/%#x;", a->used_streams, b->used_streams);
    for (int s = 0; s < 17; s++) {
        PKD(a->stride[s] != b->stride[s], " stride%d %u/%u;", s, a->stride[s], b->stride[s]);
        PKD(a->divisor[s] != b->divisor[s], " divisor%d %u/%u;", s, a->divisor[s], b->divisor[s]);
    }
    for (int i = 0; i < 8; i++) {
        PKD(memcmp(a->blend[i], b->blend[i], 8), " blend%d differs;", i);
        PKD(a->write_mask[i] != b->write_mask[i], " write_mask%d %#x/%#x;", i, a->write_mask[i], b->write_mask[i]);
    }
    PKD(a->blend_on != b->blend_on, " blend_on %#x/%#x;", a->blend_on, b->blend_on);
    PKD(a->a2c != b->a2c, " a2c %u/%u;", a->a2c, b->a2c);
    PKD(a->topo_class != b->topo_class, " topo %u/%u;", a->topo_class, b->topo_class);
    PKD(a->poly_fill != b->poly_fill, " fill %u/%u;", a->poly_fill, b->poly_fill);
    PKD(a->depth_clamp != b->depth_clamp, " clamp %u/%u;", a->depth_clamp, b->depth_clamp);
    if (!d && memcmp(a, b, sizeof *a)) {  // (no field differs: other bytes - padding)
        const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
        for (size_t i = 0; i < sizeof *a; i++) PKD(x[i] != y[i], " byte %zu %02x/%02x;", i, x[i], y[i]);
    }
#undef PKD
    return d;
}

static void prep_check(const PipeKey *k, uint64_t vh, uint64_t fh, const ShaderRec *rec) {
    char line[2048], diff[2048] = "";
    shader_rec_format(rec, line, sizeof line);
    int nprep = 0, best_d = 1 << 30, progs = 0;
    pthread_mutex_lock(&prep_lock);
    for (size_t i = 0; i < prep_progs_cap; i++) {
        Prog *q = prep_progs[i].obj;
        if (prep_progs[i].key && q && q->prep_vh == vh && q->prep_fh == fh) progs++;
    }
    const Pipe *best = NULL;
    for (size_t i = 0; i < prep_pipes_cap; i++) {
        const Pipe *p = prep_pipes[i].obj;
        if (!prep_pipes[i].key || !p || p->k.prog->prep_vh != vh || p->k.prog->prep_fh != fh) continue;
        nprep++;
        int d = pk_diff(&p->k, k, NULL, 0);
        if (d < best_d) best_d = d, best = p;
    }
    if (best) pk_diff(&best->k, k, diff, sizeof diff);
    pthread_mutex_unlock(&prep_lock);
    LOG("[prepcheck] %016llx %016llx: program %s (%d prepared with these shaders), %d prepared pipelines, closest "
        "differs (prepared/draw) in:%s\n[prepcheck]   draw: %s\n", (unsigned long long)vh, (unsigned long long)fh,
        k->prog->prep_vh ? "prepared" : "not prepared", progs, nprep, best ? diff : " (none)", line);
}

// ------------------------------------------------------------------ weather (runtime/nvn/weather.h; the pass:
// weather_vk.c). As renderer.m: the scene's draws give the camera and the depth they draw into (wx_*), and right after
// the scene composite into the window image the weather goes on it
static bool wx_composite, wx_mirror, wx_dm1;
static bool pause_backdrop;  // (draw_: the pause screen's blurred scene, runtime/hle/pause_fill.c)
static NvnTexture *wx_depth;
static uint64_t wx_depth_frame;
static float wx_zn, wx_zf;
static void weather_encode(void);

extern uint64_t renderer_exec_frame(void);
bool vk_weather_probes(float out[WEATHER_PROBES]);  // weather_vk.c
void vk_weather_pass(VkImageView color, VkFormat fmt, uint32_t w, uint32_t h, VkImageView depth, const WeatherFrame *wf,
                     int parts, bool dbg);

// right after the scene composite (its pass still open): renderer.m's weather_encode, the same checks and frame
static void weather_encode(void) {
    pclr_flush_all();  // (LARECOMP_VR_CLEAR_DEFER: its passes read the scene's targets directly)
    static long off = -1;  // (LARECOMP_WEATHER_SKIP=1: the weather computed but not drawn)
    if (off < 0) off = getenv("LARECOMP_WEATHER_SKIP") ? atol(getenv("LARECOMP_WEATHER_SKIP")) : 0;
    uint64_t frame = renderer_exec_frame();
    weather_cycle_scene();  // (the weather cycle's clock runs while the game draws its scene)
    NvnTexture *win = st.rt.ncolor ? st.rt.color[0] : NULL, *dep = wx_depth;
    extern bool mirror_scene_size(uint32_t sw, uint32_t sh, uint32_t w, uint32_t h);
    int why = off ? 1 : !win ? 2 : !dep ? 3 : wx_depth_frame != frame ? 4 : fabsf(wx_zf - wx_zn) < 1e-6f ? 5 :
              !mirror_scene_size(dep->width, dep->height, win->width, win->height) ? 6 : 0;
    static int wlog = -1, wlast = -1;  // LARECOMP_LOG_WEATHER=1 (test): why the renderer skips the weather, as that changes
    if (wlog < 0) wlog = getenv("LARECOMP_LOG_WEATHER") != NULL;
    if (wlog && why != wlast)
        LOG("[weather] frame %llu renderer: %s (depth %ux%u window %ux%u)\n", (unsigned long long)frame,
            (const char *const[]){"ok", "skip", "no window", "no depth", "depth from another frame", "depth range", "depth size"}[why],
            dep ? dep->width : 0, dep ? dep->height : 0, win ? win->width : 0, win ? win->height : 0);
    wlast = why;
    if (why) return;
    float wsx, wsy, dsx, dsy;
    renderer_texture_scale(win, &wsx, &wsy);
    renderer_texture_scale(dep, &dsx, &dsy);
    TexBackend *cb_ = vk_tex(win, true), *db = vk_tex(dep, true);
    VkImageView cv = vk_view(win, &st.rt.cview[0], st.rt.has_cview[0], true, TEXTYPE_2D);
    VkImageView dv = vk_view(dep, NULL, false, false, TEXTYPE_2D);
    VkFormat cf = pass_color[0];  // (the composite's pass is the open one)
    if (!cb_ || !db || !cv || !dv || cf == VK_FORMAT_UNDEFINED) return;
    WeatherFrame wf;
    memset(&wf, 0, sizeof wf);
    int cw = (int)lroundf(win->width * wsx), ch = (int)lroundf(win->height * wsy);
    if (cw > (int)cb_->width) cw = (int)cb_->width;
    if (ch > (int)cb_->height) ch = (int)cb_->height;
    wf.screen[0] = (float)cw, wf.screen[1] = (float)ch;
    wf.screen[2] = fminf((float)lroundf(dep->width * dsx), (float)db->width);
    wf.screen[3] = fminf((float)lroundf(dep->height * dsy), (float)db->height);
    wf.flags[0] = nvn_window_origin() == 0, wf.flags[1] = wx_dm1;
    wf.flags[2] = wx_mirror;  // (the composite was drawn mirrored: mirror_draw)
    wf.zr[0] = wx_zn, wf.zr[1] = wx_zf - wx_zn;
    static uint64_t probe_frame;  // (the scene depth at the probe points, as last frame's particle draw wrote it)
    float pd[WEATHER_PROBES];
    bool have = probe_frame && frame - probe_frame < 4 && vk_weather_probes(pd);
    if (!weather_frame(&wf, frame, have ? pd : NULL)) return;
    static int dbg = -1;  // LARECOMP_WEATHER_DEBUG (test): 1 opaque red particles, 2 red poles standing on the ground
    if (dbg < 0) dbg = getenv("LARECOMP_WEATHER_DEBUG") ? atoi(getenv("LARECOMP_WEATHER_DEBUG")) : 0;
    if (dbg) {
        wf.color[0] = 1, wf.color[1] = wf.color[2] = 0, wf.color[3] = 1, wf.shape[1] = 4;
        if (dbg == 2) wf.flags[3] = 3, wf.count = 400, wf.splashes = 0;
    }
    static int parts = -1;  // LARECOMP_WEATHER_PARTS=<mask> (test): renderer.m's
    if (parts < 0) parts = getenv("LARECOMP_WEATHER_PARTS") ? atoi(getenv("LARECOMP_WEATHER_PARTS")) : 63;
    vk_end_pass();
    st.rt_dirty = true;  // (the game's next draw opens its pass again)
    ss_forget();         // (the weather's pass set its own pipeline and dynamic state)
    vk_weather_pass(cv, cf, (uint32_t)cw, (uint32_t)ch, dv, &wf, parts, dbg != 0);
    probe_frame = frame;
}

// ------------------------------------------------------------------ the snow on the ground (runtime/nvn/weather.h;
// the passes: snow_vk.c). As renderer.m's snow_cover_check: while there is snow the scene's opaque draws write stencil
// marks (sc_mark, sc_tree: draw_'s depth / stencil state), and the cover goes on right before the colour pass's first
// blended draw (or the next pass, if none)
static NvnTexture *sc_color, *sc_depth;  // the scene pass's targets this frame (while its opaque things are drawn)
static float sc_vp[16], sc_zn, sc_zf;
static bool sc_dm1;
static NvnTexture *sc_shmap;  // the game's shadow map this frame and its light (renderer.m: the cover's shadows)
static float sc_lvp[16], sc_lzn, sc_lzf;
static bool sc_ldm1;
static uint64_t sc_lframe = ~0ull;
static int sc_tree;  // this draw: a tree shaken bare, its slot 1..6 (stencil bits 1-3), 7 a face tree, 0: none
static int sc_mark;  // this draw: 0 as the game has it, 1 the level's model, 2 anything else, 3 grass and bushes,
                     // 4 a character
static uint64_t sc_frame = ~0ull, sc_done = ~0ull;
static uint32_t wx_scene_w, wx_scene_h;  // (the scene image the composite read: the scene pass's target size)
bool vk_snow_pass(VkImage color_img, VkImageView color, VkFormat fmt, uint32_t cw, uint32_t ch, VkImageView depth,
                  VkImageView stencil, VkImageView shadow, SnowFrame *sf);  // snow_vk.c

static int tex_class(NvnTexture *t) {  // (recolour.c's class of a texture the draw samples; 0: none)
    const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
    return b && b->tp > 0 ? recolour_class_of(b->tp - 1) : 0;
}

static void snow_cover_encode(void) {
    pclr_flush_all();  // (LARECOMP_VR_CLEAR_DEFER: its passes read the scene's targets directly)
    static long off = -1;  // (LARECOMP_SNOW_SKIP=1: the cover not drawn)
    if (off < 0) off = getenv("LARECOMP_SNOW_SKIP") ? atol(getenv("LARECOMP_SNOW_SKIP")) : 0;
    SnowFrame sf;
    memset(&sf, 0, sizeof sf);
    if (off || !sc_color || !sc_depth || fabsf(sc_zf - sc_zn) < 1e-6f || !weather_snow_cover(&sf, sc_vp)) return;
    float sx, sy, dsx, dsy;
    renderer_texture_scale(sc_color, &sx, &sy);
    renderer_texture_scale(sc_depth, &dsx, &dsy);
    TexBackend *cb_ = vk_tex(sc_color, true), *db = vk_tex(sc_depth, true);
    bool ok = cb_ && db && cb_->samples == 1 && db->samples == 1 && (db->aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
    VkImageView cv = ok ? vk_view(sc_color, NULL, false, true, TEXTYPE_2D) : VK_NULL_HANDLE;
    VkImageView dv = ok ? vk_view(sc_depth, NULL, false, false, TEXTYPE_2D) : VK_NULL_HANDLE;
    VkImageView sv = ok ? vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, 0, 1, (VkComponentMapping){0},
                                        VK_IMAGE_ASPECT_STENCIL_BIT) : VK_NULL_HANDLE;
    static int nlog;  // LARECOMP_LOG_SNOW: why the cover isn't drawn (first few)
    if ((!cv || !dv || !sv) && nlog++ < 5 && getenv("LARECOMP_LOG_SNOW"))
        LOG("[snow] no cover: colour %p depth %p stencil %p\n", (void *)cv, (void *)dv, (void *)sv);
    if (!cv || !dv || !sv) return;
    int cw = (int)lroundf(sc_color->width * sx), ch = (int)lroundf(sc_color->height * sy);
    if (cw > (int)cb_->width) cw = (int)cb_->width;
    if (ch > (int)cb_->height) ch = (int)cb_->height;
    sf.screen[0] = (float)cw, sf.screen[1] = (float)ch;
    sf.screen[2] = fminf((float)lroundf(sc_depth->width * dsx), (float)db->width);
    sf.screen[3] = fminf((float)lroundf(sc_depth->height * dsy), (float)db->height);
    sf.flags[0] = nvn_window_origin() == 0, sf.flags[1] = sc_dm1;
    sf.zr[0] = sc_zn, sf.zr[1] = sc_zf - sc_zn;
    // the game's shadow map, drawn earlier this frame (none with Shadows Off: the cover keeps the picture's light).
    // LARECOMP_SNOW_SHADOWS=0 (A/B tests): not read, the cover as before
    static int shadows = -1;
    if (shadows < 0) shadows = !getenv("LARECOMP_SNOW_SHADOWS") || atoi(getenv("LARECOMP_SNOW_SHADOWS"));
    TexBackend *lb = shadows && sc_lframe == renderer_exec_frame() && sc_shmap ? vk_tex(sc_shmap, true) : NULL;
    VkImageView lv = lb && lb->samples == 1 && (lb->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? vk_view(sc_shmap, NULL, false, false, TEXTYPE_2D) : VK_NULL_HANDLE;
    if (lv) {
        float lsx, lsy;
        renderer_texture_scale(sc_shmap, &lsx, &lsy);
        memcpy(sf.lvp, sc_lvp, sizeof sf.lvp);
        sf.shd[0] = 1, sf.shd[1] = sc_ldm1;
        sf.shd[2] = fminf((float)lroundf(sc_shmap->width * lsx), (float)lb->width);
        sf.shd[3] = fminf((float)lroundf(sc_shmap->height * lsy), (float)lb->height);
        sf.shz[0] = sc_lzn, sf.shz[1] = sc_lzf - sc_lzn;
    }
    vk_end_pass();
    st.rt_dirty = true;  // (the game's next draw opens its pass again: loads what this left)
    ss_forget();         // (the snow's passes set their own pipeline and dynamic state)
    if (vk_snow_pass(cb_->image, cv, cb_->format, (uint32_t)cw, (uint32_t)ch, dv, sv, lv, &sf)) {
        snap_reason = "snow cover";
        snapshots_invalidate(sc_color);
    }
}

// before each draw: renderer.m's snow_cover_check (the same tests; the comments there say why)
static void snow_cover_check(CmdRec *r, bool indexed, Prog *pr) {
    sc_mark = sc_tree = 0;
    uint64_t frame = renderer_exec_frame();
    if (sc_done == frame || !st.rt.depth) return;
    NvnTexture *sd = st.rt.depth;  // (the shadow pass: its light - renderer.m)
    if (sc_lframe != frame && st.ubuf[0][1].addr && st.ubuf[0][1].size == 1024 &&
        output_scale_is_shadow_map(sd->target, sd->samples, sd->width, sd->height, sd->format, (sd->flags & 8) != 0)) {
        memcpy(sc_lvp, (const float *)(uintptr_t)st.ubuf[0][1].addr, sizeof sc_lvp);
        sc_lzn = st.depth_range[0][0], sc_lzf = st.depth_range[0][1], sc_ldm1 = nvn_depth_mode() == 0;
        sc_shmap = sd, sc_lframe = frame;
    }
    bool scene = st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->width == wx_scene_w &&
                 st.rt.color[0]->height == wx_scene_h && st.rt.depth->format == 0x35;
    bool blended = st.rt.ncolor && (st.color_state[0] & 1);
    if (sc_frame == frame && (!scene || st.rt.color[0] != sc_color || blended || !st.ds[0])) {
        static int nlog;
        if (nlog++ < 5 && getenv("LARECOMP_LOG_SNOW"))
            LOG("[snow] cover at frame %llu (scene %d, blended %d, depth test %d)\n", (unsigned long long)frame, scene, blended, st.ds[0]);
        sc_done = frame;
        snow_cover_encode();
        return;
    }
    if (!weather_snow_on()) return;
    uint64_t s4 = st.ubuf[0][4].addr ? st.ubuf[0][4].size : 0, inst = indexed ? r->x[6] : r->x[4];
    bool level = (s4 == 912 || s4 == 928) && inst <= 1 && st.ubuf[0][1].addr && st.ubuf[0][1].size == 1024;
    if (level && st.rt.ncolor) {  // (the water is part of the level's model: told by its maps)
        enum { WC = 1024 };
        static struct { uint64_t key; bool water, face; } wc[WC];
        uint64_t key = ((uint64_t)(uintptr_t)pr * 0x9E3779B97F4A7C15ull ^ st.vbuf[0].addr) | 1;
        uint32_t k = (uint32_t)(key ^ key >> 29) & (WC - 1);
        if (wc[k].key != key) {
            bool water = false, face = false;
            for (int i = 0; i < pr->fi->ntex && !water; i++) {
                int c = tex_class(shader_texture_object(1, &pr->fi->tex[i]));
                water |= c == 32, face |= c == 26;  // (W_WATER; S_FACE: the face trees)
            }
            wc[k].key = key, wc[k].water = water, wc[k].face = face;
        }
        level = !wc[k].water;
        if (wc[k].face) sc_tree = 7;
    }
    if (st.ds[0] && (st.ds[1] || (st.rt.ncolor && !blended)) && st.rt.depth->width == wx_scene_w &&
        st.rt.depth->height == wx_scene_h && st.rt.depth->format == 0x35) {
        enum { SIGS = 4096 };  // (a level draw the pre-pass left out takes no snow)
        static uint64_t sig[SIGS], sig_at[SIGS];
        uint64_t h = st.vbuf[0].addr * 0x9E3779B97F4A7C15ull;
        for (int i = 0; i < 7; i++) h = (h ^ r->x[i]) * 0xBF58476D1CE4E5B9ull, h ^= h >> 31;
        h |= 1;
        uint32_t k = (uint32_t)(h ^ h >> 32) & (SIGS - 1);
        if (!st.rt.ncolor) {
            for (int n = 0; n < 16 && sig_at[k] == frame && sig[k] != h; n++) k = (k + 1) & (SIGS - 1);
            sig[k] = h, sig_at[k] = frame;
        } else if (level) {
            bool found = false;
            for (int n = 0; n < 16 && sig_at[k] == frame && !found; n++) found = sig[k] == h, k = (k + 1) & (SIGS - 1);
            level = found;
        }
        sc_mark = level ? 1 : 2;
        static uint64_t lvl_fs[64];  // (scenery drawn as actors with the level's own fragment shaders)
        static int nlvl;
        if (st.rt.ncolor && g_cur_fs_hash) {
            int i = 0;
            while (i < nlvl && lvl_fs[i] != g_cur_fs_hash) i++;
            if (level && i == nlvl && nlvl < 64) lvl_fs[nlvl++] = g_cur_fs_hash;
            else if (!level && i < nlvl && st.ubuf[0][4].addr && (st.ubuf[0][4].size == 1056 || st.ubuf[0][4].size == 1072))
                sc_mark = 1;
        }
        // (characters: a dusting on top, stencil bits 6 and 7 - the animals drawn with the level's shaders told from
        // the props by their vertex data moving, issue #574)
        bool actor = st.rt.ncolor && !level && st.ubuf[0][4].addr && (st.ubuf[0][4].size == 1056 || st.ubuf[0][4].size == 1072);
        bool promoted = actor && sc_mark == 1;
        bool animated = promoted && weather_snow_animated(st.vbuf[0].addr, (const void *)(uintptr_t)st.vbuf[0].addr, st.vbuf[0].size, frame);
        if (actor && (sc_mark == 2 || animated)) sc_mark = 4;
        if (st.rt.ncolor && !level) {  // (grass and bushes: a dusting; trees: their bonk slot; rocks, face trees)
            enum { FC = 1024 };
            static struct { uint64_t key; bool fol, tree, rock, face; } fc[FC];
            uint64_t key = ((uint64_t)(uintptr_t)pr * 0x9E3779B97F4A7C15ull ^ st.vbuf[0].addr) | 1;
            uint32_t k = (uint32_t)(key ^ key >> 29) & (FC - 1);
            if (fc[k].key != key) {
                bool fol = false, tree = false, rock = false, face = false;
                for (int i = 0; i < pr->fi->ntex; i++) {
                    int c = tex_class(shader_texture_object(1, &pr->fi->tex[i]));
                    fol |= c == 18 || c == 23 || c == 24;  // (S_BUSH, S_LIME, S_LAWN)
                    tree |= c == 16 || c == 17 || c == 22;  // (S_TREE, S_PALM, S_MYST)
                    rock |= c == 27, face |= c == 26;  // (S_ROCK, S_FACE)
                }
                fc[k].key = key, fc[k].fol = fol, fc[k].tree = tree, fc[k].rock = rock, fc[k].face = face;
            }
            if (promoted && sc_mark == 4 && (fc[k].tree || fc[k].rock || fc[k].face)) sc_mark = 1;  // (scenery by its maps, even moving)
            if (fc[k].fol || (sc_mark == 1 && !fc[k].tree && !fc[k].rock && !fc[k].face)) sc_mark = 3;
            else if (sc_mark == 1 && fc[k].face) sc_tree = 7;
            else if (sc_mark == 1 && fc[k].tree && st.ubuf[0][3].addr && st.ubuf[0][3].size == 144) {
                const float *m = (const float *)(uintptr_t)st.ubuf[0][3].addr;
                float pos[3] = {m[3], m[7], m[11]};
                sc_tree = weather_snow_tree(pos);
            }
        }
    }
    if (!scene || !level || blended || !st.ds[0]) return;
    sc_color = st.rt.color[0], sc_depth = st.rt.depth, sc_frame = frame;
    memcpy(sc_vp, (const float *)(uintptr_t)st.ubuf[0][1].addr, sizeof sc_vp);
    sc_zn = st.depth_range[0][0], sc_zf = st.depth_range[0][1], sc_dm1 = nvn_depth_mode() == 0;
}

static void draw_(CmdRec *r, bool indexed);
// (stereo) the scene's composite into the window image goes to the eye output instead (per eye: it is twinned). The
// HUD: the window image is B10G11R11 (no alpha), so after eye 0's composite the game's draws into it go to an RGBA16F
// clone, cleared transparent (g_hud: never twinned, eye 0 only), and the present shows that. st.rt is restored after
// each redirected draw.
static NvnTexture g_eye_out, g_hud;
static bool hud_log(void) {  // LARECOMP_HUD_LOG=1: what goes into the HUD clone (one frame in 300) and presents without it
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_HUD_LOG") != NULL;
    return on;
}
static bool g_eye_out_ok, g_hud_ok, st_redirected, st_hud_alpha, st_blend_forced;
static NvnTexture *g_hud_win;  // the window texture whose draws go to g_hud this frame
static uint8_t st_blend_saved[8];
static bool st_mask_forced;
static uint32_t st_mask_saved;
static RtState st_rt_saved;
static uint64_t g_eye_out_frame[2];  // renderer_exec_frame() of each eye's latest composite (+1; 0 none)
static uint64_t g_eye_out_n[2], g_eye_posted[2];  // composites so far / the latest one the eye post hook saw
static NvnTexture *st_last_depth;    // the latest twinned depth target drawn into (the scene's, at the composite)
static float st_last_zr[2];
static TexBackend *g_eye_depth[2];   // per eye output: that eye's scene depth (stereo_eye_post)
static float g_eye_zr[2][2];
// The latest twinned depth target of the window image's size drawn into this frame: the scene's own depth, at full eye
// size. The latest depth of all (st_last_depth) is the game's quarter-size copy (480 x 270, made after the scene for its
// ambient occlusion), whose texels are 3.6 x 6.4 eye pixels: the edge pass's fade read through it came out in steps
// along every surface seen at a shallow angle (the sea at the table's edge, headset 2026-11-18). Only a draw with depth
// writes on counts: the last pass of the frame tests against another depth of that size (no writes), which in Tail Cave
// 04B is empty when the eyes are composited (every pixel read as void); the scene's own is written by its pre-pass.
static NvnTexture *st_full_depth;
static float st_full_zr[2];
static TexBackend *g_eye_full_depth[2];
static float g_eye_full_zr[2][2];
static void note_depth(void) {
    st_last_depth = st.rt.depth, memcpy(st_last_zr, st.depth_range[0], sizeof st_last_zr);
    if (g_eye_out_ok && st.ds[0] && st.ds[1] && st.rt.depth->width == g_eye_out.width && st.rt.depth->height == g_eye_out.height)
        st_full_depth = st.rt.depth, memcpy(st_full_zr, st.depth_range[0], sizeof st_full_zr);
}
static bool g_eye_capture[2];        // per eye output: of a Backdrop capture frame (ring_phase)
static uint32_t g_eye_added[2];      // per eye output: the draws the wide culling added to its frame
static void clone_target(NvnTexture *dst, bool *ok, const NvnTexture *win, uint32_t fmt, const char *label) {
    if (*ok && dst->width == win->width && dst->height == win->height && dst->format == fmt) return;
    if (*ok && dst->backend) backend_texture_destroyed(dst);
    *dst = *win;
    dst->format = fmt;
    dst->backend = NULL, dst->addr = 0, dst->pool = NULL, dst->pool_offset = 0, dst->pool_refs = 0;
    snprintf(dst->label, sizeof dst->label, "%s", label);
    *ok = true;
    LOG("[stereo] %s %ux%u fmt %#x (the window image's size)\n", label, win->width, win->height, fmt);
}
static void stereo_composite_ring(int eye);  // (below the ring draws' state)
static void stereo_composite(void) {
    pclr_flush_all();  // (LARECOMP_VR_CLEAR_DEFER: the eye post hook and the Surroundings capture read images directly)
    NvnTexture *win = st.rt.color[0];
    clone_target(&g_eye_out, &g_eye_out_ok, win, win->format, "stereo eye output");
    if (g_eye == 0) {  // the HUD clone: transparent under the HUD
        clone_target(&g_hud, &g_hud_ok, win, 0x29, "stereo HUD");  // (0x29: RGBA16F, the window's float range plus alpha)
        vk_end_pass();
        TexBackend *hb = vk_tex(&g_hud, true);
        if (!hb->presented) {  // (never twinned: eye 1 draws no HUD; again: at the UI's own scale, renderer_set_ui_scale)
            hb->presented = true, hb->ui = 1;
            hb = vk_tex(&g_hud, true);
        }
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        VkClearColorValue z = {{0, 0, 0, 0}};
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        rec_CmdClearColorImage(cb, hb->image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
        vk_full_barrier(cb);
        g_hud_win = win;
        st_hud_alpha = true;
    }
    st_rt_saved = st.rt;
    st_redirected = true;
    st.rt.color[0] = &g_eye_out;
    st.rt.has_cview[0] = 0;
    memset(&st.rt.cview[0], 0, sizeof st.rt.cview[0]);
    st.rt_dirty = true;
    {   // (diagnostics) a composite of a frame with no draw with the eye camera: an image made earlier (a menu's capture)
        uint64_t f = renderer_exec_frame();
        bool scene = st_cam_frame[g_eye] == f && st_cam_draws[g_eye];
        static unsigned n;
        if (!scene && n++ < 20)
            LOG("[stereo] eye %d composite in frame %llu without a draw with the eye camera (source %ux%u)\n", g_eye, (unsigned long long)f,
                wx_scene_w, wx_scene_h);
    }
    if (g_mv_run && g_eye == 1) return;  // (multiview: eye 0's run noted both eyes' outputs)
    for (int e = g_eye; e <= (g_mv_run ? 1 : g_eye); e++) {  // (multiview: the composite is one pass for both eyes)
        g_eye_out_frame[e] = renderer_exec_frame() + 1;
        g_eye_out_n[e]++;
        stereo_note_composite(e);  // (the poses this output was rendered with go with it into the layer)
        g_eye_depth[e] = st_last_depth ? vk_tex(st_last_depth, true) : NULL;
        if (pl_any() && st_last_depth) pl_read(st_last_depth, "eye post depth");
        memcpy(g_eye_zr[e], st_last_zr, sizeof st_last_zr);
        g_eye_full_depth[e] = st_full_depth ? vk_tex(st_full_depth, true) : NULL;
        memcpy(g_eye_full_zr[e], st_full_zr, sizeof st_full_zr);
        stereo_composite_ring(e);
    }
    st_full_depth = NULL;  // (the next output's own: a frame that draws none falls back to the quarter-size copy)
    static uint64_t n[2];
    if (n[g_eye]++ % 600 == 0) LOG("[stereo] eye %d composite #%llu (frame %llu)\n", g_eye, (unsigned long long)n[g_eye], (unsigned long long)renderer_exec_frame());
}
static void stereo_hud_redirect(void) {  // (eye 0, after the composite) a draw into the window image goes to the HUD clone
    st_rt_saved = st.rt;
    st_redirected = true;
    st.rt.color[0] = &g_hud;
    st.rt.has_cview[0] = 0;
    memset(&st.rt.cview[0], 0, sizeof st.rt.cview[0]);
    st.rt_dirty = true;
}
// (phones: the HUD at the screen corners, runtime/hle/hud_corners.c) a boxed room's bars, black after the scene composite
static bool hud_bars_clear(void) {  // (false: not at the window's image yet, e.g. the dungeon title's offscreen text)
    extern bool hud_corners_bars(uint64_t frame, int w, int h, int bar[4]);
    extern uint64_t renderer_exec_frame(void);
    if (!st.rt.ncolor || !st.rt.color[0] || !renderer_texture_presented(st.rt.color[0])) return false;
    int w = (int)st.rt.color[0]->width, h = (int)st.rt.color[0]->height, bar[4];
    if (!hud_corners_bars(renderer_exec_frame(), w, h, bar)) return true;
    int32_t sc[4];
    memcpy(sc, st.scissor[0], sizeof sc);
    static const float black[4] = {0, 0, 0, 1};
    if (bar[0] > 0) {
        st.scissor[0][0] = 0, st.scissor[0][1] = 0, st.scissor[0][2] = bar[0], st.scissor[0][3] = h;
        clear(0, 0, black, 0xF, false, 0, false, 0, 0);
    }
    if (bar[1] < w) {
        st.scissor[0][0] = bar[1], st.scissor[0][1] = 0, st.scissor[0][2] = w - bar[1], st.scissor[0][3] = h;
        clear(0, 0, black, 0xF, false, 0, false, 0, 0);
    }
    if (bar[2] > 0) {
        st.scissor[0][0] = 0, st.scissor[0][1] = 0, st.scissor[0][2] = w, st.scissor[0][3] = bar[2];
        clear(0, 0, black, 0xF, false, 0, false, 0, 0);
    }
    if (bar[3] < h) {
        st.scissor[0][0] = 0, st.scissor[0][1] = bar[3], st.scissor[0][2] = w, st.scissor[0][3] = h - bar[3];
        clear(0, 0, black, 0xF, false, 0, false, 0, 0);
    }
    memcpy(st.scissor[0], sc, sizeof sc);
    return true;
}

static void draw(CmdRec *r, bool indexed) {
    {   // Shadows Off (output_scale_shadow_off): nothing is drawn into the game's shadow map
        NvnTexture *d = st.rt.depth;
        if (d && output_scale_shadow_off() &&
            output_scale_is_shadow_map(d->target, d->samples, d->width, d->height, d->format, (d->flags & 8) != 0)) return;
    }
    PROF_T0();
    static bool hud_bars;  // (the scene composite was drawn, its bars not cleared yet)
    extern bool hud_corners_active(void);
    if (hud_bars && hud_bars_clear()) hud_bars = false;
    wx_composite = wx_mirror = pause_backdrop = false;
    uint32_t stale0 = g_cam_stale;
    st_cc_mask = 0;
    draw_(r, indexed);
    post_after();
    if (g_eye >= 0 && st_cc_on && cam_override_active()) stereo_cc_draw(r, stale0);
    if (st_redirected) {  // (VR pass diet, merge: the pass stays open for the next draw into the same clone)
        st_redirected = false;
        if (!vr_diet(DIET_MERGE)) vk_end_pass();
        st.rt = st_rt_saved;
        st.rt_dirty = true;
    }
    if (st_blend_forced) { st_blend_forced = false; memcpy(st.blend[0], st_blend_saved, 8); }
    if (st_mask_forced) { st_mask_forced = false; st.channel_mask = st_mask_saved; }
    hud_bars = (hud_bars || wx_composite || pause_backdrop) && hud_corners_active();
    if (wx_composite && g_eye <= 0) weather_encode();
    PROF_ADD(prof_draw);
}
// ---- (ring draws; vr_cull.h, LARECOMP_VR_RING) in stereo, the draws outside the table fit's footprint ("ring" draws) go
// into the eyes' colour passes only: not into the shared passes (the shadow casters; LARECOMP_VR_RING_CAST keeps the
// nearer ones casting) nor the eyes' depth-only pre-pass. In the colour pass their EQUAL against the pre-pass's depth
// becomes LESS_OR_EQUAL with depth write, which is right in any draw order. A draw is ring when its world box (vertex box
// through its model matrix: ring_world_box) misses the footprint grown by the margin. Instanced draws, blended draws in
// the colour pass, draws without a level / character block (HUD, post, effects) stay core.
// LARECOMP_VR_RING_LOG=1: per pass kind, the draws of each class every 300 frames ("[ring]");
// LARECOMP_VR_RING_DUMP=<frame>: eye 0's draws of that frame with their blocks, class and boxes.
static bool g_ring_leq;  // this draw: a ring draw in an eye's colour pass (draw_'s depth state)
static uint64_t ring_ns[2], ring_boxes, ring_early_n;  // (LARECOMP_VR_RING_LOG) this frame: the routes' time per eye,
                                                       // vertex boxes made, draws skipped by the early route
static bool ring_matrix_at(const float *m, float pos[3], float *scale) {  // 3x4 rows: a rotation-scale and a translation
    float n[3];
    for (int i = 0; i < 3; i++) n[i] = sqrtf(m[i * 4] * m[i * 4] + m[i * 4 + 1] * m[i * 4 + 1] + m[i * 4 + 2] * m[i * 4 + 2]);
    for (int i = 0; i < 3; i++) if (!(n[i] > 0.01f && n[i] < 100.0f) || !(fabsf(m[i * 4 + 3]) < 4096.0f)) return false;
    if (fmaxf(n[0], fmaxf(n[1], n[2])) > 4 * fminf(n[0], fminf(n[1], n[2]))) return false;
    for (int i = 0; i < 3; i++) {
        int j = (i + 1) % 3;
        float d = m[i * 4] * m[j * 4] + m[i * 4 + 1] * m[j * 4 + 1] + m[i * 4 + 2] * m[j * 4 + 2];
        if (fabsf(d) > 0.05f * n[i] * n[j]) return false;
    }
    pos[0] = m[3], pos[1] = m[7], pos[2] = m[11], *scale = fmaxf(n[0], fmaxf(n[1], n[2]));
    return true;
}
static float ring_half(uint16_t h) {
    uint32_t e = (h >> 10) & 31, m = h & 1023, sg = (uint32_t)(h >> 15) << 31, u;
    if (!e) return (h >> 15 ? -1.0f : 1.0f) * ldexpf((float)m, -24);
    u = sg | (e == 31 ? 0x7F800000u | m << 13 : (e + 112) << 23 | m << 13);
    float f;
    memcpy(&f, &u, 4);
    return f;
}
// the object-space box of the vertices the draw uses (vertex attribute 0: float3/4 or half4), memoised by geometry
// (index buffer, count, vertex buffer, base vertex: static meshes keep theirs). A memo is checked against three of the
// draw's vertices (first, middle, last) as they are now: buffers rewritten in place (sprites, effects, streamed
// geometry at a reused address) get a new box instead of another draw's. false: unknown layout
static bool ring_vertex(bool indexed, uint64_t ia, uint32_t isz, int64_t base, uint64_t vb, uint64_t vbs, uint32_t stride, uint32_t off,
                        uint32_t fmt, uint32_t i, float q[3]) {
    int64_t v = !indexed ? base + i : (int64_t)(isz == 2 ? ((const uint16_t *)(uintptr_t)ia)[i] : isz == 4 ? ((const uint32_t *)(uintptr_t)ia)[i]
                                                               : ((const uint8_t *)(uintptr_t)ia)[i]);
    if (indexed) v += base;
    uint32_t vsz = fmt == 0x29 ? 6 : 12;
    if (v < 0 || (uint64_t)v * stride + off + vsz > vbs) { q[0] = q[1] = q[2] = 0; return false; }
    const uint8_t *p = (const uint8_t *)(uintptr_t)(vb + (uint64_t)v * stride + off);
    if (fmt == 0x29) for (int c = 0; c < 3; c++) { uint16_t hv; memcpy(&hv, p + c * 2, 2); q[c] = ring_half(hv); }
    else memcpy(q, p, 12);
    return true;
}
static uint64_t ring_memo_stale;  // (LARECOMP_VR_RING_LOG) memos whose vertices had changed
static bool ring_bounds(CmdRec *r, bool indexed, float lo[3], float hi[3]) {
    if (st.nattrib < 1) return false;
    uint32_t a = st.attrib[0], fmt = a & 0xFF, sm = (a >> 8) & 0x1F, off = a >> 13;
    if (sm >= 16 || sm >= (uint32_t)st.nstream || !st.vbuf[sm].addr || (fmt != 0x22 && fmt != 0x2E && fmt != 0x29)) return false;
    uint32_t stride = st.stream[sm][0], vsz = fmt == 0x29 ? 6 : 12;
    if (!stride || stride > 256) return false;
    uint64_t vb = st.vbuf[sm].addr, vbs = st.vbuf[sm].size, nv = vbs / stride;
    uint32_t count = (uint32_t)r->x[2], itype = indexed ? (uint32_t)r->x[1] : 0;
    uint64_t ia = indexed ? r->x[3] : 0;
    int64_t base = indexed ? (int32_t)r->x[4] : (int64_t)r->x[1];
    enum { BC = 8192 };
    static struct { uint64_t vb, ia, key; float lo[3], hi[3], smp[3][3]; bool ok; } bc[BC];
    uint64_t key = ((uint64_t)count << 32 | (uint32_t)base) ^ (uint64_t)fmt << 56 ^ (uint64_t)stride << 48 ^ off;
    uint64_t h = (vb * 0x9E3779B97F4A7C15ull) ^ (ia * 0xBF58476D1CE4E5B9ull) ^ key;
    uint32_t k = (uint32_t)(h ^ h >> 31) & (BC - 1);
    if (!count) return false;
    uint32_t isz = itype == 1 ? 2 : itype == 2 ? 4 : 1, restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
    float smp[3][3];
    const uint32_t si[3] = {0, count / 2, count ? count - 1 : 0};
    for (int j = 0; j < 3; j++) ring_vertex(indexed, ia, isz, base, vb, vbs, stride, off, fmt, si[j], smp[j]);
    if (bc[k].vb == vb && bc[k].ia == ia && bc[k].key == key) {
        if (!memcmp(bc[k].smp, smp, sizeof smp)) {
            if (bc[k].ok) memcpy(lo, bc[k].lo, 12), memcpy(hi, bc[k].hi, 12);
            return bc[k].ok;
        }
        ring_memo_stale++;
    }
    ring_boxes++;
    float l[3] = {1e30f, 1e30f, 1e30f}, u[3] = {-1e30f, -1e30f, -1e30f};
    int nin = 0;
    for (uint32_t i = 0; i < count; i++) {
        int64_t v = !indexed ? base + i : (int64_t)(isz == 2 ? ((const uint16_t *)(uintptr_t)ia)[i] : isz == 4 ? ((const uint32_t *)(uintptr_t)ia)[i]
                                                                   : ((const uint8_t *)(uintptr_t)ia)[i]);
        if (indexed && (uint32_t)v == (isz == 2 ? (restart & 0xFFFF) : isz == 1 ? (restart & 0xFF) : restart)) continue;
        if (indexed) v += base;
        if (v < 0 || (uint64_t)v >= nv || (uint64_t)v * stride + off + vsz > vbs) continue;
        const uint8_t *p = (const uint8_t *)(uintptr_t)(vb + (uint64_t)v * stride + off);
        float q[3];
        if (fmt == 0x29) for (int c = 0; c < 3; c++) { uint16_t hv; memcpy(&hv, p + c * 2, 2); q[c] = ring_half(hv); }
        else memcpy(q, p, 12);
        if (!(fabsf(q[0]) < 1e5f && fabsf(q[1]) < 1e5f && fabsf(q[2]) < 1e5f)) continue;
        for (int c = 0; c < 3; c++) l[c] = fminf(l[c], q[c]), u[c] = fmaxf(u[c], q[c]);
        nin++;
    }
    bool ok = nin > 0;
    bc[k].vb = vb, bc[k].ia = ia, bc[k].key = key, bc[k].ok = ok;
    memcpy(bc[k].smp, smp, sizeof smp);
    memcpy(bc[k].lo, l, 12), memcpy(bc[k].hi, u, 12);
    if (ok) memcpy(lo, l, 12), memcpy(hi, u, 12);
    return ok;
}
// the draw's world box (x, z; y too): its vertex box through its model matrix. Block 2 holds it (3x4 rows): room
// geometry has the room's offset as the translation (never zero in x and z), props their place; skinned and attached
// meshes a zero translation and, as u32 12, the index of their matrix in block 3 (the world-space bone palette).
// Nothing else is read, so that every pass a draw is in finds the same box: a draw left out of the depth pre-pass and
// then drawn as core in the colour pass fails its EQUAL test, and is gone. Block 4's size (912 / 928 bytes: room
// geometry, 1056 / 1072: characters and props) used to pick between the two here, but only the colour passes bind
// block 4 per draw: in the depth-only passes it is what an earlier draw left. There a character's draw after a room's
// was taken for room geometry at its zero translation, the world's origin, past every box. The frame's class memo
// mostly still held the class of the draw's first pass; when another draw had taken its slot (the blocks' addresses,
// and with them the slots, alternate between two sets from frame to frame), the draw was gone for that frame: Link's
// head at Marin and Tarin's door on every other frame, and props past the box left out or not by the same chance.
static bool ring_box_palette;  // (ring_world_box) the last box came through the bone palette (a skinned or attached mesh)
static bool ring_box_origin;   // (ring_world_box) and its matrix sits at the world's origin: a mesh placed some other way
static bool ring_world_box(CmdRec *r, bool indexed, float wlo[3], float whi[3]) {
    if (!st.ubuf[0][2].addr || st.ubuf[0][2].size < 64) return false;
    const float *m2 = (const float *)(uintptr_t)st.ubuf[0][2].addr, *m = NULL;
    float pos[3], sc;
    if (!ring_matrix_at(m2, pos, &sc)) return false;
    ring_box_palette = false;
    if (pos[0] != 0 || pos[2] != 0) m = m2;
    else {
        ring_box_palette = true;
        uint32_t idx;
        memcpy(&idx, m2 + 12, 4);
        if (st.ubuf[0][3].addr && (uint64_t)idx * 48 + 48 <= st.ubuf[0][3].size &&
            ring_matrix_at((const float *)(uintptr_t)st.ubuf[0][3].addr + idx * 12, pos, &sc))
            m = (const float *)(uintptr_t)st.ubuf[0][3].addr + idx * 12;
    }
    float lo[3], hi[3];
    if (!m || !ring_bounds(r, indexed, lo, hi)) return false;
    ring_box_origin = m[3] == 0 && m[11] == 0;
    for (int i = 0; i < 3; i++) {
        float c = m[i * 4 + 3], e = 0;
        for (int k = 0; k < 3; k++) c += m[i * 4 + k] * (lo[k] + hi[k]) * 0.5f, e += fabsf(m[i * 4 + k]) * (hi[k] - lo[k]) * 0.5f;
        wlo[i] = c - e, whi[i] = c + e;
    }
    return true;
}
// (Backdrop, scene.c) what the frame being drawn is to a capture (scene_ring_phase, taken once per frame). Between
// captures Backdrop has no ring draws. Around one the game culls wide for some frames, and those must look like the
// others: the draws the wide culling adds stay out of every pass but the capture frame's eye colour passes. They are
// the draws past the footprint that the frame before the wide culling did not have (RP_LEARN notes that frame's by
// vertex count and place); the ones it had (the table fit's own) stay core, as they are between captures. Past the
// footprint itself, not the footprint grown by the ring margin: the wide culling adds houses right behind the table's
// rim too. These frames are sorted here (ring_box_class), not by vr_cull's ring margin, which is on with the wide
// culling only. The eyes' passes and the shared ones (the shadow maps) are noted and sorted apart: the table
// fit's shadow pass already has outer houses and people the eyes do not (the light's frustum reaches past the table),
// and taken as known they came into the eyes on every wide frame: the pop a capture was meant not to show.
enum { RP_NONE, RP_LEARN, RP_WIDE, RP_CAPTURE };
#define RING_MARGIN 4.0f  // (vr_cull.c: the ring margin of the Surroundings modes)
static int ring_ph;                 // the frame's phase
static uint64_t ring_ph_frame = ~0ull;  // the frame ring_ph is of
static uint32_t ring_gen, ring_added;  // the learned set's generation; this frame's draws the wide culling added
static struct { uint64_t id; uint32_t gen; } ring_known[8192];
static int ring_phase(uint64_t frame) {
    extern int scene_ring_phase(void);
    if (frame != ring_ph_frame) {
        ring_ph_frame = frame, ring_ph = scene_ring_phase(), ring_added = 0;
        if (ring_ph == RP_LEARN) ring_gen++;
    }
    return ring_ph;
}
static void stereo_composite_ring(int eye) {
    bool now = ring_ph_frame == renderer_exec_frame();  // (a frame without a ring draw never asked for its phase)
    g_eye_capture[eye] = now && ring_ph == RP_CAPTURE, g_eye_added[eye] = now ? ring_added : 0;
}
// a ring draw by its vertex count and the half-unit cell its box's middle is in. Looked up in that cell and the eight
// around it, and noted again where it was found one cell on: a prop stands still, a character walks from cell to cell
static bool ring_known_cell(uint64_t mesh, int32_t cx, int32_t cz, bool add) {
    uint64_t id = (mesh ^ ((uint64_t)(uint32_t)cx * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)(uint32_t)cz * 0xC2B2AE3D27D4EB4Full)) | 1;
    uint32_t k = (uint32_t)(id ^ id >> 31);
    for (int i = 0; i < 8; i++) {
        uint32_t j = (k + (uint32_t)i) & 8191;
        if (ring_known[j].gen == ring_gen && ring_known[j].id == id) return true;
        if (ring_known[j].gen != ring_gen) {
            if (add) ring_known[j].id = id, ring_known[j].gen = ring_gen;
            return false;
        }
    }
    return false;
}
static bool ring_known_draw(CmdRec *r, const float lo[3], const float hi[3], bool eye, bool add) {
    uint64_t mesh = (r->x[2] * 0xBF58476D1CE4E5B9ull) ^ (r->x[0] << 56);  // (its vertex count: some draws' buffers move every frame)
    if (eye) mesh ^= 0x94D049BB133111EBull;  // (an eye pass's set, apart from the shared passes')
    int32_t cx = (int32_t)floorf(lo[0] + hi[0]), cz = (int32_t)floorf(lo[2] + hi[2]);
    if (add) return ring_known_cell(mesh, cx, cz, true);
    if (ring_known_cell(mesh, cx, cz, false)) return true;
    for (int dz = -1; dz <= 1; dz++)
        for (int dx = -1; dx <= 1; dx++)
            if ((dx || dz) && ring_known_cell(mesh, cx + dx, cz + dz, false)) return ring_known_cell(mesh, cx, cz, true), true;
    return false;
}
// (Backdrop around a capture) a box against the frame's footprint grown by a margin: 1 past it, 0 not (or no footprint)
static int ring_box_class(const float blo[3], const float bhi[3], uint64_t frame, float m) {
    extern bool vr_cull_core_box(float lo[3], float hi[3]);
    static float lo[3], hi[3];
    static bool ok;
    static uint64_t at = ~0ull;
    if (frame != at) at = frame, ok = vr_cull_core_box(lo, hi);
    return ok && !(bhi[0] >= lo[0] - m && blo[0] <= hi[0] + m && bhi[2] >= lo[2] - m && blo[2] <= hi[2] + m);
}
// ---- (VR) the draws the eyes cannot see (docs/af/PASSES.md "Draws the eyes cannot see"). The game culls on its game
// thread with one frustum, the table's culling camera (vr_cull.c): a rectangle about the table's centre, cut to the
// bounding rectangle of what both eyes see of it. The executor knows more for a draw with a world box (ring_world_box):
// where this frame's own eye cameras look and, with Table Edge Fade (not with LARECOMP_VR_EDGE_ROUND=0: the
// fade's rows are mirrored then and it lights draws past its black radius, edge.c fade_k), where it is black.
// A draw whose box is
//   - wholly past the fade's black circle (edge_fade_disc, plus seen_margin for the table moving between that pass and
//     this frame). Only while both eyes are inside the circle: then nothing past it can stand in front of what lies
//     inside (the fade is a cylinder about the vertical, and the eye's ray to any point inside stays inside). A box that
//     reaches under the floor plane is taken where the eyes' rays through its bottom meet that plane: where depth is
//     left cleared the fade reads that point, and water drawn over the cleared pixel would show,
//   - or outside both eyes' frusta (a skinned or attached mesh's box is one bone's: padded by SEEN_PAD_SKIN),
// is left out of the eyes' full-size passes, the depth pre-pass and the colour pass alike (class 4; their EQUAL test
// then agrees). Class 5 also leaves it out of the shared depth-only passes, the shadow maps: its box swept along the
// light down to the lowest point the eyes' passes drew last frame is past the circle or outside both views as well, so
// no shadow it casts lands where an eye can see it. Blended, instanced and unplaceable draws stay. Only the overworld
// with a floor rectangle (not a side view), never around a Backdrop capture nor with the box's ring draws
// (LARECOMP_VR_SCENE_FAR=0); the Surroundings' far draws (Low, Full) are sorted too: class 6, a ring draw no eye sees,
// is left out of every eye pass.
// LARECOMP_VR_CULL_DRAWS: 0 none, 1 all, or a list of fade, view, shadow (any separator: view+shadow; default all, the
// fade's only with the round fade); LARECOMP_VR_CULL_DRAWS_MARGIN=<units>.
// LARECOMP_VR_DRAWLOG=<frame>[,<frame>...] (LARECOMP_VR_DRAWLOG_FRAMES=<n> from each, 1): every draw of eye 0's run of
// those frames with its box, pass and class, and the frame's table, fade and eyes (tools/cull_check/drawlog.py).
enum { SEEN_FADE = 1, SEEN_VIEW = 2, SEEN_SHADOW = 4 };
#define SEEN_PAD 0.25f       // (units) every box, for vertex sway (trees, grass) the box does not hold (not below it)
#define SEEN_PAD_SKIN 2.0f   // a mesh placed by one bone of a skeleton: the other bones move its vertices about
static int seen_cfg = -1;
static float seen_margin = 1.0f;
static struct {
    uint64_t frame;
    int on;                      // SEEN_* in effect this frame
    bool far_;                   // the Surroundings draw past the table's footprint (Low, Full): ring draws nobody sees are class 6
    bool view;                   // (view) this frame's eye frusta are known: the frame's camera is latched
    float c[2], r, floor_y;      // (fade) the circle's centre (x, z), the radius past which a box is unseen, the floor plane
    float E[2][3], pl[2][5][4];  // the eyes' positions (the latest known), this frame's frusta (left, right, bottom, top,
                                 // near: n.x + d >= 0)
    float spl[2][5][4], sa[2];   // (shadow) the latest frusta widened by SEEN_SHADOW_WIDEN, and the table's centre then: the
    bool sview;                  // shadow maps are drawn before the frame's camera is latched
    float L[3], ylo;             // (shadow) the light's direction (unit, downward); the lowest point the eyes drew last frame
    bool light;                  // L known (a shadow pass's camera, this frame's or an earlier one)
    float map[2][4];             // (shadow, far_) this frame's shadow map: its x and y rows (world -> -1..1), while map_at is
    uint64_t map_at;             // the frame
    float ylo_acc;               // (this frame's, for the next)
    uint64_t n[3][2];            // (log) unseen draws per pass kind (shared, eye depth, eye colour): kept, left out
    uint64_t frames, cls[3];     // (log) past the fade, outside both views, casters whose shadow nobody sees
} sn = {.frame = ~0ull, .ylo = 1e30f, .ylo_acc = 1e30f, .map_at = ~0ull};
#define SEEN_SHADOW_WIDEN 0.3f  // (NDC, as vr_cull.c's margin) the head's turn between the frame before and this one
static void seen_init(void) {
    const char *e = getenv("LARECOMP_VR_CULL_DRAWS");
    seen_cfg = SEEN_FADE | SEEN_VIEW | SEEN_SHADOW;
    if (e) {
        seen_cfg = 0;
        if (strstr(e, "fade")) seen_cfg |= SEEN_FADE;
        if (strstr(e, "view")) seen_cfg |= SEEN_VIEW;
        if (strstr(e, "shadow")) seen_cfg |= SEEN_SHADOW;
        if (!strcmp(e, "1")) seen_cfg = SEEN_FADE | SEEN_VIEW | SEEN_SHADOW;
    }
    if ((e = getenv("LARECOMP_VR_CULL_DRAWS_MARGIN")) && atof(e) >= 0) seen_margin = (float)atof(e);
    if (stereo_wanted()) {
        char l[160] = "";
        if (seen_cfg & SEEN_FADE) strcat(l, ", past the round fade");
        if (seen_cfg & SEEN_VIEW) strcat(l, ", outside both views");
        if (seen_cfg & SEEN_SHADOW) strcat(l, ", shadow casters whose shadow nobody sees");
        LOG("[seen] draws the eyes cannot see left out: %s (margin %.2f units)\n", seen_cfg ? l + 2 : "none", seen_margin);
    }
}
static int ring_phase(uint64_t frame);
static int ring_class(CmdRec *r, bool indexed, int kind);
static void seen_view(void) {  // this frame's eye frusta, once its camera is latched
    const CamRef *e[2];
    float a[3], zlo[3], zhi[3];
    bool room, zone;
    if (sn.view || !cam_override_eye_refs(sn.frame, &e[0], &e[1]) || !stereo_table(a, &room, &zone, zlo, zhi)) return;
    for (int k = 0; k < 2; k++) {
        const float *vp = e[k]->VP;  // (row-major, clip = VP * x: w +- x, w +- y, w)
        memcpy(sn.E[k], e[k]->eye, 12);
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) {
                sn.pl[k][i][j] = vp[12 + j] + (i & 1 ? -1.0f : 1.0f) * vp[(i / 2) * 4 + j];
                sn.spl[k][i][j] = (1 + SEEN_SHADOW_WIDEN) * vp[12 + j] + (i & 1 ? -1.0f : 1.0f) * vp[(i / 2) * 4 + j];
            }
        for (int j = 0; j < 4; j++) sn.pl[k][4][j] = sn.spl[k][4][j] = vp[12 + j];
    }
    sn.view = sn.sview = true, sn.sa[0] = a[0], sn.sa[1] = a[2];
}
static void seen_frame(uint64_t frame) {
    if (sn.frame == frame) return;
    if (seen_cfg < 0) seen_init();
    if (sn.frame != ~0ull) {  // (the frame before: its lowest drawn point, its counts)
        sn.ylo = sn.ylo_acc;
        sn.frames += sn.on != 0;
        static double t_log;
        double now = plat_now_ns() / 1e9;
        if (sn.frames && now - t_log > 10.0) {
            if (t_log > 0) {
                double k = 1.0 / (double)sn.frames;
                LOG("[seen] %llu frames: per frame left out %.1f shadow casters, %.1f eye depth draws, %.1f eye colour draws (%.1f kept in "
                    "smaller passes); boxes past the fade %.1f, outside both views %.1f, casters whose shadow nobody sees %.1f; before the "
                    "program lookup: %.1f eye colour draws, %.1f of in-betweens' shared ones; in-betweens' uniform blocks %.1f shared, %.1f copied\n",
                    (unsigned long long)sn.frames, sn.n[0][1] * k, sn.n[1][1] * k, sn.n[2][1] * k, (sn.n[1][0] + sn.n[2][0]) * k,
                    sn.cls[0] * k, sn.cls[1] * k, sn.cls[2] * k, early_n[0] * k, early_n[1] * k, share_n[0] * k, share_n[1] * k);
            }
            memset(early_n, 0, sizeof early_n), memset(share_n, 0, sizeof share_n);
            t_log = now, sn.frames = 0;
            memset(sn.n, 0, sizeof sn.n), memset(sn.cls, 0, sizeof sn.cls);
        }
    }
    sn.sview = sn.sview && sn.view;  // (the frame before's frusta only: a frame without a latch leaves none for the next)
    sn.frame = frame, sn.on = 0, sn.view = false, sn.ylo_acc = 1e30f;
    extern int game_level_overworld(void);
    extern bool vr_ring_on(void);
    extern float vr_cull_far_reach(void);
    extern bool vr_cull_core_box(float lo[3], float hi[3]);
    float blo[3], bhi[3], a[3], zlo[3], zhi[3], off[2], black;
    bool room, zone;
    sn.far_ = vr_ring_on() && vr_cull_far_reach() > 0;  // (the Surroundings' far draws: sorted here too; with their box before: not)
    if (!seen_cfg || g_eye < 0 || game_level_overworld() != 1 || (vr_ring_on() && !sn.far_) || ring_phase(frame) != RP_NONE || !vr_cull_core_box(blo, bhi) ||
        !stereo_table(a, &room, &zone, zlo, zhi)) {
        sn.sview = false;
        return;
    }
    if (hypotf(a[0] - sn.sa[0], a[2] - sn.sa[1]) > 3.0f) sn.sview = false;  // (a warp or a snap since: those frusta are elsewhere)
    if (seen_cfg & SEEN_VIEW) sn.on |= SEEN_VIEW;
    if ((seen_cfg & SEEN_FADE) && sn.sview && edge_fade_disc(off, &black)) {
        sn.c[0] = a[0] + off[0], sn.c[1] = a[2] + off[1], sn.r = black + seen_margin, sn.floor_y = a[1];
        bool inside = true;  // (the eyes as the frame before had them: they move far less than the half unit kept here)
        for (int k = 0; k < 2; k++)
            inside &= hypotf(sn.E[k][0] - sn.c[0], sn.E[k][2] - sn.c[1]) < black - 0.5f && sn.E[k][1] > sn.floor_y + 0.1f;
        if (inside) sn.on |= SEEN_FADE;
    }
    if ((seen_cfg & SEEN_SHADOW) && sn.light && sn.ylo < 1e29f && sn.sview) sn.on |= SEEN_SHADOW;
    seen_view();
}
static bool seen_on(void) {
    if (g_eye < 0) return false;
    seen_frame(renderer_exec_frame());
    return sn.on != 0;
}
static bool seen_out(const float pl[2][5][4], const float lo[3], const float hi[3]) {  // the box outside both frusta
    for (int k = 0; k < 2; k++) {
        bool out = false;
        for (int i = 0; i < 5 && !out; i++) {
            const float *p = pl[k][i];  // (the box's corner farthest along the plane's normal)
            float x = p[0] >= 0 ? hi[0] : lo[0], y = p[1] >= 0 ? hi[1] : lo[1], z = p[2] >= 0 ? hi[2] : lo[2];
            out = p[0] * x + p[1] * y + p[2] * z + p[3] < 0;
        }
        if (!out) return false;
    }
    return true;
}
static bool seen_past_fade(const float lo[3], const float hi[3], bool floor_rays) {  // the box wholly past the circle
    float l[2] = {lo[0], lo[2]}, h[2] = {hi[0], hi[2]};
    if (floor_rays && lo[1] < sn.floor_y)  // (where the eyes' rays through its bottom meet the floor plane)
        for (int k = 0; k < 2; k++)
            for (int c = 0; c < 4; c++) {
                const float *E = sn.E[k];
                float q[3] = {c & 1 ? hi[0] : lo[0], lo[1], c & 2 ? hi[2] : lo[2]}, t = (E[1] - sn.floor_y) / (E[1] - q[1]);
                float px = E[0] + t * (q[0] - E[0]), pz = E[2] + t * (q[2] - E[2]);
                l[0] = fminf(l[0], px), h[0] = fmaxf(h[0], px), l[1] = fminf(l[1], pz), h[1] = fmaxf(h[1], pz);
            }
    float dx = fmaxf(fmaxf(l[0] - sn.c[0], sn.c[0] - h[0]), 0.0f), dz = fmaxf(fmaxf(l[1] - sn.c[1], sn.c[1] - h[1]), 0.0f);
    return dx * dx + dz * dz > sn.r * sn.r;
}
// An eye pass's draw (the depth pre-pass and the colour pass find the same): 0 seen, 4 not
static int seen_class_eye(const float blo[3], const float bhi[3], bool palette) {
    float pad = palette ? SEEN_PAD_SKIN : SEEN_PAD, lo[3], hi[3];
    for (int i = 0; i < 3; i++) lo[i] = blo[i] - pad, hi[i] = bhi[i] + pad;
    lo[1] = blo[1] - (palette ? SEEN_PAD : 0.0f);  // (sway is sideways: a static mesh's bottom stays, so the floor rays do too)
    seen_view();
    bool fade = (sn.on & SEEN_FADE) && seen_past_fade(lo, hi, true), view = !fade && (sn.on & SEEN_VIEW) && sn.view && seen_out(sn.pl, lo, hi);
    if (!fade && !view) {
        if (!(sn.on & SEEN_FADE) || !seen_past_fade(lo, hi, false))
            sn.ylo_acc = fminf(sn.ylo_acc, lo[1]);  // (a receiver an eye may see; not one the floor rays alone keep)
        return 0;
    }
    sn.cls[fade ? 0 : 1]++;
    return 4;
}
// A shared pass's draw (a shadow caster): 5 when its box swept along the light down to the lowest point the eyes drew
// last frame lies past the circle or outside the frusta of the frame before (widened): no shadow of it can be seen.
// With the Surroundings' far draws also when it lies beside the shadow map, which holds about 47 units round Link
static int seen_class_shadow(const float blo[3], const float bhi[3], bool palette) {
    if (!(sn.on & SEEN_SHADOW)) return 0;
    float pad = palette ? SEEN_PAD_SKIN : SEEN_PAD, s[3], t[3];
    for (int i = 0; i < 3; i++) s[i] = blo[i] - pad, t[i] = bhi[i] + pad;
    for (int k = 0; k < 2 && sn.far_ && sn.map_at == sn.frame; k++) {
        const float *m = sn.map[k];
        float c = m[3], h = 0;
        for (int i = 0; i < 3; i++) c += m[i] * 0.5f * (s[i] + t[i]), h += fabsf(m[i]) * 0.5f * (t[i] - s[i]);
        if (fabsf(c) - h > 1.0f) { sn.cls[2]++; return 5; }
    }
    s[1] = fminf(s[1], sn.ylo - 1.0f);
    float d = (t[1] - s[1]) / -sn.L[1];
    for (int i = 0; i < 3; i += 2) s[i] += fminf(d * sn.L[i], 0.0f), t[i] += fmaxf(d * sn.L[i], 0.0f);
    bool unseen = ((sn.on & SEEN_FADE) && seen_past_fade(s, t, false)) || seen_out(sn.spl, s, t);
    sn.cls[2] += unseen;
    return unseen ? 5 : 0;
}
// (a shared depth-only pass) the light's direction from the shadow map's view-projection: block 1 of the overworld's
// shadow pass is an orthographic one (rows x, y, depth; 2048 x 2048, about 47 units across round Link), so the light
// travels along its depth row. Taken from the first such draw of a frame; not an orthographic one: no shadow test
static void seen_light(void) {
    static uint64_t at = ~0ull;
    Range b1 = st.ubuf[0][1];
    if (at == sn.frame || !b1.addr || b1.size < 64 || st.rt.depth->width < 1024) return;
    at = sn.frame;
    const float *m = (const float *)(uintptr_t)b1.addr;
    float n[3];
    for (int i = 0; i < 3; i++) n[i] = sqrtf(m[i * 4] * m[i * 4] + m[i * 4 + 1] * m[i * 4 + 1] + m[i * 4 + 2] * m[i * 4 + 2]);
    bool ortho = m[12] == 0 && m[13] == 0 && m[14] == 0 && m[15] == 1 && n[0] > 0 && n[1] > 0 && n[2] > 0;
    for (int i = 0; i < 3 && ortho; i++) {
        const float *a = m + i * 4, *b = m + ((i + 1) % 3) * 4;
        ortho = fabsf(a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) < 0.02f * n[i] * n[(i + 1) % 3];
    }
    float d[3] = {m[8] / n[2], m[9] / n[2], m[10] / n[2]};
    if (d[1] > 0) d[0] = -d[0], d[1] = -d[1], d[2] = -d[2];  // (downward, from the light to the ground)
    sn.light = ortho && d[1] < -0.2f;
    if (sn.light) memcpy(sn.L, d, sizeof d), memcpy(sn.map, m, sizeof sn.map), sn.map_at = sn.frame;
}
static void draw_log(CmdRec *r, bool indexed) {
    static int64_t at[16], frames = 1, cur = -1;
    static int nat = -1, n;
    static const NvnTexture *last_depth;
    if (nat < 0) {
        const char *e = getenv("LARECOMP_VR_DRAWLOG");
        nat = 0;
        for (const char *p = e; p && *p && nat < 16;) {
            at[nat++] = strtoll(p, (char **)&p, 10);
            while (*p == ',' || *p == ' ') p++;
        }
        if ((e = getenv("LARECOMP_VR_DRAWLOG_FRAMES")) && atoll(e) > 0) frames = atoll(e);
    }
    int64_t f = (int64_t)renderer_exec_frame();
    bool in = false;
    for (int i = 0; i < nat && !in; i++) in = f >= at[i] && f < at[i] + frames;
    if (!in || g_eye != 0) return;
    bool on = seen_on();
    if (f != cur) {
        cur = f, n = 0, last_depth = NULL;
        float a[3] = {0}, zl[3], zh[3], off[2] = {0}, black = 0;
        bool room, zone, ta = stereo_table(a, &room, &zone, zl, zh), fd = edge_fade_disc(off, &black);
        LOG("[drawlog] f%lld head: seen %d anchor %d %.3f %.3f %.3f fade %d off %.3f %.3f black %.3f light %d %.4f %.4f %.4f ylo %.2f scene %u\n",
            (long long)f, sn.on, ta, a[0], a[1], a[2], fd, off[0], off[1], black, sn.light, sn.L[0], sn.L[1], sn.L[2], sn.ylo, wx_scene_w);
        const CamRef *e[2];
        if (cam_override_eye_refs((uint64_t)f, &e[0], &e[1]))
            for (int k = 0; k < 2; k++) {
                const float *m = e[k]->VP;
                LOG("[drawlog] f%lld eye%d: pos %.4f %.4f %.4f vp %.7g %.7g %.7g %.7g %.7g %.7g %.7g %.7g %.7g %.7g %.7g %.7g %.7g %.7g %.7g %.7g\n",
                    (long long)f, k, e[k]->eye[0], e[k]->eye[1], e[k]->eye[2], m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10],
                    m[11], m[12], m[13], m[14], m[15]);
            }
    }
    if (n++ >= 8000) return;
    bool tw = false;
    int nc = 0;
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) nc++, tw |= vk_tex_twinned(st.rt.color[i]);
    if (st.rt.depth) tw |= vk_tex_twinned(st.rt.depth);
    int kind = !tw ? 0 : !nc ? 1 : 2;
    const NvnTexture *tg = nc && st.rt.color[0] ? st.rt.color[0] : st.rt.depth;
    if (kind == 0 && !nc && st.rt.depth && st.rt.depth != last_depth) {  // (a shared depth-only pass: its blocks)
        last_depth = st.rt.depth;
        for (int i = 0; i < 18; i++) {
            Range u = st.ubuf[0][i];
            if (!u.addr || u.size < 64) continue;
            const float *v = (const float *)(uintptr_t)u.addr;
            LOG("[drawlog] f%lld pass %ux%u block %d size %llu: %.5g %.5g %.5g %.5g / %.5g %.5g %.5g %.5g / %.5g %.5g %.5g %.5g / %.5g %.5g %.5g %.5g\n",
                (long long)f, st.rt.depth->width, st.rt.depth->height, i, (unsigned long long)u.size, v[0], v[1], v[2], v[3], v[4], v[5], v[6],
                v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15]);
        }
    }
    uint64_t fs = st.program && st.program->stages[1].code_addr ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(st.program->stages[1].code_addr + 0x30), 0x200) : 0;
    char b[512];
    int l = snprintf(b, sizeof b, "[drawlog] f%lld d k%d w%u nc%d fs %016llx inst %llu n %llu ix %d bl %d ds %d%d s4 %llu", (long long)f, kind,
                     tg ? tg->width : 0, nc, (unsigned long long)fs, (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[2],
                     indexed, st.color_state[0] & 1, st.ds[0], st.ds[1], (unsigned long long)(st.ubuf[0][4].addr ? st.ubuf[0][4].size : 0));
    float lo[3], hi[3];
    if (ring_world_box(r, indexed, lo, hi))
        l += snprintf(b + l, sizeof b - l, " box %d %.2f %.2f %.2f %.2f %.2f %.2f", ring_box_palette | ring_box_origin << 1, lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
    else l += snprintf(b + l, sizeof b - l, " box -");
    if (on) snprintf(b + l, sizeof b - l, " class %d", ring_class(r, indexed, kind));
    LOG("%s\n", b);
}

// 0 core, 1 ring, 2 ring that casts, 3 past the EXTENT box, 4 / 5 unseen (above), 6 a ring draw no eye sees. The memo
// holds where the draw lies (its box against the frame's footprint and box), which every pass finds alike
static int ring_class(CmdRec *r, bool indexed, int kind) {
    extern int vr_ring_class(const float lo[3], const float hi[3], uint64_t frame);
    extern bool vr_ring_on(void);
    uint64_t inst = indexed ? r->x[6] : r->x[4];
    if (inst > 1 || !st.ubuf[0][2].addr) return 0;  // (instanced: grass and the like stay core)
    if (kind == 2 && (st.color_state[0] & 1)) return 0;  // (blended: decals, effects)
    enum { RC = 4096 };
    static struct { uint64_t key, frame; int8_t c; } rc[RC];
    uint64_t frame = renderer_exec_frame();
    uint64_t key = ((st.ubuf[0][2].addr * 0x9E3779B97F4A7C15ull) ^ (r->x[3] * 0xBF58476D1CE4E5B9ull) ^ st.vbuf[0].addr ^ (r->x[2] << 40)) | 1;
    int ph = ring_phase(frame);
    bool eye = kind != 0;
    if (ph != RP_NONE && eye) key ^= 0xD6E8FEB86659FD93ull;  // (around a capture the eyes' passes and the shared ones sort apart)
    if (ph == RP_NONE && eye && seen_on()) key ^= 0x5851F42D4C957F2Dull;  // (the shared passes, the casters, are sorted by their shadow)
    uint32_t k = (uint32_t)(key ^ key >> 29) & (RC - 1);
    int c;
    if (rc[k].key == key && rc[k].frame == frame) c = rc[k].c;
    else {
        float lo[3], hi[3];
        bool box = ring_world_box(r, indexed, lo, hi);
        // (the frame before the wide culling: the draws from half a margin inside the footprint on, so that one the
        // footprint moves away from in the frames that follow is known by then)
        if (ph == RP_LEARN) {
            if (box && ring_box_class(lo, hi, frame, -RING_MARGIN * 0.5f)) ring_known_draw(r, lo, hi, eye, true);
            c = 0;
        } else if (ph != RP_NONE) {
            c = 0;
            if (box && ring_box_class(lo, hi, frame, 0.0f) && !ring_known_draw(r, lo, hi, eye, false)) {
                c = vr_ring_on() && vr_ring_class(lo, hi, frame) == 3 ? 3 : 1;
                if (eye) ring_added++;
            }
        } else {
            bool so = seen_on() && box && !ring_box_origin;
            c = box ? vr_ring_class(lo, hi, frame) : 0;
            if (c && !eye && sn.far_) c = 0;  // (the far draws: what casts is what casts with Surroundings off)
            if (!c && so) c = eye ? seen_class_eye(lo, hi, ring_box_palette) : seen_class_shadow(lo, hi, ring_box_palette);
            else if (c == 1 && so && sn.far_ && seen_class_eye(lo, hi, ring_box_palette)) c = 6;
        }
        rc[k].key = key, rc[k].frame = frame, rc[k].c = (int8_t)c;
    }
    // only room geometry is left out past the box; characters, props and sprites still draw. Which it is, a colour pass
    // can tell (block 4 is the draw's own there); the depth-only passes leave both out alike
    if (c == 3 && kind == 2) {
        uint64_t s4 = st.ubuf[0][4].addr ? st.ubuf[0][4].size : 0;
        if (!(s4 == 912 || s4 == 928)) c = 1;
    }
    return c;
}
// (LARECOMP_VR_RING_DUMP=<frame>[,<frames>], eye 0; a draw the early route took shows the fragment shader of the draw before it)
static void ring_dump(CmdRec *r, bool indexed, int kind, int c) {
    static int64_t at = -2, frames = 1, cur = -1;
    static int n;
    if (at == -2) {
        const char *e = getenv("LARECOMP_VR_RING_DUMP"), *cm = e ? strchr(e, ',') : NULL;
        at = e ? atoll(e) : -1;
        if (cm && atoll(cm + 1) > 0) frames = atoll(cm + 1);
    }
    int64_t f = (int64_t)renderer_exec_frame();
    if (at < 0 || g_eye != 0 || f < at || f >= at + frames) return;
    if (f != cur) cur = f, n = 0;
    if (n >= 3000) return;
    if (!n++) {
        extern bool vr_cull_core_box(float lo[3], float hi[3]);
        float lo[3] = {0}, hi[3] = {0};
        bool ok = vr_cull_core_box(lo, hi);
        LOG("[ringdump] frame %lld core %d x %.2f..%.2f z %.2f..%.2f\n", (long long)f, ok, lo[0], hi[0], lo[2], hi[2]);
    }
    char b[512];
    int l = snprintf(b, sizeof b, "[ringdump] f%lld kind %d class %d fs %016llx inst %llu n %llu blend %d depth %d/%d/%d |", (long long)f, kind, c,
                     (unsigned long long)g_cur_fs_hash, (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[2],
                     st.color_state[0] & 1, st.ds[0], st.ds[1], st.ds[2]);
    for (int i = 1; i < 5 && l < (int)sizeof b - 48; i++)
        if (st.ubuf[0][i].addr) l += snprintf(b + l, sizeof b - l, " s%d:%llu", i, (unsigned long long)st.ubuf[0][i].size);
    float lo[3], hi[3];
    if (ring_bounds(r, indexed, lo, hi) && l < (int)sizeof b - 96)
        l += snprintf(b + l, sizeof b - l, " | local %.1f,%.1f,%.1f..%.1f,%.1f,%.1f", lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
    if (ring_world_box(r, indexed, lo, hi) && l < (int)sizeof b - 64)
        l += snprintf(b + l, sizeof b - l, " world x %.1f..%.1f z %.1f..%.1f", lo[0], hi[0], lo[2], hi[2]);
    LOG("%s\n", b);
}
// (the draws the eyes cannot see) class 4 / 5 in a pass of this kind into target t: left out of the eyes' full-size passes
// (4 and 5) and of the shared depth-only ones the size of a shadow map (5, seen_light's). The eyes' smaller passes keep
// them: their camera is not known here.
static bool seen_skip(int kind, int nc, int c, const NvnTexture *t) {
    bool skip = c == 6 || (kind == 0 ? !nc && c == 5 && t && t->width >= 1024 : t && t->width == wx_scene_w);
    sn.n[kind][skip]++;
    return skip;
}
// On Adreno (the Steam Frame; LARECOMP_VR_PREPASS=1 keeps it there, 0 leaves it out everywhere) the eyes' full-size depth
// pre-pass is left out for every draw, not the ring draws alone. The colour pass then draws in the game's order, its EQUAL tests
// LESS_OR_EQUAL with depth write as a ring draw's are: a pass over the geometry less against what is shaded twice (on the Frame
// 0.45 ms a picture less in Mabe, and less for the render thread). The smaller eye passes keep their own.
static bool g_pre_leq;  // this draw: in an eye's full-size colour pass, the pre-pass left out
static bool prepass_off(void) {
    static int off = -1;
    if (off < 0) {
        const char *e = getenv("LARECOMP_VR_PREPASS");
        off = e ? atoi(e) == 0 : g_vk.props.vendorID == 0x5143;
        LOG("[stereo] the eyes' full-size depth pre-pass is %s%s\n", off ? "left out" : "drawn", e ? " (LARECOMP_VR_PREPASS)" : "");
    }
    return off && g_eye >= 0 && st.rt.depth && wx_scene_w && st.rt.depth->width == wx_scene_w && vk_tex_twinned(st.rt.depth);
}
// (LARECOMP_VR_WATER_LAZY) the game's 704 x 396 passes hold what is seen through water, drawn every frame outdoors whether water is
// drawn or not. With no draw reading them for WATER_KEEP frames their draws are left out (the clears stay) until one does again: that
// frame's water shows the cleared image, once: at the edge of the view, as a draw counts as seen a little before it is. Decided
// once a frame, so an in-between leaves out what its frame did.
#define WATER_KEEP 30
static struct { uint64_t frame, read; bool skip; } wtr;
static bool water_target(const NvnTexture *t) { return t && t->width == 704 && t->height == 396; }
static bool water_skip(void) {
    if (g_eye < 0) return false;
    if (!g_interp_replaying) {
        uint64_t f = renderer_exec_frame();
        if (f != wtr.frame) {
            bool was = wtr.skip;
            wtr.frame = f, wtr.skip = vr_saving(VR_WATER_LAZY) && f > wtr.read + WATER_KEEP;
            static int log = -1;
            if (log < 0) log = getenv("LARECOMP_VR_WATER_LOG") != NULL;
            if (log && was != wtr.skip) LOG("[diet] water's pass %s (frame %llu)\n", wtr.skip ? "left out" : "drawn", (unsigned long long)f);
        }
    }
    return wtr.skip && water_target(st.rt.depth) && vk_tex_twinned(st.rt.depth);
}
// a draw into a larger target: does it read them? (after the draws nobody sees are left out: Mabe has water in its lists, out of view)
static void water_note(const Prog *pr) {
    if (g_eye < 0 || wtr.read == wtr.frame || water_target(st.rt.depth) || water_target(st.rt.ncolor ? st.rt.color[0] : NULL)) return;
    for (int i = 0; i < pr->fi->ntex; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        if (water_target(t) && t->backend && ((TexBackend *)t->backend)->gpu_owned) { wtr.read = wtr.frame; return; }
    }
}
static bool ring_route_(CmdRec *r, bool indexed, int log);
static bool ring_route(CmdRec *r, bool indexed) {  // true: skip this draw
    extern bool vr_ring_on(void);
    g_ring_leq = false;
    g_pre_leq = st.rt.ncolor && prepass_off();
    if (water_skip()) return true;
    static int log = -1;  // (vr_ring_on is read per draw: the VR tab's Surroundings row switches it live)
    if (log < 0) log = getenv("LARECOMP_VR_RING_LOG") != NULL;
    if (g_eye < 0 || !(vr_ring_on() || ring_phase(renderer_exec_frame()) != RP_NONE || seen_on())) return false;
    if (!log) return ring_route_(r, indexed, 0);
    uint64_t t0 = SDL_GetTicksNS();
    bool skip = ring_route_(r, indexed, 1);
    ring_ns[g_eye] += SDL_GetTicksNS() - t0;
    return skip;
}
static bool ring_route_(CmdRec *r, bool indexed, int log) {
    bool tw = false;
    int nc = 0;
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) nc++, tw |= vk_tex_twinned(st.rt.color[i]);
    if (st.rt.depth) tw |= vk_tex_twinned(st.rt.depth);
    int kind = !tw ? 0 : !nc ? 1 : 2;  // shared / an eye's depth-only pass / an eye's colour pass
    int c = ring_class(r, indexed, kind);
    if (c >= 4) return seen_skip(kind, nc, c, nc ? st.rt.color[0] : st.rt.depth);
    bool skip = (kind == 0 && !nc && (c == 1 || c == 3)) || (kind == 1 && c >= 1) || (kind == 2 && c == 3);  // (shared: depth-only ones, the casters)
    if (kind == 2 && c >= 1 && ring_phase(renderer_exec_frame()) == RP_WIDE) skip = true;  // (Backdrop: only the capture frame draws them)
    static int lowres = -1;  // LARECOMP_VR_RING_LOWRES=0: ring draws stay out of the eyes' smaller colour passes too (default
                             // for the Surroundings' far draws; 1: drawn there)
    if (lowres < 0) lowres = !getenv("LARECOMP_VR_RING_LOWRES") ? 2 : atoi(getenv("LARECOMP_VR_RING_LOWRES")) != 0;
    if ((!lowres || (lowres == 2 && sn.far_)) && kind == 2 && c >= 1 && wx_scene_w && st.rt.color[0] && st.rt.color[0]->width * 4 < wx_scene_w * 3) skip = true;
    g_ring_leq = kind == 2 && c >= 1;
    ring_dump(r, indexed, kind, c);
    if (log) {
        static uint64_t hist[2][3][6][2], hframe;
        uint64_t f = renderer_exec_frame();
        if (f != hframe) {
            if (hframe % 300 == 0) {
                LOG("[ring] frame %llu: classification %.3f + %.3f ms (eye 0 + 1), %llu vertex boxes made, %llu skipped early "
                    "(not in the counts below), %llu stale memos so far; (kind: class core/ring/cast/beyond, drawn+skipped):", (unsigned long long)hframe,
                    ring_ns[0] / 1e6, ring_ns[1] / 1e6, (unsigned long long)ring_boxes, (unsigned long long)ring_early_n,
                    (unsigned long long)ring_memo_stale);
                static const char *kn[3] = {"shared", "eye depth-only", "eye colour"};
                for (int e = 0; e < 2; e++)
                    for (int kk = 0; kk < 3; kk++)
                        LOG(" | e%d %s %llu/%llu+%llu/%llu+%llu/%llu+%llu", e, kn[kk], (unsigned long long)hist[e][kk][0][0],
                            (unsigned long long)hist[e][kk][1][0], (unsigned long long)hist[e][kk][1][1],
                            (unsigned long long)hist[e][kk][2][0], (unsigned long long)hist[e][kk][2][1],
                            (unsigned long long)hist[e][kk][3][0], (unsigned long long)hist[e][kk][3][1]);
                LOG("\n");
            }
            memset(hist, 0, sizeof hist), hframe = f, ring_ns[0] = ring_ns[1] = ring_boxes = ring_early_n = 0;
        }
        hist[g_eye][kind][c][skip]++;
    }
    return skip;
}
static uint64_t prof_tp_;
static void diet_copy(NvnTexture *src, NvnTexture *dst);
// (VR pass diet, vr_diet.c: the tilt-shift) the draw's verdict: true = left out; else it may draw into another target
static bool diet_draw(Prog *pr, uint64_t last_hash) {
    NvnTexture *tx[4] = {0};
    int nt = pr->fi->ntex < 4 ? pr->fi->ntex : 4;
    for (int i = 0; i < nt; i++) tx[i] = shader_texture_object(1, &pr->fi->tex[i]);
    // (not moved: blending that keeps any of the target - destination factors other than ZERO (1), source
    // factors DST_* / SRC_ALPHA_SATURATE (7-11), MIN / MAX (4, 5) -, a view, already redirected)
    // (a target without alpha - B10G11R11, R / RG formats - keeps nothing through the alpha factors)
    const uint8_t *bf = st.blend[0];
    VkFormat cf = st.rt.ncolor && st.rt.color[0] ? vk_format(st.rt.color[0]->format) : VK_FORMAT_UNDEFINED;
    bool no_alpha = cf == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || cf == VK_FORMAT_R8_UNORM || cf == VK_FORMAT_R8G8_UNORM ||
                    cf == VK_FORMAT_R16_SFLOAT || cf == VK_FORMAT_R16G16_SFLOAT || cf == VK_FORMAT_R32_SFLOAT ||
                    cf == VK_FORMAT_R32G32_SFLOAT || cf == VK_FORMAT_R5G6B5_UNORM_PACK16;
    bool keeps = (st.color_state[0] & 1) && (bf[2] != 1 || (bf[1] >= 7 && bf[1] <= 11) || bf[5] == 4 || bf[5] == 5 ||
                                             (!no_alpha && (bf[4] != 1 || (bf[3] >= 7 && bf[3] <= 11) || bf[6] == 4 || bf[6] == 5)));
    const NvnTextureView *cv = &st.rt.cview[0];  // (a view of the whole level 0 / layer 0 in the texture's format: dropped)
    bool view = st.rt.has_cview[0] && (((cv->setmask & 1) && cv->base_level) || ((cv->setmask & 2) && cv->min_layer) ||
                                       ((cv->setmask & 4) && st.rt.color[0] && cv->format != st.rt.color[0]->format));
    bool fixed = keeps || st_redirected || view;
    DietAct da = vr_diet_draw(last_hash, g_eye, st.rt.ncolor ? st.rt.color[0] : NULL, fixed, nt, tx);
    if (da.copy_from) diet_copy(da.copy_from, da.copy_to);
    if (da.act == DIET_SKIP) return true;
    if (da.act == DIET_REDIRECT) {  // (into the composite's target)
        st_rt_saved = st.rt;
        st_redirected = true;
        st.rt.color[0] = da.into;
        st.rt.has_cview[0] = 0;
        memset(&st.rt.cview[0], 0, sizeof st.rt.cview[0]);
        st.rt_dirty = true;
    }
    return false;
}
// (ring draws) the early route: a ring draw in a depth-only pass (the shared casters, an eye's pre-pass) is skipped at the
// top of draw_, before the program lookup and the per-draw bookkeeping, which matter only for passes with colour
// targets. What a skipped draw must still leave behind is done here: the frame's first scene camera (cam_override's
// latch, whose address the stereo patch matches, widescreen's and the weather's), the weather's scene depth, the
// latest twinned depth (stereo_composite), the interior backdrop seen, eye 1's counters and, while there is snow, the
// pre-pass signatures (snow_cover_check: the colour pass gives ring level draws their snow by them). Frame
// interpolation (logging or replay, the VR mode's in-betweens) notes a skipped draw's key: a replay's cursor stays with
// the frame's draws whichever of them its own views skip (one the replay draws and the frame skipped has no logged
// uniforms: guest memory as it is).
// The draw's identity across frames (renderer.m's key)
static uint64_t interp_key(CmdRec *r, bool indexed) {
    static int kmask = -1;  // LARECOMP_INTERP_KEY=<mask> (renderer.m)
    if (kmask < 0) kmask = getenv("LARECOMP_INTERP_KEY") ? atoi(getenv("LARECOMP_INTERP_KEY")) : 37;
    uint64_t args[7];
    memcpy(args, r->x, sizeof args);
    if (indexed && !(kmask & 2)) args[3] = 0;
    NvnTexture *kt = st.rt.ncolor ? st.rt.color[0] : st.rt.depth;
    uint64_t key = (kmask & 1) ? hmix(1469598103934665603ull, args, sizeof args) : 1469598103934665603ull;
    uint64_t ids[5] = {(kmask & 4) ? st.program->stages[0].code_addr : 0, (kmask & 4) ? st.program->stages[1].code_addr : 0,
                       (kmask & 8) ? st.vbuf[0].addr : 0, (kmask & 16) ? (uint64_t)(uintptr_t)kt : 0,
                       (kmask & 32) && kt ? (uint64_t)kt->format << 32 | (st.rt.ncolor ? 0 : 1u << 31) | (kt->height ? kt->width * 16 / kt->height : 0) : 0};
    return hmix(key, ids, sizeof ids);
}
static bool ring_early(CmdRec *r, bool indexed) {
    extern bool vr_ring_on(void);
    static int log = -1;
    if (log < 0) log = getenv("LARECOMP_VR_RING_LOG") != NULL;
    if (g_eye < 0 || !st.rt.depth) return false;
    bool no_pre = (st.ds[1] && prepass_off()) || water_skip();
    if (!(vr_ring_on() || ring_phase(renderer_exec_frame()) != RP_NONE || seen_on() || no_pre)) return false;
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) return false;
    uint64_t t0 = log ? SDL_GetTicksNS() : 0;
    bool tw = vk_tex_twinned(st.rt.depth);
    if (!tw && sn.on) seen_light();  // (a shared depth-only pass: the shadow map, drawn from the light)
    int c = ring_class(r, indexed, tw ? 1 : 0);
    bool skip = c >= 4 ? seen_skip(tw ? 1 : 0, 0, c, st.rt.depth) : tw ? c >= 1 : (c == 1 || c == 3);
    skip |= no_pre;
    ring_dump(r, indexed, tw ? 1 : 0, c);
    if (skip) {
        if (g_interp_log) interp_draw(interp_key(r, indexed), true);
        if (tw) note_depth();
        if (g_eye == 1) eye1_skip_rt();  // (its counters)
        Range s5 = st.ubuf[0][5];
        if (s5.addr && s5.size == 320) {
            extern void widescreen_scene_ubo(const float *u, uint64_t size);
            uint64_t f = renderer_exec_frame();
            widescreen_scene_ubo((const float *)(uintptr_t)s5.addr, s5.size);
            if (cam_override_active()) cc_latch((const float *)(uintptr_t)s5.addr, s5.addr, s5.size, f);
            weather_scene_camera((const float *)(uintptr_t)s5.addr, s5.size, f);
            if (st.rt.depth->width >= 640 && renderer_format_is_depth(st.rt.depth->format))
                wx_depth = st.rt.depth, wx_depth_frame = f, wx_zn = st.depth_range[0][0], wx_zf = st.depth_range[0][1],
                wx_dm1 = nvn_depth_mode() == 0;
        }
        static uint64_t last_fs, last_hash;  // (draw_'s fragment-shader hash, for the backdrop check)
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) last_fs = fs, last_hash = fs ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200) : 0;
        extern void widescreen_backdrop_seen(uint64_t hash);
        if (last_hash) widescreen_backdrop_seen(last_hash);
        if (weather_snow_on() || sc_frame == renderer_exec_frame()) snow_cover_check(r, indexed, NULL);  // (no colour: no program use)
    }
    if (log) {
        ring_ns[g_eye] += SDL_GetTicksNS() - t0;
        if (skip) ring_early_n++;
    }
    return skip;
}
// (LARECOMP_VR_COLOR_EARLY=0: off) the same for the eyes' full-size colour pass: a draw no eye sees (class 4, 6) is left out
// before its program lookup, storage copies and texture checks. ring_route left it out only after those. Its program must
// have come that way once (ce_note), so that it is built before the draw comes into view, as before. While there is snow
// every draw goes the long way (snow_cover_check needs the program).
static struct { uint64_t key, hash; } ce_prog[1024];
static bool color_early_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VR_COLOR_EARLY"); on = !e || atoi(e) != 0; }
    return on;
}
static uint64_t ce_key(void) {
    uint64_t ids[4] = {st.program->stages[0].code_addr, st.program->stages[1].code_addr, st.rt.color[0]->format, key_gen};
    return hmix(1469598103934665603ull, ids, sizeof ids) | 1;
}
static bool ce_target(void) {  // eye 0's full-size scene colour and depth, depth tested, nothing blended
    NvnTexture *c = st.rt.ncolor ? st.rt.color[0] : NULL, *d = st.rt.depth;
    return g_eye == 0 && c && d && st.ds[0] && !(st.color_state[0] & 1) && wx_scene_w && c->width == wx_scene_w && d->width == wx_scene_w &&
           vk_tex_twinned(c) && vk_tex_twinned(d) && !renderer_texture_presented(c);
}
static void ce_note(void) {  // (ring_route left this draw out, its program is built)
    if (!color_early_on() || !ce_target()) return;
    uint64_t k = ce_key();
    uint32_t i = (uint32_t)(k ^ k >> 32) & 1023;
    ce_prog[i].key = k, ce_prog[i].hash = g_cur_fs_hash;
}
static bool color_early(CmdRec *r, bool indexed) {
    if (!color_early_on() || !ce_target() || g_debug_frame || cam_override_logging() || !seen_on()) return false;
    uint64_t f = renderer_exec_frame(), k = ce_key();
    if (weather_snow_on() || sc_frame == f) return false;
    uint32_t i = (uint32_t)(k ^ k >> 32) & 1023;
    if (ce_prog[i].key != k || vr_diet_wants(ce_prog[i].hash, st.rt.color[0])) return false;
    int c = ring_class(r, indexed, 2);  // (memoised: ring_route finds the same for a draw that stays)
    if (c < 4 || !seen_skip(2, 1, c, st.rt.color[0])) return false;
    if (g_interp_log) interp_draw(interp_key(r, indexed), false);
    note_depth();
    // (what the draw leaves behind on the long way: the cameras, the weather's depth, the backdrop seen)
    extern void widescreen_scene_ubo(const float *u, uint64_t size);
    extern void widescreen_backdrop_seen(uint64_t hash);
    Range s5 = st.ubuf[0][5], s1 = st.ubuf[0][1];
    uint64_t s4 = st.ubuf[0][4].addr ? st.ubuf[0][4].size : 0;
    bool cam = s5.addr && s5.size == 320, depth = st.rt.depth->width >= 640 && renderer_format_is_depth(st.rt.depth->format);
    bool level = !cam && depth && (s4 == 912 || s4 == 928) && s1.addr && s1.size == 1024;
    if (ce_prog[i].hash) widescreen_backdrop_seen(ce_prog[i].hash);
    if (s5.addr) {
        widescreen_scene_ubo((const float *)(uintptr_t)s5.addr, s5.size);
        if (cam_override_active()) cc_latch((const float *)(uintptr_t)s5.addr, s5.addr, s5.size, f);
    }
    if (cam) weather_scene_camera((const float *)(uintptr_t)s5.addr, s5.size, f);
    if (level) weather_scene_vp((const float *)(uintptr_t)s1.addr, f);
    if ((cam && depth) || level)
        wx_depth = st.rt.depth, wx_depth_frame = f, wx_zn = st.depth_range[0][0], wx_zf = st.depth_range[0][1], wx_dm1 = nvn_depth_mode() == 0;
    early_n[0]++;
    return true;
}
// (an in-between) a draw into shared targets, which ib_skip_rt leaves out anyway: before its program lookup. The window's own
// draws go the long way (the composite and the HUD get other targets there).
static bool shared_early(CmdRec *r, bool indexed) {
    if (!g_interp_replaying || g_eye != 0 || !color_early_on() || (st.rt.depth && vk_tex_twinned(st.rt.depth))) return false;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && (st.rt.color[i] == g_hud_win || renderer_texture_presented(st.rt.color[i]))) return false;
    if (!ib_skip_rt(0)) return false;
    if (g_interp_log) interp_draw(interp_key(r, indexed), st.rt.ncolor == 0);  // (the cursor steps over it)
    early_n[1]++;
    return true;
}
// (multiview pass) the program for this draw: the base one when nothing it reads differs per eye, else its multiview
// variant (ShaderKey.mv: per-view cbufs, both eyes' layers of the twins it samples). Sets g_mv_bits, g_tex_amask and
// g_mvp. NULL: the variant is still building (the draw is skipped, as any first use).
static Prog *mv_program(Prog *pr, const ShaderKey *vkey, const ShaderKey *fkey) {
    static int prog_on = -1;  // LARECOMP_MV_PROG=0 (cost tests only): the base programs everywhere - eye 1 gets eye 0's camera
    if (prog_on < 0) prog_on = !getenv("LARECOMP_MV_PROG") || atoi(getenv("LARECOMP_MV_PROG")) != 0;
    if (!prog_on) return pr;
    uint32_t amask = 0, bits[2] = {0, 0};
    for (int i = 0; i < pr->fi->ntex; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        if (!t || !vk_b_layered(t->backend)) continue;
        if (i < 24 && pr->fi->tex[i].type == TEXTYPE_2D && !pr->fi->tex[i].is_image) amask |= 1u << i;
        else if (mvs.bad_tex++ < 8)
            LOG("[mv] fragment texture %d (type %d) is a twin a multiview program can't sample per eye: eye 0's in both\n", i, pr->fi->tex[i].type);
    }
    for (int i = 0; i < pr->vi->ntex; i++) {
        NvnTexture *t = shader_texture_object(0, &pr->vi->tex[i]);
        if (t && vk_b_layered(t->backend) && mvs.bad_tex++ < 8) LOG("[mv] a vertex shader samples a twin: eye 0's in both\n");
    }
    if (cam_override_active())
        for (int sg = 0; sg < 2; sg++) {
            const ShaderInfo *si = sg ? pr->fi : pr->vi;
            for (int k = 3; k < 18; k++) {
                if (!((si->cbuf_mask >> k) & 1)) continue;
                Range r;
                uint64_t size;
                VkSpan sp;
                if (!cbuf_range(sg, si, k, &r, &size) || !cam_sub(sg, r, size, 0, &sp)) continue;
                uint64_t stride = (uint64_t)si->cbuf_mv_rows[k] * 16;
                if (!stride || size > stride || stride + size > 65536) {
                    if (mvs.bad_cb++ < 8) LOG("[mv] camera block cbuf %d (stage %d, %llu bytes) can't take a second eye's copy\n", k, sg, (unsigned long long)size);
                    continue;
                }
                if (k > 10) {  // (ShaderKey.mv: a mask of cbufs 3-10)
                    if (mvs.bad_cb++ < 8) LOG("[mv] camera block cbuf %d (stage %d) is past the multiview key's mask: eye 0's in both\n", k, sg);
                    continue;
                }
                bits[sg] |= 1u << k;
            }
        }
    if (!amask && !bits[0] && !bits[1]) { mvs.baseprog++; return pr; }
    ShaderKey vk2 = *vkey, fk2 = *fkey;
    vk2.mv = (uint8_t)(bits[0] >> 3), fk2.mv = (uint8_t)(bits[1] >> 3);  // (the stage's per-eye cbufs: constant-index reads)
    for (int b = 0; b < 3; b++) vk2.tex_amask[b] = fk2.tex_amask[b] = (uint8_t)(amask >> (b * 8));
    Prog *mp = get_program(st.program, &vk2, &fk2);
    int ps = mp ? atomic_load(&mp->state) : 2;
    if (ps == 2) {
        static int nlog;
        if (nlog++ < 8) LOG("[mv] a multiview program failed (%s): the base one, eye 0's view in both\n", mp && mp->fi ? mp->fi->error : "?");
        mvs.baseprog++;
        return pr;
    }
    if (ps != 1) { mvs.building++; return NULL; }
    g_mv_bits[0] = bits[0], g_mv_bits[1] = bits[1], g_tex_amask = amask, g_mvp = true;
    mvs.mvprog++;
    return mp;
}

// ---- the scene's last passes in one (docs/af/PASSES.md "The last passes in one"; post_fold.h). The game ends its picture with three
// full-size passes: the scene times its two AO maps, that plus the glow, the tonemap (into the eyes' output: stereo_composite). On a
// tiled GPU each is a load, a store and a texture read of the whole eye. LARECOMP_VR_POST_FOLD: the first two wait, and the tonemap draws
// all three (its own shader with the others' reads in it). Whatever else reads or writes their targets, or writes what they read, before
// that gets them drawn first, as does a read later, until what they read is written again (a pause screen shows the last picture). A
// target left out is noted (POST_LOST): it holds an older picture until it is written whole again; a read of it is logged and ends the saving. =2 (a test): they wait and are then always drawn.
// LARECOMP_VR_POST_REUSE: an in-between of a frame drawn so leaves out the AO's and the glow's own passes and their copies (POST_CHAIN:
// their targets, learned from the frame's draws; one that anything else reads is not: POST_OTHER) and takes the frame's, each read
// turned by the head's rotation between the two views. =2 (a test): not turned.
#define FS_AO_APPLY 0xbbb2410a6d696a78ull   // t0, t1: the AO at 480 x 270 and 240 x 135, t2: the scene
#define FS_GLOW_ADD 0x5bcc5bba74542b30ull   // t0: the glow, t1: the scene with its AO; cbuf 6: its strength
#define FS_TONEMAP 0xca3fbe0c31ec2974ull    // t0: that
#define FS_AO 0xd7fe0c3e3c480af7ull         // t0: the depth at 480 x 270
#define FS_BLUR 0x589f0038ffc39255ull       // (the AO's and the glow's)
#define FS_GLOW_IN 0xf2f5df1c1be118a0ull    // t0: the scene at half size
#define FS_GLOW_UP 0x6d74240865f058e4ull
#define POST_REC 32  // (a held draw's command, in words)
typedef struct { __typeof__(st) s; uint64_t rec[POST_REC]; InterpAt at; HeldBlock u[HELD_BLOCKS]; bool indexed; } PostDraw;
static void draw_(CmdRec *r, bool indexed);
static struct {
    int n;               // waiting: 1 the AO's apply, 2 the glow's add too
    bool drawn;          // the tonemap has drawn them: t[] hold an older picture
    uint64_t frame;      // theirs
    PostDraw d[2];  // (with their uniform blocks as they were: the game writes its memory again for its next frames)
    NvnTexture *t[2], *in[4];  // their targets; what they read: the scene, the AO maps, the glow
    uint64_t h[4];       // (in's handles)
    float k[4];          // the glow's strength
    float rows[POST_ROWS][4];
    uint64_t ok_frame;   // the last frame drawn so, with its views: its in-betweens are too
    bool view;
    float V[2][16], P[2][16];
    bool off, making, swapped;
    uint64_t tex_was[4];
    uint64_t rest;       // not before this frame (something reads them after the tonemap)
    int late;            // frames in a row in which something did
    Prog *base, *fp;     // the tonemap's multiview program and the merged one made from it
    bool pipe;
    int slot0;
    struct { NvnTexture *s, *d; } cp[16];  // this frame's copies
    int ncp;
    uint64_t cp_frame;
    uint64_t n_drawn, n_ib, n_made, n_late, n_later, n_left[3];
} pf;
static const int k_post_slot[3] = {29, 30, 31};  // (the AO maps' and the glow's texture slots for the merged draw)
static const float *post_rows(void) { return pf.rows[0]; }
static uint64_t post_frame(void) { return renderer_exec_frame() - interp_replay_salt(); }  // (an in-between's: its frame's)
int vk_post_reuse_test = -1;  // (inbetween.c, LARECOMP_VR_POST_SHOT) for the next in-between: the reuse's mode
static int post_mode(int what, const char *env) {  // 0 off, 1 on, 2 the test
    static int v[2] = {-1, -1};
    int i = what == VR_POST_REUSE;
    if (v[i] < 0) v[i] = getenv(env) ? atoi(getenv(env)) : 1;
    if (i && vk_post_reuse_test >= 0 && g_interp_replaying) return vk_post_reuse_test;
    return vr_saving(what) ? v[i] : 0;
}
static uint8_t post_bits(const NvnTexture *t) { return t && t->backend ? ((TexBackend *)t->backend)->post : 0; }
static void post_set(NvnTexture *t, uint8_t on, uint8_t off) { if (t && t->backend) ((TexBackend *)t->backend)->post = (uint8_t)((((TexBackend *)t->backend)->post & ~off) | on); }
static void post_log(void) {
    uint64_t n = pf.n_drawn;
    if (n == 1 || n % 1200 == 0)
        LOG("[diet] last passes: %llu in one (and %llu of in-betweens), %llu drawn apart after all, %llu read after the tonemap; left out of in-betweens: draws %llu, clears %llu, copies %llu (frame %llu)\n",
            (unsigned long long)n, (unsigned long long)pf.n_ib, (unsigned long long)pf.n_made, (unsigned long long)pf.n_late, (unsigned long long)pf.n_left[0],
            (unsigned long long)pf.n_left[1], (unsigned long long)pf.n_left[2], (unsigned long long)post_frame());
}
static void post_forget(void) {  // what waited is not drawn: its targets hold an older picture
    for (int i = 0; i < pf.n; i++) post_set(pf.t[i], POST_LOST, POST_HELD);
    pf.n = 0, pf.drawn = false;
}
static void post_gone(const NvnTexture *t) {  // t is destroyed (NULL: every texture)
    bool ours = !t;
    for (int i = 0; i < 2; i++) ours |= t == pf.t[i];
    for (int i = 0; i < 4; i++) ours |= t == pf.in[i];
    if (ours) pf.n = 0, pf.drawn = false;
    if (!t) pf.base = pf.fp = NULL, pf.ncp = 0;
}
// what waits (or was drawn by the tonemap) is drawn into its own targets now, as the game asked
static void post_make(const char *why) {
    if (!pf.n || pf.making) return;
    static __typeof__(st) was;  // (too large for the stack to hold twice)
    was = st;
    uint64_t fs = g_cur_fs_hash;
    bool comp = wx_composite, mir = wx_mirror, back = pause_backdrop, red = st_redirected;
    float mw = g_mirror_w, ao = g_ao_taps;
    int n = pf.n;
    // (in a later frame - a screen that shows the last picture again, the scene not drawn anew - not logged: their records are the
    // old frame's, and that frame's in-betweens find the targets made)
    bool log = g_interp_log, later = pf.frame != post_frame();
    if (later) g_interp_log = false;
    if (pf.drawn) pf.n_late++; else pf.n_made++;
    if (pf.n_late + pf.n_made <= 8 || (later && pf.n_later++ < 4))
        LOG("[diet] last passes: frame %llu's drawn apart in frame %llu (%s)\n", (unsigned long long)pf.frame, (unsigned long long)post_frame(), why);
    pf.making = true;
    InterpAt at = interp_at();  // (their uniform blocks are logged, or read, as theirs: not the draw's that made this happen)
    for (int i = 0; i < n; i++) {
        if (g_interp_log) interp_at_set(pf.d[i].at, true);
        post_set(pf.t[i], 0, POST_HELD | POST_LOST);
        vk_end_pass();
        st = pf.d[i].s;
        st.rt_dirty = true;
        st_redirected = false;
        held_blocks = later ? pf.d[i].u : NULL;
        draw_((CmdRec *)pf.d[i].rec, pf.d[i].indexed);
        held_blocks = NULL;
    }
    vk_end_pass();
    if (g_interp_log) interp_at_set(at, false);
    g_interp_log = log;
    pf.making = false, pf.n = 0, pf.drawn = false;
    st = was;
    st.rt_dirty = true;
    st_redirected = red, wx_composite = comp, wx_mirror = mir, pause_backdrop = back, g_mirror_w = mw, g_ao_taps = ao, g_cur_fs_hash = fs;
}
static void post_lost_read(const NvnTexture *t) {
    if (pf.off) { post_set((NvnTexture *)t, 0, POST_LOST); return; }
    pf.off = true;
    post_set((NvnTexture *)t, 0, POST_LOST);
    LOG("[diet] a target of the last passes that was left out has been read (%ux%u, fs %016llx, frame %llu): they are drawn apart from now on\n", t->width,
        t->height, (unsigned long long)g_cur_fs_hash, (unsigned long long)post_frame());
}
static void post_not_ours(NvnTexture *t) {  // an AO or glow target that something else reads: in-betweens draw it
    static int n;
    post_set(t, POST_OTHER, POST_CHAIN);
    if (n++ < 8) LOG("[diet] in-betweens draw %ux%u fmt %#x themselves: fs %016llx reads it\n", t->width, t->height, t->format, (unsigned long long)g_cur_fs_hash);
}
static bool post_reader(uint64_t fs) {
    return fs == FS_AO || fs == FS_BLUR || fs == FS_GLOW_IN || fs == FS_GLOW_UP || fs == FS_AO_APPLY || fs == FS_GLOW_ADD || fs == FS_TONEMAP;
}
// a draw samples t, one of ours: held targets were seen to in post_draw
static void post_sampled(NvnTexture *t) {
    uint8_t b = post_bits(t);
    if (b & POST_LOST) post_lost_read(t);
    if ((b & POST_CHAIN) && !g_interp_replaying && !post_reader(g_cur_fs_hash)) post_not_ours(t);
}
static void post_read(NvnTexture *t, bool copy) {  // a copy or a dispatch reads t
    if (!post_bits(t)) return;
    if (pf.n && (t == pf.t[0] || t == pf.t[1])) post_make("read by a copy or a dispatch");
    if (post_bits(t) & POST_LOST) post_lost_read(t);
    if ((post_bits(t) & POST_CHAIN) && !copy && !g_interp_replaying) post_not_ours(t);  // (a copy: post_copied_on)
}
static void post_write(NvnTexture *t, bool whole) {  // t is written by a clear, a copy or an upload
    if (pf.n) {
        bool hit = (t == pf.t[0] || (pf.n == 2 && t == pf.t[1]));
        for (int i = 0; pf.n && i < (pf.n == 2 ? 4 : 3); i++) hit |= t == pf.in[i];
        if (hit && !pf.making) { if (pf.drawn) post_forget(); else post_make("written before the tonemap"); }
    }
    if (post_bits(t) & POST_LOST) { if (whole) post_set(t, 0, POST_LOST); else post_lost_read(t); }
}
// (in-betweens) a draw or a clear into t, or a copy into it (kind 0, 1, 2), that this frame's in-between leaves out
static bool post_reuse(const NvnTexture *t, int kind) {
    if (!g_interp_replaying || g_eye != 0 || pf.making || !(post_bits(t) & POST_CHAIN) || pf.off || pf.ok_frame != post_frame() || !pf.view ||
        !g_eye_full_depth[0] ||  // (without it the edge reads the AO's depth: stereo_eye_post)
        !post_mode(VR_POST_REUSE, "LARECOMP_VR_POST_REUSE"))
        return false;
    pf.n_left[kind]++;
    return true;
}
static void post_copy(NvnTexture *s, NvnTexture *d) {  // (a frame's copies: which of them only feed the AO and the glow)
    if (g_interp_replaying || g_eye != 0) return;
    uint64_t f = post_frame();
    if (f != pf.cp_frame) pf.cp_frame = f, pf.ncp = 0;
    if (s && d && pf.ncp < 16) pf.cp[pf.ncp].s = s, pf.cp[pf.ncp++].d = d;
    else if (s && (post_bits(s) & POST_CHAIN)) post_not_ours(s);  // (no room to follow it)
    if (s && d && pf.drawn && (post_bits(s) & POST_CHAIN) && !(post_bits(d) & POST_CHAIN)) post_not_ours(s);
}
static void post_copied_on(void) {  // (at the tonemap: every target of theirs is known) one that is copied to something else is not theirs alone
    for (int i = 0; pf.cp_frame == post_frame() && i < pf.ncp; i++)
        if ((post_bits(pf.cp[i].s) & POST_CHAIN) && !(post_bits(pf.cp[i].d) & POST_CHAIN)) post_not_ours(pf.cp[i].s);
}
static void post_chain(NvnTexture *t) { if (t && !(post_bits(t) & POST_OTHER)) post_set(t, POST_CHAIN, 0); }
static bool post_copied(const NvnTexture *t) {
    for (int i = 0; pf.cp_frame == post_frame() && i < pf.ncp; i++) if (pf.cp[i].d == t) return true;
    return false;
}
static void post_chain_in(NvnTexture *t) {  // t: a copy they start from, and that copy's source where it is one too (the depth: full -> half -> 480 x 270)
    if (!post_copied(t)) return;
    post_chain(t);
    for (int i = 0; i < pf.ncp; i++) if (pf.cp[i].d == t && post_copied(pf.cp[i].s)) post_chain(pf.cp[i].s);
}
static NvnTexture *post_tex(const Prog *pr, int i) { return i < pr->fi->ntex ? shader_texture_object(1, &pr->fi->tex[i]) : NULL; }
// a full-screen draw of the whole of a both-eyes target, nothing kept of what was there
static bool post_whole(const CmdRec *r) {
    const NvnTexture *t = st.rt.color[0];
    return st.rt.ncolor == 1 && t && t->backend && vk_b_layered(t->backend) && ((TexBackend *)t->backend)->image && !(st.color_state[0] & 1) &&
           (st.channel_mask & 7) == 7 && r->x[2] <= 6 && (!st.rt.depth || (!st.ds[0] && !st.ds[3])) && (!st.rt.has_cview[0] || view_plain(&st.rt.cview[0], t)) &&
           st.viewport[0][0] == 0 && st.viewport[0][1] == 0 && st.viewport[0][2] >= t->width && st.viewport[0][3] >= t->height &&
           st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)t->width &&
           (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)t->height && mv_rt_kind() == 1;
}
static void post_why(const char *why, int a, int b) {  // (the first few times) what keeps them apart
    static int n;
    if (n++ < 12) LOG("[diet] last passes: frame %llu%s: %s (%d %d)\n", (unsigned long long)post_frame(), g_interp_replaying ? ", an in-between" : "", why, a, b);
}
static bool post_hold(const CmdRec *r, bool indexed, const Prog *pr, int i) {
    if (r->size > sizeof pf.d[i].rec) { post_why("the command is too long", (int)r->size, i); return false; }
    int nb = 0;
    const ShaderInfo *in[2] = {pr->vi, pr->fi};
    memset(pf.d[i].u, 0, sizeof pf.d[i].u);
    for (int sg = 0; sg < 2; sg++)
        for (int k = 3; k < 18; k++) {
            Range b = st.ubuf[sg][k - 3];
            if (!(in[sg]->cbuf_mask & (1u << k)) || !b.addr) continue;
            HeldBlock *h = nb < HELD_BLOCKS ? &pf.d[i].u[nb++] : NULL;
            uint64_t size = b.size && b.size < sizeof h->b ? b.size : sizeof h->b;
            if (h) memcpy(h->b, (const void *)(uintptr_t)b.addr, size), h->size = (uint32_t)size, h->stage = sg, h->idx = k - 3;
            if (!h || (in[sg]->cbuf_size[k] ? in[sg]->cbuf_size[k] : 256) > size) post_why("a uniform block is not kept whole", (int)in[sg]->cbuf_size[k], (int)b.size);
        }
    NvnTexture *t = st.rt.color[0];
    memcpy(pf.d[i].rec, r, r->size);
    pf.d[i].s = st, pf.d[i].indexed = indexed, pf.d[i].at = interp_at();
    pf.t[i] = t, pf.n = i + 1, pf.drawn = false, pf.frame = post_frame();
    post_set(t, POST_HELD, POST_LOST);
    renderer_mark_gpu_owned(t);  // (a pass's bookkeeping, as if it had been drawn)
    renderer_texture_first_write(t);
    renderer_texture_level_fresh(t);
    renderer_texture_frame_fresh(t);
    if (pl_any()) pl_note("last passes: %06x waits", (unsigned)((uintptr_t)t & 0xffffff));
    return true;
}
// The merged program and its pipeline, made from the tonemap's as it is drawn (pp: its pipeline). Until both are there the three
// passes are drawn as they come: a frame must never be without its picture
static void post_warm(Prog *mp, const Pipe *pp) {
    if (pf.base != mp) {
        pf.base = mp, pf.fp = NULL, pf.pipe = false;
        pf.slot0 = ((int)mp->fi->tex[0].handle_offset - 0x20) / 8;
        char *src = mp->fi->ntex == 1 && mp->fi->uses_rscale && !g_mv_bits[0] && !g_mv_bits[1] && g_tex_amask == 1 && pf.slot0 >= 0 && pf.slot0 < k_post_slot[0]
                        ? post_fold_source(mp->fi->msl) : NULL;
        if (!src) { LOG("[diet] last passes: the tonemap's shader is not the one known: drawn apart\n"); return; }
        Prog *p = calloc(1, sizeof *p);
        ShaderInfo *fi = malloc(sizeof *fi);
        *fi = *mp->fi;
        fi->msl = src, fi->ntex = POST_TEX;
        for (int i = 0; i < 3; i++) fi->tex[1 + i] = fi->tex[0], fi->tex[1 + i].handle_offset = 0x20 + 8 * (uint32_t)k_post_slot[i];
        for (int i = 0; i < 2; i++) p->code[i] = mp->code[i], p->cmax[i] = mp->cmax[i], p->csize[i] = mp->csize[i];
        p->vi = mp->vi, p->fi = fi, p->vkey = mp->vkey, p->fkey = mp->fkey, p->vs_uses_vid = mp->vs_uses_vid, p->fold = true;
        pf.fp = p;
        run_job(compile_program, p);
    }
    if (!pf.fp || pf.pipe || atomic_load(&pf.fp->state) != 1) return;
    PipeKey k = pp->k;
    k.prog = pf.fp;
    uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
    if (!ph) ph = 1;
    uint32_t s = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
    while (pipe_tab[s].key && pipe_tab[s].key != ph) s = (s + 1) & (PIPE_TAB - 1);
    if (!pipe_tab[s].pipe) {
        Pipe *n = calloc(1, sizeof *n);
        n->k = k;
        pipe_tab[s].key = ph, pipe_tab[s].pipe = n;
        run_job(build_pipeline, n);
    }
    pf.pipe = atomic_load(&pipe_tab[s].pipe->state) == 1;
    if (pf.pipe) LOG("[diet] last passes: the merged pass is ready (frame %llu)\n", (unsigned long long)post_frame());
}
// The draw about to be made: 0 as it is, 1 it waits (left out for now), 2 the tonemap, with the two that wait in it
static int post_draw(const CmdRec *r, bool indexed, const Prog *pr) {
    int mode = post_mode(VR_POST_FOLD, "LARECOMP_VR_POST_FOLD");
    if (!mode || pf.making || g_eye != 0 || !g_mv_run || !st.rt.ncolor || !st.rt.color[0]) return 0;
    uint64_t fs = g_cur_fs_hash, f = post_frame();
    NvnTexture *rt = st.rt.color[0];
    if (!g_interp_replaying && post_mode(VR_POST_REUSE, "LARECOMP_VR_POST_REUSE")) {  // (the AO's and the glow's passes)
        if (fs == FS_AO || fs == FS_GLOW_IN) post_chain(rt), post_chain_in(post_tex(pr, 0));
        else if ((fs == FS_GLOW_UP || fs == FS_BLUR) && (post_bits(post_tex(pr, 0)) & POST_CHAIN)) post_chain(rt);
        else if (post_bits(rt) & POST_CHAIN) post_not_ours(rt);
    }
    bool next = pf.n && !pf.drawn && ((pf.n == 1 && fs == FS_GLOW_ADD) || (pf.n == 2 && fs == FS_TONEMAP)) && post_tex(pr, pf.n == 1 ? 1 : 0) == pf.t[pf.n - 1] && wx_mirror == false;
    if (pf.n) {  // does it touch what waits, or what that reads?
        bool rd = false, wr = false;
        const ShaderInfo *in[2] = {pr->vi, pr->fi};
        for (int sg = 0; sg < 2 && !next; sg++)
            for (int i = 0; i < in[sg]->ntex; i++) {
                NvnTexture *t = shader_texture_object(sg, (ShaderTexture *)&in[sg]->tex[i]);
                rd |= t && (t == pf.t[0] || (pf.n == 2 && t == pf.t[1]));
            }
        for (int c = 0; c < st.rt.ncolor; c++) {
            const NvnTexture *t = st.rt.color[c];
            wr |= t && (t == pf.t[0] || (pf.n == 2 && t == pf.t[1]) || t == pf.in[0] || t == pf.in[1] || t == pf.in[2] || (pf.n == 2 && t == pf.in[3]));
        }
        if (rd || (wr && !pf.drawn)) {
            bool late = pf.drawn;
            post_make(late ? "read after the tonemap" : rd ? "read before the tonemap" : "written before the tonemap");
            if (late && !g_interp_replaying && ++pf.late >= 8) pf.late = 0, pf.rest = f + 900;  // (this place needs them)
            next = false;
        } else if (wr) post_forget();
    }
    if (pf.off || f < pf.rest) { post_set(rt, 0, POST_LOST); return 0; }
    if (fs == FS_AO_APPLY && pf.n && pf.drawn) post_forget();  // (the last frame's: this one's take their place)
    if (fs == FS_AO_APPLY && !pf.n) {
        // (an in-between as its frame was: the frame's log has the draws' uniforms as they were drawn then)
        bool ready = g_interp_replaying ? pf.ok_frame == f : pf.pipe && pf.fp;
        NvnTexture *t[3] = {post_tex(pr, 0), post_tex(pr, 1), post_tex(pr, 2)};
        for (int i = 0; i < 3; i++) ready = ready && t[i] && t[i] != rt && t[i]->backend && vk_b_layered(t[i]->backend);
        if (ready && pr->fi->ntex == 3 && t[2]->width == rt->width && t[2]->height == rt->height && post_whole(r)) {
            pf.in[0] = t[2], pf.in[1] = t[0], pf.in[2] = t[1];
            const int at[3] = {2, 0, 1};
            for (int i = 0; i < 3; i++) pf.h[i] = st.tex[1][((int)pr->fi->tex[at[i]].handle_offset - 0x20) / 8];
            if (post_hold(r, indexed, pr, 0)) return 1;
        } else if (pf.pipe || !pf.fp) post_why(!pf.fp ? "no merged program yet" : "the AO's pass is not as known", ready, post_whole(r));
    } else if (next && fs == FS_GLOW_ADD) {
        NvnTexture *g = post_tex(pr, 0);
        Range u = st.ubuf[1][3];  // (cbuf 6)
        if (pr->fi->ntex == 2 && g && g != rt && g != pf.t[0] && g->backend && vk_b_layered(g->backend) && rt->width == pf.t[0]->width && rt->height == pf.t[0]->height &&
            rt != pf.t[0] && rt != pf.in[0] && u.addr && u.size >= 16 && st.tpool == pf.d[0].s.tpool && post_whole(r)) {
            pf.in[3] = g, pf.h[3] = st.tex[1][((int)pr->fi->tex[0].handle_offset - 0x20) / 8];
            if (!g_interp_replaying) memcpy(pf.k, (const void *)(uintptr_t)u.addr, 16);  // (an in-between: its frame's, the memory may be the next one's by now)
            if (post_hold(r, indexed, pr, 1)) return 1;
        }
        post_make("the glow's pass is not as known");
    } else if (next && fs == FS_TONEMAP) {
        bool fits = wx_composite && st_redirected && pf.fp && pr->fi->ntex == 1 && st.tpool == pf.d[0].s.tpool && post_whole(r);
        if (mode == 2 || !fits) { post_make(mode == 2 ? "LARECOMP_VR_POST_FOLD=2" : "the tonemap is not as known"); return 0; }
        memcpy(pf.rows[0], pf.k, 16);
        float V[2][16], P[2][16];
        bool view = stereo_eye_matrices(0, V[0], P[0]) && stereo_eye_matrices(1, V[1], P[1]);  // (stereo_composite: this picture's)
        for (int e = 0; e < 2; e++) {
            if (g_interp_replaying && view && pf.view && post_mode(VR_POST_REUSE, "LARECOMP_VR_POST_REUSE") == 1)
                post_fold_rows(pf.V[e], pf.P[e], V[e], P[e], renderer_origin_lower_left(), &pf.rows[1 + 3 * e]);
            else post_fold_same(&pf.rows[1 + 3 * e]);
        }
        if (!g_interp_replaying) {
            post_copied_on();
            pf.ok_frame = f, pf.view = view, pf.n_drawn++;
            if (view) memcpy(pf.V, V, sizeof V), memcpy(pf.P, P, sizeof P);
            if (pf.late > 0 && pf.n_drawn % 60 == 0) pf.late--;
            post_log();
        } else pf.n_ib++;
        int slot[4] = {pf.slot0, k_post_slot[0], k_post_slot[1], k_post_slot[2]};
        for (int i = 0; i < 4; i++) pf.tex_was[i] = st.tex[1][slot[i]], st.tex[1][slot[i]] = pf.h[i];
        pf.swapped = true, pf.drawn = true;  // (draw puts the slots back)
        return 2;
    }
    if (post_bits(rt) & POST_LOST) { if (post_whole(r)) post_set(rt, 0, POST_LOST); else post_lost_read(rt); }  // (not left out this time)
    return 0;
}
static void post_after(void) {  // the merged draw is over
    if (!pf.swapped) return;
    int slot[4] = {pf.slot0, k_post_slot[0], k_post_slot[1], k_post_slot[2]};
    for (int i = 0; i < 4; i++) st.tex[1][slot[i]] = pf.tex_was[i];
    pf.swapped = false;
}

static void draw_(CmdRec *r, bool indexed) {
    if (prof) prof_tp_ = SDL_GetTicksNS();
    g_mvp = false, g_tex_amask = 0, g_mv_bits[0] = g_mv_bits[1] = 0;
    if (!st.program) { SKIP(SK_NO_PROGRAM); return; }
    draw_log(r, indexed);
    if (ring_early(r, indexed)) { SKIP(SK_RING); return; }  // (ring draws: a ring draw in a depth-only pass)
    if (color_early(r, indexed)) { SKIP(SK_RING); return; }
    if (shared_early(r, indexed)) return;
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = nvn_window_origin() == 0;
    vkey.depth_minus_one = nvn_depth_mode() == 0;
    for (int i = 0; i < st.nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(st.rt.color[i]->format);
    Prog *pr = get_program(st.program, &vkey, &fkey);
    if (!pr || atomic_load(&pr->state) != 1) { SKIP(!pr ? SK_NO_STAGES : atomic_load(&pr->state) == 2 ? SK_PROG_FAILED : SK_PROG_BUILDING); return; }
    g_mirror_w = 0;
    extern float renderer_ao_blur_scale(NvnTexture *t);
    g_ao_taps = pr->fi->uses_ao_taps && st.rt.ncolor ? renderer_ao_blur_scale(st.rt.color[0]) : 0;
    {   // mirror mode (runtime/hle/mirror.c; as renderer.m): the scene's composite into the window image is mirrored
        extern bool mirror_draw(bool composite);
        extern bool mirror_scene_size(uint32_t sw, uint32_t sh, uint32_t w, uint32_t h);
        bool composite = false;
        if (st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0]) && !(st.color_state[0] & 1) &&
            r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
            st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height && pr->fi->ntex) {
            NvnTexture *t0 = shader_texture_object(1, &pr->fi->tex[0]);
            composite = t0 && mirror_scene_size(t0->width, t0->height, st.rt.color[0]->width, st.rt.color[0]->height);
            if (composite) wx_scene_w = t0->width, wx_scene_h = t0->height;  // (the snow cover: the scene pass's size)
            extern void scene_size_log(bool composite, uint32_t sw, uint32_t sh, uint32_t w, uint32_t h);
            if (t0) scene_size_log(composite, t0->width, t0->height, st.rt.color[0]->width, st.rt.color[0]->height);
        }
        // the pause screen's backdrop (its blurred 192x108 copy of the scene, over the whole window): a composite drawn
        // before it this frame is under it - the save screen draws the world behind it (runtime/hle/mirror.c)
        if (!composite && st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0]) && r->x[2] <= 6 &&
            pr->fi->ntex == 1 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
            st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height) {
            extern void mirror_scene_covered(void);
            NvnTexture *t0 = shader_texture_object(1, &pr->fi->tex[0]);
            if (t0 && t0->width == 192 && t0->height == 108) mirror_scene_covered();
        }
        // a fill over the whole screen (blended, untextured or a copy of the screen - a 16:9 render target): how much of
        // the world and HUD it hides (runtime/hle/mirror.c)
        if (!composite && (st.color_state[0] & 1) && st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0]) &&
            r->x[2] <= 6) {
            extern void mirror_layout_fill(const float *u, uint64_t size);
            NvnTexture *t0 = pr->fi->ntex ? shader_texture_object(1, &pr->fi->tex[0]) : NULL;
            if (!pr->fi->ntex || (t0 && (t0->flags & 8) && t0->width * 9 == t0->height * 16))
                mirror_layout_fill((const float *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size);
        }
        wx_composite = composite;
        if (mirror_draw(composite)) {
            vkey.flip_x = fkey.flip_x = true;
            wx_mirror = true;
            pr = get_program(st.program, &vkey, &fkey);
            if (!pr || atomic_load(&pr->state) != 1) { SKIP(!pr ? SK_NO_STAGES : atomic_load(&pr->state) == 2 ? SK_PROG_FAILED : SK_PROG_BUILDING); return; }
            g_mirror_w = (float)st.rt.color[0]->width;
        }
    }
    if (g_eye >= 0) {  // (stereo executor)
        if (st.rt.depth && vk_tex_twinned(st.rt.depth)) note_depth();
        if (wx_composite && !wx_mirror) stereo_composite();
        else if (g_eye == 0 && st_hud_alpha && g_hud_win && st.rt.ncolor && st.rt.color[0] == g_hud_win) stereo_hud_redirect();
        if (eye1_skip_rt()) return;
        if (ib_skip_rt(0) || post_reuse(st.rt.ncolor ? st.rt.color[0] : NULL, 0)) {
            if (g_interp_log) interp_draw(interp_key(r, indexed), st.rt.ncolor == 0);  // (the cursor steps over it)
            return;
        }
    }
    if (g_interp_log && !pf.making) interp_draw(interp_key(r, indexed), st.rt.ncolor == 0);  // (frame interpolation, runtime/nvn/interp.c)
    ring_split();  // (before anything of this draw is recorded)
    snap_apply(0, pr->vi->ssbo_read);  // (overlap) the storage slots the shaders read: a copy where the CPU rewrites the range
    snap_apply(1, pr->fi->ssbo_read);
    {   // fragment-shader hash: interior backdrop detection (widescreen), skip lists, item twinkle (renderer.m)
        static uint64_t last_fs, last_hash;
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) {
            last_fs = fs;
            last_hash = fs ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200) : 0;
        }
        static uint64_t skip[16];
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = getenv("LARECOMP_SKIP_FSHASH"); p && *p && nskip < 16;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                while (*p == ',') p++;
            }
        }
        for (int i = 0; i < nskip; i++) if (last_hash == skip[i]) { SKIP(SK_DEBUG_SKIP); return; }
        extern bool pot_level_active(void);
        if (last_hash == 0xa2177dbb72197bd9ull && pot_level_active()) { SKIP(SK_HIDDEN); return; }
        // (VR eyes) the Mysterious Woods' fog dome (a 1200-vertex dome round the game camera, no depth test) and the blue
        // mist curtain at the woods' edge: made for the stock view, from the diorama a big disc with a hard rim over the
        // table and a hard-edged blue slab beside it (docs/af/EDGE.md)
        if ((last_hash == FS_FOG_DOME || last_hash == FS_WOODS_CURTAIN) && g_eye >= 0 && edge_woods_fog_hidden()) { SKIP(SK_HIDDEN); return; }
        if (vr_diet_wants(last_hash, st.rt.ncolor ? st.rt.color[0] : NULL) && diet_draw(pr, last_hash)) { SKIP(SK_DIET); return; }
        if (g_debug_frame && getenv("LARECOMP_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        g_cur_fs_hash = last_hash;
        if (g_eye == 0 && st_hud_alpha && st.rt.ncolor && st.rt.color[0] == &g_hud && hud_log() &&
            renderer_exec_frame() % 300 == 0) {  // (hudbox diagnostics) every draw into the HUD clone of one frame in 300
            const float *u = (const float *)(uintptr_t)st.ubuf[0][0].addr, *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            LOG("[hudlog] f%llu fs %016llx blend %d (%d %d %d %d %d %d) vp %.0f,%.0f %.0fx%.0f ntex %d verts %llu ubo0 %llu",
                (unsigned long long)renderer_exec_frame(), (unsigned long long)last_hash, st.color_state[0] & 1, st.blend[0][1],
                st.blend[0][2], st.blend[0][3], st.blend[0][4], st.blend[0][5], st.blend[0][6], st.viewport[0][0], st.viewport[0][1],
                st.viewport[0][2], st.viewport[0][3], pr->fi->ntex, (unsigned long long)r->x[2], (unsigned long long)st.ubuf[0][0].size);
            if (st.rt.depth) LOG(" depth %ux%u test %d write %d stencil %d", st.rt.depth->width, st.rt.depth->height, st.ds[0], st.ds[1], st.ds[3]);
            if (u && st.ubuf[0][0].size == 560) LOG(" rect %g %g %g %g mv %g %g %g / %g %g %g", u[132], u[133], u[134], u[135], u[16], u[17], u[19], u[20], u[21], u[23]);
            if (c && st.ubuf[1][0].size >= 16) LOG(" fc0 %g %g %g %g (size %llu)", c[0], c[1], c[2], c[3], (unsigned long long)st.ubuf[1][0].size);
            LOG("\n");
        }
        if (g_eye == 0 && st_hud_alpha && st.rt.ncolor && st.rt.color[0] == &g_hud) {
            // (stereo) the HUD over a transparent clear: blended draws accumulate coverage in alpha (src_a + dst_a * (1 - src_a));
            // the game assumed an opaque destination
            if (st.color_state[0] & 1) {
                memcpy(st_blend_saved, st.blend[0], 8);
                st_blend_forced = true;
                st.blend[0][3] = 2, st.blend[0][4] = 6;  // (alpha: ONE, ONE_MINUS_SRC_ALPHA)
            } else {  // unblended (full-screen fills after the composite): colour only, the alpha stays as it was
                st_mask_saved = st.channel_mask;
                st_mask_forced = true;
                st.channel_mask &= ~0x8u;
                static uint64_t seen[32];
                static int nseen;
                bool known = false;
                for (int i = 0; i < nseen; i++) known |= seen[i] == last_hash;
                if (!known && nseen < 32) {
                    seen[nseen++] = last_hash;
                    LOG("[stereo] unblended draw into the HUD after the composite: fs %016llx viewport %.0f,%.0f %.0fx%.0f (alpha write masked)\n",
                        (unsigned long long)last_hash, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2], st.viewport[0][3]);
                }
            }
        }
        extern void widescreen_backdrop_seen(uint64_t hash);
        if (last_hash) widescreen_backdrop_seen(last_hash);
        extern void widescreen_scene_ubo(const float *u, uint64_t size);  // (the camera's view-projection)
        if (st.ubuf[0][5].addr) widescreen_scene_ubo((const float *)(uintptr_t)st.ubuf[0][5].addr, st.ubuf[0][5].size);
        if (cam_override_active()) {  // (free-camera probe: the frame's main camera, and with LARECOMP_FREECAM_LOG the draw's buffers)
            if (st.ubuf[0][5].addr) cc_latch((const float *)(uintptr_t)st.ubuf[0][5].addr, st.ubuf[0][5].addr, st.ubuf[0][5].size, renderer_exec_frame());
            if (cam_override_logging()) {
                static uint64_t vs_addr, vs_hash;
                uint64_t va = st.program->stages[0].code_addr;
                if (va != vs_addr) vs_addr = va, vs_hash = va ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(va + 0x30), 0x200) : 0;
                bool depth = false;
                for (int i = 0; pr->fi && i < pr->fi->ntex && !depth; i++) {  // (a depth texture among the fragment shader's)
                    int slot = ((int)pr->fi->tex[i].handle_offset - 0x20) / 8;
                    uint32_t tic = slot >= 0 && slot < 32 ? (uint32_t)(st.tex[1][slot] & 0xFFFFF) : ~0u;
                    NvnTexEntry *e = st.tpool && tic < (uint32_t)st.tpool->count ? &((NvnTexEntry *)st.tpool->entries)[tic] : NULL;
                    depth = e && e->tex && renderer_format_is_depth(e->tex->format);
                }
                CamDrawInfo cd = {last_hash, vs_hash, {(const uint64_t *)st.ubuf[0], (const uint64_t *)st.ubuf[1]},
                                  st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->width >= 640 && st.rt.color[0]->height * 16 == st.rt.color[0]->width * 9,
                                  depth, renderer_exec_frame()};
                cam_override_draw(&cd);
            }
        }
        // (the weather: the camera, and the depth it draws into - renderer.m says why the level model's too)
        bool into_scene = st.rt.ncolor && st.rt.color[0] && st.rt.depth && st.rt.depth->width >= 640 &&
                          st.rt.color[0]->width == st.rt.depth->width && renderer_format_is_depth(st.rt.depth->format);
        uint64_t s4 = st.ubuf[0][4].addr ? st.ubuf[0][4].size : 0;
        bool cam = st.ubuf[0][5].addr && st.ubuf[0][5].size == 320,
             level = !cam && into_scene && (s4 == 912 || s4 == 928) && st.ubuf[0][1].addr && st.ubuf[0][1].size == 1024;
        if (cam) weather_scene_camera((const float *)(uintptr_t)st.ubuf[0][5].addr, st.ubuf[0][5].size, renderer_exec_frame());
        if (level) weather_scene_vp((const float *)(uintptr_t)st.ubuf[0][1].addr, renderer_exec_frame());
        if ((cam && st.rt.depth && st.rt.depth->width >= 640 && renderer_format_is_depth(st.rt.depth->format)) || level)
            wx_depth = st.rt.depth, wx_depth_frame = renderer_exec_frame(), wx_zn = st.depth_range[0][0],
            wx_zf = st.depth_range[0][1], wx_dm1 = nvn_depth_mode() == 0;
    }
    {   // (LARECOMP_VR_POST_FOLD)
        int pd = post_draw(r, indexed, pr);
        if (pd == 1) return;
        if (pd == 2) pr = pf.fp;
    }
    if (g_debug_frame) debug_draw(pr, r, indexed);
    snow_cover_check(r, indexed, pr);  // (the snow on the ground: its stencil marks, the cover after the opaque draws)
    if (ring_route(r, indexed)) { ce_note(); SKIP(SK_RING); return; }  // (ring draws: a ring draw outside the eyes' colour passes)
    water_note(pr);
    if (ct_on()) ct_draw(pr, "draw");
    if (npclr) pclr_flush_program(pr->vi, pr->fi);  // (LARECOMP_VR_CLEAR_DEFER) a texture it samples gets its clear first
    alias_draw_check();
    resolve_feedback(pr);
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && (st.ds[1] || g_ring_leq || g_pre_leq)) snapshots_invalidate(st.rt.depth);
    snap_reason = "draw-colorwrite";
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) snapshots_invalidate(st.rt.color[i]);
    begin_pass();
    VkCommandBuffer cb = vk_cmd();
    if (pr->fold) g_tex_amask = (1u << POST_TEX) - 1, g_mv_bits[0] = g_mv_bits[1] = 0, g_mvp = true;  // (made from a multiview program: post_warm)
    else if (pass_view_mask) {  // (multiview pass: the program that draws both eyes right)
        Prog *mp = mv_program(pr, &vkey, &fkey);
        if (!mp) { SKIP(SK_PROG_BUILDING); return; }
        pr = mp;
    }
    if (pl_any()) {  // (LARECOMP_PASSLOG / LARECOMP_COPY_READERS) the draw and what it samples
        NvnTexture *pt[64];
        int np = 0;
        ShaderInfo *pi[2] = {pr->vi, pr->fi};
        for (int sg = 0; sg < 2; sg++)
            for (int i = 0; pi[sg] && i < pi[sg]->ntex && np < 64; i++) {
                NvnTexture *t = shader_texture_object(sg, &pi[sg]->tex[i]);
                if (t) pt[np++] = t;
            }
        pl_draw(g_cur_fs_hash, np, pt);
    }

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) { SKIP(SK_TOPOLOGY); return; }

    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre += prof_tk_ - prof_tp_;
    // ---- pipeline
    uint32_t rt_fmt[8] = {0};
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) rt_fmt[i] = st.rt.color[i] ? st.rt.color[i]->format : 0;
    const PipeIn in = {st.attrib, st.nattrib, (const uint32_t (*)[2])st.stream, st.nstream, rt_fmt, st.channel_mask,
                       st.color_state[0], (const uint8_t (*)[8])st.blend, st.ms[0xC] != 0, cls, st.poly[2] != 1, shadow_clamp()};
    bool memo_on = key_memo_on();
    if (memo_on && !pr->pmemo) pr->pmemo = calloc(1, sizeof *pr->pmemo);
    struct PipeMemo *pm = memo_on ? pr->pmemo : NULL;
    int nat = st.nattrib < 0 ? 0 : st.nattrib > 16 ? 16 : st.nattrib, nst = st.nstream < 0 ? 0 : st.nstream > 16 ? 16 : st.nstream;
    uint32_t npc = pass_ncolor < 8 ? pass_ncolor : 8;
    prof_key_draws++;
    // (scene: the Surroundings row's Low Quality) ring draws in an eye's colour pass shade 2x2 fragments
    extern int vr_scene_mode(void);
    uint32_t coarse = 0;
    if (g_ring_leq && vr_scene_mode() == 1 /* VR_SCENE_LOW */) {
        static bool said;
        coarse = fov_pipeline_chain_coarse() ? 1u : 0u;
        if (!said) said = true, LOG("[scene] low quality: draws past the table %s\n", coarse ? "shade 2x2 fragments" : "at full rate (no pipeline shading rates)");
    }
    PipeKey k;
    VtxLayout vl;  // the draw's vertex layout (on a memo hit: the memo's, made from the same inputs)
    Pipe *pp;
    if (pm && pm->pp && pm->gen == key_gen && pm->view_mask == pass_view_mask && pm->coarse == coarse && pm->ncolor == pass_ncolor && pm->samples == pass_samples && pm->depth == pass_depth &&
        pm->stencil == pass_stencil && pm->nattrib == st.nattrib && pm->nstream == st.nstream && pm->channel_mask == in.channel_mask &&
        pm->blend_on == in.blend_on && pm->a2c == in.a2c && pm->cls == in.topo_class && pm->poly_fill == in.poly_fill &&
        pm->depth_clamp == in.depth_clamp &&
        !memcmp(pm->color, pass_color, npc * sizeof pass_color[0]) && !memcmp(pm->rt_fmt, rt_fmt, sizeof rt_fmt) &&
        !memcmp(pm->attrib, st.attrib, (size_t)nat * 4) && !memcmp(pm->stream, st.stream, (size_t)nst * 8) &&
        !memcmp(pm->blend, st.blend, sizeof pm->blend)) {
        prof_pipe_memo++;
        pp = pm->pp;
        vl = pm->vl;  // (the key leaves the layout out with dynamic vertex input: kept with the memo)
    } else {
        pipe_key_fill(&k, pr, &in, pass_color, pass_ncolor, pass_depth, pass_stencil, pass_samples, &vl);
        k.view_mask = pass_view_mask;
        k.coarse = coarse;
        uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
        if (!ph) ph = 1;
        uint32_t pslot = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
        while (pipe_tab[pslot].key && pipe_tab[pslot].key != ph) pslot = (pslot + 1) & (PIPE_TAB - 1);
        pp = pipe_tab[pslot].pipe;
        if (!pp) {
            if (shader_rec_recording() && !pr->fold) {
                ShaderRec rec;
                rec_from_state(&rec, vkey.flip_x, mode);
                shader_rec_note(&rec);
            }
            pp = prep_pipes_n ? PREP_GET(prep_pipes, ph) : NULL;  // prepared before the game
            if (pp && memcmp(&pp->k, &k, sizeof k)) pp = NULL;
            if (!pp) {
                uint64_t vh = shader_stage_hash(&st.program->stages[0]), fh = shader_stage_hash(&st.program->stages[1]);
                shader_first_visit("pipeline", vh, fh, ph);
                if (prep_check_on() && !pr->fold) {
                    ShaderRec rec;
                    rec_from_state(&rec, vkey.flip_x, mode);
                    prep_check(&k, vh, fh, &rec);
                }
                pp = calloc(1, sizeof *pp);
                pp->k = k;
                run_job(build_pipeline, pp);
            }
            pipe_tab[pslot].key = ph;
            pipe_tab[pslot].pipe = pp;
        }
        if (pm) {
            pm->gen = key_gen; pm->view_mask = pass_view_mask; pm->coarse = coarse; pm->ncolor = pass_ncolor; pm->samples = pass_samples; pm->depth = pass_depth; pm->stencil = pass_stencil;
            pm->nattrib = st.nattrib; pm->nstream = st.nstream; pm->channel_mask = in.channel_mask; pm->blend_on = in.blend_on;
            pm->a2c = in.a2c; pm->cls = in.topo_class; pm->poly_fill = in.poly_fill; pm->depth_clamp = in.depth_clamp;
            memcpy(pm->color, pass_color, sizeof pm->color); memcpy(pm->rt_fmt, rt_fmt, sizeof pm->rt_fmt);
            memcpy(pm->attrib, st.attrib, sizeof pm->attrib); memcpy(pm->stream, st.stream, sizeof pm->stream);
            memcpy(pm->blend, st.blend, sizeof pm->blend);
            pm->pp = pp;
            pm->vl = vl;
        }
    }
    {   // a pipeline still building: the draw is skipped (as on Metal), unless the recorder waits for it at the bind
        // (LARECOMP_VK_RECORDER_WAIT_PIPES=1, record.c: pipe_resolve); one that failed is always skipped
        int ps = atomic_load(&pp->state);
        for (int i = 0; pr->fold && !ps && i < 2000; i++) SDL_DelayNS(250000), ps = atomic_load(&pp->state);  // (the eyes' whole picture: never left out. Only
                                                                                                             // where the pass's format changed since post_warm)
        if (ps == 2) { SKIP(SK_PIPE_FAILED); return; }
        if (ps != 1 && !rec_wait_pipes()) { SKIP(SK_PIPE_BUILDING); return; }
    }
    if (g_cur_fs_hash == FS_TONEMAP && wx_composite && !wx_mirror && !pr->fold && pass_view_mask && !pf.off && !(pf.pipe && pf.base == pr) &&
        post_mode(VR_POST_FOLD, "LARECOMP_VR_POST_FOLD"))
        post_warm(pr, pp);
    ss_enabled();
    if (ss_need(SS_PIPE, ss.pipe == pp)) { ss.pipe = pp; rec_CmdBindPipelineObj(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp); }
    if (g_vk.vids && ss_need(SS_VI, !memcmp(&ss.vi, &vl, sizeof vl))) { ss.vi = vl; set_vertex_input(cb, &vl); }
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil (dynamic)
    static int nodt = -1;
    if (nodt < 0) nodt = getenv("LARECOMP_NO_DEPTH_TEST") != NULL;
    bool dt = st.ds[0] && !nodt && pass_depth;
    if (ss_need(SS_DT, ss.dt == (VkBool32)dt)) { ss.dt = dt; rec_CmdSetDepthTestEnable(cb, dt); }
    VkCompareOp dop = dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
    bool ring_leq = (g_ring_leq || g_pre_leq) && dop == VK_COMPARE_OP_EQUAL;  // (ring draws: no pre-pass depth of its own: tests and writes)
    if (ring_leq) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
    VkBool32 dw = dt && (st.ds[1] || ring_leq);
    if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; rec_CmdSetDepthWriteEnable(cb, dw); }
    // EQUAL against a depth pre-pass written by a different vertex shader (foliage, trees) needs both shaders to land
    // on identical depths. They do since the translator stopped using unpackHalf2x16 (NVIDIA ran the half math after
    // it in fp16, differently per shader: black slashes in foliage). LARECOMP_VK_EQUAL_TOL=1 brings back the old
    // workaround: LESS_OR_EQUAL with a few ulps of bias towards the camera, which also let walls paint over the
    // plants stuck flat on them (beach) - so it is off.
    static int tol = -1;
    if (tol < 0) tol = getenv("LARECOMP_VK_EQUAL_TOL") != NULL;
    bool equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
    if (equal_tol) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
    if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; rec_CmdSetDepthCompareOp(cb, dop); }
    bool sten = (st.ds[3] || sc_mark) && pass_stencil;  // (snow: the marks, snow_cover_check)
    if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; rec_CmdSetStencilTestEnable(cb, sten); }
    if (sten) {
        uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
        for (int f = 0; f < 2; f++) {
            uint32_t o = f ? ops >> 12 : ops;
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            uint32_t v[7] = {stencil_op(o & 0xF), stencil_op((o >> 8) & 0xF), stencil_op((o >> 4) & 0xF),
                             compare_fn(f ? st.ds[4] >> 4 : st.ds[4] & 0xF), st.stencil_vmask[f] & 0xFF, st.stencil_mask[f] & 0xFF,
                             st.stencil_ref[f]};
            if (!st.ds[3]) v[0] = v[1] = v[2] = VK_STENCIL_OP_KEEP, v[3] = VK_COMPARE_OP_ALWAYS, v[4] = 0xFF, v[5] = 0;
            if (sc_mark) {  // (snow, as renderer.m: bits 7 / 6 / 1-3 too where it passes - the game's keep / zero /
                // replace become a replace whose reference keeps the game's bits)
                uint32_t p = v[1];
                if (p == VK_STENCIL_OP_KEEP) v[5] = 0xCE;
                else if (p == VK_STENCIL_OP_ZERO || p == VK_STENCIL_OP_REPLACE) v[5] |= 0xCE;
                if (p == VK_STENCIL_OP_KEEP || p == VK_STENCIL_OP_ZERO || p == VK_STENCIL_OP_REPLACE) v[1] = VK_STENCIL_OP_REPLACE;
                v[6] = (st.ds[3] && ((f ? ops >> 20 : ops >> 8) & 0xF) == 3 ? st.stencil_ref[f] & 0x31 : 0) |
                       (sc_mark == 2 ? 0x80 : sc_mark == 3 ? 0x40 : sc_mark == 4 ? 0xC0 : 0) | (uint32_t)sc_tree << 1;
            }
            if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof v))) continue;
            memcpy(ss.sface[f], v, sizeof v);
            rec_CmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
            rec_CmdSetStencilCompareMask(cb, face, v[4]);
            rec_CmdSetStencilWriteMask(cb, face, v[5]);
            rec_CmdSetStencilReference(cb, face, v[6]);
        }
    }
    if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); rec_CmdSetBlendConstants(cb, st.blend_color); }

    // ---- rasterizer
    uint8_t cull = st.poly[0];
    if (vkey.flip_x) cull = 0;  // (mirror mode's composite: one full-screen quad, either winding)
    VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; rec_CmdSetCullMode(cb, cm); }
    bool ccw = st.poly[1] == 1;
    static int flipw = -1;  // LARECOMP_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("LARECOMP_VK_FLIP_WINDING") != NULL;
    bool front_ccw = (ccw != vkey.flip_y) != (flipw != 0);
    VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; rec_CmdSetFrontFace(cb, ff); }
    VkPrimitiveTopology tp = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; rec_CmdSetPrimitiveTopology(cb, tp); }
    VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5);
    if (ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; rec_CmdSetPrimitiveRestartEnable(cb, pre); }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_DEPTH_BIAS") != NULL;
        bool on = (st.poly[3] & 4) && !off;
        if (on) memcpy(f, st.poly_offset, sizeof f);
        NvnTexture *sd = st.rt.depth;  // (the shadow map at another size than the game's: output_scale_shadow_slope)
        if (f[0] && sd && output_scale_is_shadow_map(sd->target, sd->samples, sd->width, sd->height, sd->format, (sd->flags & 8) != 0))
            f[0] *= output_scale_shadow_slope();
        if (equal_tol) { f[1] -= 8; on = true; }  // (see the EQUAL comment above: a few depth ulps nearer)
        if (ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; rec_CmdSetDepthBiasEnable(cb, on); }
        if (ss_need(SS_DB, !memcmp(ss.db, f, sizeof f))) { memcpy(ss.db, f, sizeof f); rec_CmdSetDepthBias(cb, f[1], f[2], f[0]); }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    // The hooks below look for known textures (texpatch ids, TexBackend.tp > 0) among the fragment textures: one pass
    // finds the texture objects and whether any is known; the loops only run when one is (most draws have none).
    // LARECOMP_VK_NO_HOOK_PASS=1: every loop looks its textures up, as before.
    static int hook_pass = -1;
    if (hook_pass < 0) hook_pass = getenv("LARECOMP_VK_NO_HOOK_PASS") == NULL;
    NvnTexture *ftex[64];
    bool fknown = true;
    if (hook_pass) {
        fknown = false;
        for (int i = 0; i < pr->fi->ntex; i++) {
            ftex[i] = shader_texture_object(1, &pr->fi->tex[i]);
            const TexBackend *b = ftex[i] ? (const TexBackend *)ftex[i]->backend : NULL;
            if (b && b->tp > 0) fknown = true;
        }
        prof_hook_draws++;
        if (fknown) prof_hook_known++;
    }
#define FTEX(i) (hook_pass ? ftex[i] : shader_texture_object(1, &pr->fi->tex[i]))
#if PLAT_TOUCH
    if (fknown) {  // (the title and the file select, seen from their draws: what a tap does there, touch_controls.mm)
        extern void texpatch_note_draw(int id);
        for (int i = 0; i < pr->fi->ntex; i++) {
            NvnTexture *t = FTEX(i);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (b && b->tp > 0) texpatch_note_draw(b->tp - 1);
        }
    }
#endif
    {   // the Items page's cursor brackets while the cursor is on the companion card (runtime/hle/pets.c)
        extern bool pets_hide_item_cursor(void);
        extern bool texpatch_is_item_cursor(int id);
        if (pets_hide_item_cursor() && fknown)
            for (int i = 0; i < pr->fi->ntex; i++) {
                NvnTexture *t = FTEX(i);
                const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
                if (b && b->tp > 0 && texpatch_is_item_cursor(b->tp - 1)) { SKIP(SK_HIDDEN); return; }
            }
    }
    float tint[RECOLOUR_TINT_FLOATS] = {0};
    int recol[2] = {0, 0};  // Cosmetics recolour textures' classes (runtime/nvn/recolour.c)
    if (pr->fi->uses_tint) {
        for (int i = 0; i < pr->fi->ntex && fknown; i++) {
            NvnTexture *t = FTEX(i);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (b && b->tp > 0) recolour_add(recol, recolour_class_of(b->tp - 1));
        }
        recolour_tint_draw(recol, tint);  // (the highlights below win)
        extern bool pot_tint(const float *m, float tint[8], uint64_t mesh);
        extern bool pot_glow_active(void);
        // (uniform buffer 2 = the model matrix, hardware cbuf 5 - only when the vertex shader reads it: a binding left
        // from an earlier draw is another object's matrix)
        if (((pr->vi->cbuf_mask >> 5) & 1) && st.ubuf[0][2].addr && st.ubuf[0][2].size >= 48 && pot_glow_active())
            pot_tint((const float *)(uintptr_t)st.ubuf[0][2].addr, tint, st.vbuf[0].addr);
        // the gold Escape Bottle (runtime/hle/escape.c): draws sampling the bottle's item icon / model map
        // and the HUD hearts (heart colour, Cosmetics tab)
        extern int texpatch_bottle_kind(int id);
        extern int texpatch_heart_kind(int id);
        extern void texpatch_heart_tint(int kind, float tint[8]);
        int bottle = 0, heart = 0;
        for (int i = 0; i < pr->fi->ntex && fknown; i++) {
            NvnTexture *t = FTEX(i);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (b && b->tp > 0 && !bottle) bottle = texpatch_bottle_kind(b->tp - 1);
            if (b && b->tp > 0 && !heart) heart = texpatch_heart_kind(b->tp - 1);
        }
        if (heart) texpatch_heart_tint(heart, tint);
        if (bottle) {
            extern void escape_bottle_tint(int kind, const float *ui, uint32_t ui_size, float tint[8]);
            int u = bottle == 3 || bottle == 6 ? 3 : 0;  // (fairy / Piece of Power models: their bone matrices - souls.c, triforce.c)
            escape_bottle_tint(bottle, (const float *)(uintptr_t)st.ubuf[0][u].addr, (uint32_t)st.ubuf[0][u].size, tint);
        }
    }
    if (maxwell_glsl_tint_branch && pr->fi->uses_tint && tint[3] < 0) {  // the HSV recolour: the pipeline built with it
        Pipe *rp = atomic_load(&pp->recol_pp);
        if (!rp) {
            Pipe *n = calloc(1, sizeof *n), *none = NULL;
            n->k = pp->k;
            n->k.recol = 1;
            if (atomic_compare_exchange_strong(&pp->recol_pp, &none, n)) run_job(build_pipeline, n);
            else free(n);
            rp = atomic_load(&pp->recol_pp);
        }
        // (still building: this draw without its colours, as the plain pipeline draws it)
        if (atomic_load(&rp->state) == 1 && ss_need(SS_PIPE, ss.pipe == rp)) { ss.pipe = rp; rec_CmdBindPipelineObj(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, rp); }
    }
    // fragment textures are bound before deciding the viewport (tex_sc / tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills tex_sc for stage 1).
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    PROF_T0();
    uint32_t dyn[2 * MAX_BIND], ndyn = 0;  // (set reuse: the sets' dynamic offsets, vertex then fragment)
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn, &ndyn);
    st_cc_mask |= 1ull << 62;  // (camera check: the draw got as far as binding its uniforms)
    PROF_ADD(prof_sets);
    VkDescriptorImageInfo fii[64];
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        float sc[2], fr[2]; uint32_t wh[2];
        texture_info(1, pr->fi, i, &fii[i], sc, wh, fr);
        tex_sc[1][i][0] = sc[0]; tex_sc[1][i][1] = sc[1]; tex_wh[1][i][0] = wh[0]; tex_wh[1][i][1] = wh[1];
        tex_fr[1][i][0] = fr[0]; tex_fr[1][i][1] = fr[1];
        // the Hint Sheet (runtime/hle/hint_sheet.c): the dungeon map's icon in place of the first bottle's
        // (tp read after texture_info: its upload check may have identified the texture just now)
        NvnTexture *t = FTEX(i);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        extern int texpatch_bottle_kind(int id);
        if (b && b->tp > 0 && texpatch_bottle_kind(b->tp - 1) == 1) {
            extern bool hint_sheet_icon_draw(const float *ui, uint32_t ui_size);
            extern NvnTexture *texpatch_hint_icon(void);
            NvnTexture *ht;
            if (hint_sheet_icon_draw((const float *)(uintptr_t)st.ubuf[0][0].addr, (uint32_t)st.ubuf[0][0].size) &&
                (ht = texpatch_hint_icon())) {
                static NvnTextureView none;
                fii[i].imageView = vk_view(ht, &none, false, false, pr->fi->tex[i].type);
            }
        }
    }
    if (g_gpuprof_frame && gp_n && !gp_draws[gp_n - 1]) {  // (first draw of the row) the fragment shader, target and textures
        char *lb = gp_label[gp_n - 1];
        size_t l = strlen(lb);
        l += snprintf(lb + l, sizeof gp_label[0] - l, ", fs @%llx rt %06llx tex", (unsigned long long)st.program->stages[1].code_addr,
                      (unsigned long long)((uintptr_t)(st.rt.ncolor ? st.rt.color[0] : st.rt.depth) & 0xffffff));
        for (int i = 0; i < pr->fi->ntex && i < 6 && l < sizeof gp_label[0] - 8; i++)
            l += snprintf(lb + l, sizeof gp_label[0] - l, " %06llx", (unsigned long long)((uintptr_t)FTEX(i) & 0xffffff));
    }
#undef FTEX
    if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    const void *hud_u = NULL;  // (runtime/hle/hud_corners.c: the window-wide uniforms of a UI draw)
    float hud_k = 1, hud_ky = 1;
    bool ui_img = st.rt.ncolor && renderer_texture_ui(st.rt.color[0]);  // (VR mode: the image is the 16:9 box itself)
    if ((ui_img || fabsf(pass_sx - pass_sy) > 0.01f * pass_sy) && st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        bool reads_scene = false;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++)
            if ((tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) && tex_wh[1][i][0] == st.rt.color[0]->width &&
                tex_wh[1][i][1] == st.rt.color[0]->height)
                reads_scene = true;
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        extern bool widescreen_ui_pane_partial(const float *u, uint64_t size);  // (a smaller layout pane: boxed UI)
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad &&
                               !widescreen_ui_pane_partial((const float *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size);
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && (tex_sc[1][0][0] != 1 || tex_sc[1][0][1] != 1)) reads_scene = true;
        extern bool pause_fill_backdrop(int w, int h);
        if (reads_scene && fullscreen_quad && pr->fi->ntex == 1 && pause_fill_backdrop(tex_wh[1][0][0], tex_wh[1][0][1]))
            pause_backdrop = true;
        static uint64_t wide_frame = ~0ull;
        extern uint64_t renderer_exec_frame(void);  // (the frame being translated)
        if (reads_scene) wide_frame = renderer_exec_frame();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            const float *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == renderer_exec_frame());
        if (!composite && fullscreen_quad) {  // (the pause screen's frosted layers over its blurred scene: the window too)
            bool reshaped = false;
            for (int i = 0; i < pr->fi->ntex && i < 64; i++) reshaped |= tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1;
            extern bool pause_fill_scene_pane(bool reshaped, const float *u, uint64_t size);
            composite = pause_fill_scene_pane(reshaped, (const float *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size);
        }
        if (!composite) wide_frame = ~0ull;
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            vp_sx = vp_sy = u;
            vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
        } else if (ui_img) {
            // a picture with the eyes' shape (or a fill) covers the eye-shaped window: of it the box shows the centre
            float ax, ay;
            int pw, ph;
            renderer_get_alloc_scale(&ax, &ay);
            pass_size(&pw, &ph);
            float u = fminf(ax, ay);
            vp_sx = pass_sx * ax / u, vp_sy = pass_sy * ay / u;
            vp_ox = (pw - st.rt.color[0]->width * vp_sx) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * vp_sy) * 0.5f;
        }

        // (phones: the HUD at the screen corners, runtime/hle/hud_corners.c) UI in the box gets the window-wide viewport
        // and rescaled uniforms; a scissor covering the target stays open for the bars
        if (!composite && st.ubuf[0][0].addr) {
            int pw_, ph_;
            pass_size(&pw_, &ph_);
            hud_k = (float)pw_ / (st.rt.color[0]->width * vp_sx), hud_ky = (float)ph_ / (st.rt.color[0]->height * vp_sy);
            // (the pause screen's backdrop first: the HUD's stretch stays on for the pause screen's first frames, while
            // the world still counts as on screen, and would keep the backdrop boxed until it went off)
            extern const void *pause_fill_ubo(const float *u, uint64_t size, float k, float ky);
            hud_u = pause_fill_ubo((const float *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size, hud_k, hud_ky);
            extern const void *hud_corners_ubo(const float *u, uint64_t size, float k, float ky);
            if (!hud_u) hud_u = hud_corners_ubo((const float *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size, hud_k, hud_ky);
        }
    }
    Range hud_ubuf = st.ubuf[0][0];
    if (hud_u) {  // (the vertex set was built before the decision: again, from the copy)
        st.ubuf[0][0].addr = (uint64_t)(uintptr_t)hud_u;
        ndyn = 0;
        vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn, &ndyn);
    }
    {   // camera-attached effects sized for 16:9 are widened with the view (runtime/hle/widescreen.c)
        extern float widescreen_effect_stretch(uint64_t fs_hash);
        float k = hud_u ? hud_k : widescreen_effect_stretch(g_cur_fs_hash);
        float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
        if (k > 1.0f) { vx -= vw * (k - 1) / 2; vw *= k; }
        float vy = vp[1] * vp_sy + vp_oy, vh = vp[3] * vp_sy;
        if (hud_u && hud_ky > 1) { vy -= vh * (hud_ky - 1) / 2; vh *= hud_ky; }
        set_viewport(vx, vy, vw, vh, zn, zf);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy);
        }
    }
    int32_t hud_sc[4];
    bool hud_open = hud_u && st.scissor[0][0] <= 0 && st.scissor[0][0] + st.scissor[0][2] >= (int32_t)st.rt.color[0]->width &&
                    st.scissor[0][1] <= 0 && st.scissor[0][1] + st.scissor[0][3] >= (int32_t)st.rt.color[0]->height;
    if (hud_open) {
        memcpy(hud_sc, st.scissor[0], sizeof hud_sc);
        st.scissor[0][0] = st.scissor[0][1] = -16384, st.scissor[0][2] = st.scissor[0][3] = 65536;
    }
    apply_scissor();
    if (hud_open) memcpy(st.scissor[0], hud_sc, sizeof hud_sc);
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, fii, dyn, &ndyn);
    if (prof) prof_sets += SDL_GetTicksNS() - prof_t1_;
    VkDescriptorSet sets[2] = {vset, fset};
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, ndyn, ndyn ? dyn : NULL);
    for (int sg = 0; sg < 2; sg++) {  // (LARECOMP_VK_PUSH_CB) the promoted words, from the bound ranges as the draw sees them now
        const ShaderInfo *si = sg ? pr->fi : pr->vi;
        if (!si->npush) continue;
        uint32_t pw[64];
        uint8_t cam_cb[4096];  // (free-camera probe: the substituted camera buffer, as cbuf_info binds it; promoted words come from here too)
        int cam_tried = -1;
        bool cam_hit = false;
        const uint8_t *cam_src = NULL;
        VkSpan cam_ps;
        for (int i = 0; i < si->npush; i++) {
            Range r = st.ubuf[sg][si->push_cb[i] - 3];
            uint32_t o = si->push_off[i];
            pw[i] = r.addr && o + 4 <= (r.size ? r.size : 0x10000) ? *(const uint32_t *)(uintptr_t)(r.addr + o) : 0;  // (as cbuf_info)
            if (r.addr && cam_override_active()) {
                int idx = si->push_cb[i] - 3;
                uint64_t psz = r.size ? r.size : 4096;
                if (psz > sizeof cam_cb) psz = sizeof cam_cb;
                if (cam_tried != idx) {
                    cam_tried = idx;
                    cam_src = NULL;
                    if (r.size == 320 && cam_override_ubo(sg, r.addr, r.size, cam_cb)) cam_src = cam_cb;
                    else if (cam_patched(r.addr, psz, &cam_ps)) cam_src = cam_ps.ptr;
                    cam_hit = cam_src != NULL;
                    if (cam_hit) cc_mark(sg, idx), mv_cam_shared(sg, idx + 3);
                }
                if (cam_hit && o + 4 <= psz) memcpy(&pw[i], cam_src + o, 4);
            }
        }
        rec_CmdPushConstants(cb, pr->layout, sg ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, si->push_base,
                             si->npush * 4u, pw);
    }
    st.ubuf[0][0] = hud_ubuf;
    if (gc_shift && (pr->vi->uses_gmem || pr->fi->uses_gmem))
        gmem_chunk_bind(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, GMEM_CHUNK_SET(STAGE_FRAGMENT),
                        (pr->vi->uses_gmem ? 1u << STAGE_VERTEX : 0) | (pr->fi->uses_gmem ? 1u << STAGE_FRAGMENT : 0));
    if (pr->vi->uses_gmem_store) vc_mark_sbufs(0);
    if (pr->fi->uses_gmem_store) vc_mark_sbufs(1);

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)(uintptr_t)iaddr;
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            if (iaddr % isz == 0 && guest_direct(1, iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                ib = vk_transient_copy(src, (uint64_t)count * isz + 4, 4);
                max_index = index_max(src, count, isz, restart);
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        rec_CmdBindIndexBuffer(cb, ib.buf, ib.off, itype_vk);
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    for (int s = 0; s < 17; s++) {
        if (!(vl.used_streams & (1u << s))) continue;
        VkSpan sp;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else {
            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            if (v.addr && v.size && guest_direct(0, v.addr, v.size, &dbuf, &doff)) {
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff) continue;
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vb_known |= 1u << s;
                rec_CmdBindVertexBuffers(cb, (uint32_t)s, 1, &dbuf, &doff);
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                max_index = index_max(scan_src, icount, scan_isz, scan_restart);
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = vl.stride[s], need;
            if (!stride) need = 256;
            else if (vl.divisor[s]) need = ((uint64_t)base_inst + inst + vl.divisor[s] - 1) / vl.divisor[s] * stride + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else sp = guest_copy(v.addr, need ? need : 16);
        }
        VkDeviceSize off = sp.off;
        if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == off) continue;
        ss.vb[s] = sp.buf; ss.vo[s] = off; ss.vb_known |= 1u << s;
        rec_CmdBindVertexBuffers(cb, (uint32_t)s, 1, &sp.buf, &off);
    }

    if (prof) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    // ---- draw
    // Instanced draws with item spots among their instances (bushsanity: bushes are drawn in batches, each instance's
    // model matrix in vertex storage buffer 0, indexed by instance id): drawn as runs of instances, gold runs tinted
    // (as renderer.m; gl_InstanceIndex includes the base instance, so a run [b + k, b + k + n) draws exactly those).
    // Only for a vertex shader that reads storage buffer 0 (its binding stays from the last draw that set it).
    enum { MAX_RUNS = 64 };
    uint32_t run_at[MAX_RUNS], run_n[MAX_RUNS];
    bool run_gold[MAX_RUNS];
    int nruns = 0;
    if (pr->fi->uses_tint && (pr->vi->ssbo_read & 1) && st.sbuf[0][0].addr) {
        extern bool pot_glow_active(void);
        extern bool pot_instance_gold(const float *m);
        uint64_t recs = st.sbuf[0][0].size / 64;
        if (pot_glow_active() && (uint64_t)base_inst + inst <= recs) {
            const float *m = (const float *)(uintptr_t)st.sbuf[0][0].addr;
            for (uint32_t i = 0; i < inst; i++) {
                bool g = pot_instance_gold(m + (size_t)(base_inst + i) * 16);
                if (nruns && run_gold[nruns - 1] == g) { run_n[nruns - 1]++; continue; }
                if (nruns == MAX_RUNS) { nruns = 0; break; }  // (too fragmented: draw as is)
                run_at[nruns] = i; run_n[nruns] = 1; run_gold[nruns] = g; nruns++;
            }
            if (nruns == 1 && !run_gold[0]) nruns = 0;
        }
    }
    if (!nruns) { run_at[0] = 0; run_n[0] = inst; nruns = 1; run_gold[0] = false; }
    for (int ri = 0; ri < nruns; ri++) {
        if (nruns > 1 || run_gold[0]) {  // this run's tint: a fragment set of its own
            float rtint[RECOLOUR_TINT_FLOATS] = {0};
            extern void pot_gold_tint(float tint[8]);
            if (run_gold[ri]) pot_gold_tint(rtint);
            else recolour_tint_draw(recol, rtint);
            uint32_t rdyn[MAX_BIND], nrdyn = 0;
            VkDescriptorSet rset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, rtint, 0, 0, 0, fii, rdyn, &nrdyn);
            rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 1, 1, &rset, nrdyn, nrdyn ? rdyn : NULL);
        }
        if (!use_index) rec_CmdDraw(cb, count, run_n[ri], first, base_inst + run_at[ri]);
        else rec_CmdDrawIndexed(cb, icount, run_n[ri], 0, base_vertex, base_inst + run_at[ri]);
    }
    stat_draws++;
    cum_draws++;
    if (g_gpuprof_frame && gp_n) {
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
    }
}

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    LOG("[draw] %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" %ux%u/f%#x", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x\n", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    if (getenv("LARECOMP_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)(uintptr_t)st.vbuf[s].addr;
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        for (int c = 0; c < 18; c++) {
            if (!((pr->fi->cbuf_mask >> c) & 1) || !st.ubuf[1][c].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[1][c].addr;
            LOG("[draw]   fcb%d %llx size %u:", c, (unsigned long long)st.ubuf[1][c].addr, (unsigned)st.ubuf[1][c].size);
            for (int k = 0; k < 96 && k * 4 < (int)st.ubuf[1][c].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   tex%d: none\n", i); continue; }
        LOG("[draw]   tex%d: %p %ux%u f%#x lv %u -> %ux%u scale %.4f %.4f%s\n", i, (void *)t, t->width, t->height, t->format,
            b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0, b && b->scalable ? " scalable" : "");
    }
}

// ================================================================== texture copies

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level,
                             uint64_t *row, uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = st.copy_row_stride ? st.copy_row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = st.copy_image_stride ? st.copy_image_stride : *row * hb;
}

static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst) {
    snap_reason = "buf2tex"; snapshots_invalidate(NULL);
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    if (!t || !src) return;
    lazy_write(t, false);
    alias_before_write(t, 0, "upload");
    pclr_flush_tex(t);
    vk_end_pass();
    ring_split();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    TexBackend *b = vk_tex(t, false);  // prior CPU contents uploaded first
    renderer_mark_gpu_owned(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw || b->cpu_bc) {  // (blocks would need the CPU decode: not seen in the game yet)
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> CPU-decoded (ASTC / BC) texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : vk_b_layer(b), array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    if (!t || !dst || dst < HEAP_BASE) return;
    lazy_read(t);
    t = alias_read(t);
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = vk_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if ((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) {
        // the CPU expects guest-sized texels: filter the scaled allocation down first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, vk_b_layer(b), 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)lroundf(t->width * tsx), (int32_t)lroundf(t->height * tsy), 1}},  // (the contents)
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        rec_CmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz;
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : srcimg == b->image ? vk_b_layer(b) : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    rec_CmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    memcpy((void *)(uintptr_t)dst, out.ptr, total);
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

// Scaled depth copies (the game's depth pyramid) are blits, but a depth format needn't support being a blit destination:
// Intel's drivers don't for D32_SFLOAT_S8_UINT (validation on a UHD 770; a suspect in the UHD 630's crash after a
// depth pass, issues #8, #46). There the depth goes the long way round with transfers only: to a buffer, into an
// unsigned-integer colour image with the same bits per texel, blitted (nearest: bits kept) into a second one at the
// new size, back to the buffer, and into the depth image. The regions are copy_texture's, already cut to the
// contents' extent (Dynamic resolution's sub-rect, issue #191's content_extent) and kept inside their levels.
// The scratch buffer and images are sized by the source and destination *levels* (not the regions, which follow the
// render scale), so a changing scale doesn't regrow them; outgrown ones are destroyed once the submissions that may
// use them are done. All of it (and depth_blit_ok's table) belongs to the translating thread: the render thread, or
// the game's GPU thread with LARECOMP_RENDER_THREAD=0 - copy_texture runs nowhere else.
static bool depth_blit_ok(VkFormat f) {
    static VkFormat known[8];
    static bool ok[8];
    static int n;
    for (int i = 0; i < n; i++) if (known[i] == f) return ok[i];
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &fp);
    bool r = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
    if (n < 8) { known[n] = f; ok[n++] = r; }
    if (!r) LOG("[vk] depth format %d can't be blitted here: scaled depth copies go through a colour image\n", f);
    return r;
}

typedef struct { VkImage img; VmaAllocation mem; uint32_t w, h; } ScratchImage;

static bool scratch_image(ScratchImage *si, uint32_t w, uint32_t h, VkFormat fmt) {
    if (si->img && si->w >= w && si->h >= h) return true;
    if (si->w > w) w = si->w;
    if (si->h > h) h = si->h;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage img;
    VmaAllocation mem;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL) != VK_SUCCESS) return false;
    if (si->img) vk_defer_image(si->img, si->mem);  // (no views: never sampled or rendered to)
    vk_image_init_layout(vk_upload_cmd(), img, VK_IMAGE_ASPECT_COLOR_BIT);
    *si = (ScratchImage){img, mem, w, h};
    return true;
}

static void depth_blit_via_color(VkCommandBuffer cb, TexBackend *s, TexBackend *d, uint32_t slv, uint32_t sly, int sx, int sy,
                                 int sw, int sh, uint32_t dlv, uint32_t dly, int dx, int dy, int dw, int dh) {
    if (s->samples != 1 || d->samples != 1) return;  // (buffer copies and blits are single-sample only, as before)
    // bits per texel of the depth aspect in a buffer: 4 (D32 / X8_D24 variants) or 2 (D16)
    uint32_t bpp = s->format == VK_FORMAT_D16_UNORM || s->format == VK_FORMAT_D16_UNORM_S8_UINT ? 2 : 4;
    VkFormat cf = bpp == 2 ? VK_FORMAT_R16_UINT : VK_FORMAT_R32_UINT;
    static VkBuffer buf;
    static VmaAllocation buf_mem;
    static VkDeviceSize buf_size;
    static struct { VkBuffer buf; VmaAllocation mem; uint64_t seq; } old[8];  // outgrown buffers, until their work is done
    static ScratchImage a[2], b[2];  // per colour format (R16 / R32)
    uint64_t done = vk_completed_seq();
    for (int i = 0; i < 8; i++)
        if (old[i].buf && old[i].seq <= done) { vmaDestroyBuffer(g_vk.vma, old[i].buf, old[i].mem); old[i].buf = VK_NULL_HANDLE; }
    uint32_t slw = level_extent(s->width, slv), slh = level_extent(s->height, slv);
    uint32_t dlw = level_extent(d->width, dlv), dlh = level_extent(d->height, dlv);
    VkDeviceSize need = (VkDeviceSize)(slw * slh > dlw * dlh ? slw * slh : dlw * dlh) * bpp;
    if (need > buf_size) {
        if (need < buf_size * 2) need = buf_size * 2;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = need,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkBuffer nb;
        VmaAllocation nm;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &nb, &nm, NULL) != VK_SUCCESS) return;
        if (buf) {
            int i = 0;
            while (i < 8 && old[i].buf) i++;
            if (i < 8) old[i].buf = buf, old[i].mem = buf_mem, old[i].seq = vk_pending_seq();
            // (else kept, never freed: 8 outgrown in flight at once, with each at least twice the last - not seen)
        }
        buf = nb; buf_mem = nm; buf_size = need;
    }
    int k = bpp == 2 ? 0 : 1;
    if (!scratch_image(&a[k], slw, slh, cf) || !scratch_image(&b[k], dlw, dlh, cf)) return;
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, slv, sly, 1}, .imageOffset = {sx, sy, 0},
                           .imageExtent = {(uint32_t)sw, (uint32_t)sh, 1}};
    rec_CmdCopyImageToBuffer(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &c);
    vk_full_barrier(cb);
    c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageOffset = (VkOffset3D){0, 0, 0};
    rec_CmdCopyBufferToImage(cb, buf, a[k].img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_full_barrier(cb);
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {sw, sh, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {dw, dh, 1}}};
    rec_CmdBlitImage(cb, a[k].img, VK_IMAGE_LAYOUT_GENERAL, b[k].img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
    vk_full_barrier(cb);
    c.imageExtent = (VkExtent3D){(uint32_t)dw, (uint32_t)dh, 1};
    rec_CmdCopyImageToBuffer(cb, b[k].img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &c);
    vk_full_barrier(cb);
    c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_DEPTH_BIT, dlv, dly, 1};
    c.imageOffset = (VkOffset3D){dx, dy, 0};
    rec_CmdCopyBufferToImage(cb, buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static bool depth_upsample_draw(VkCommandBuffer cb, TexBackend *s, TexBackend *d, uint32_t slv, uint32_t sly, int sx, int sy,
                                int sw, int sh, uint32_t dlv, uint32_t dly, int dx, int dy, int dw, int dh);
static bool copy_aliased;  // (the last copy_texture made an alias instead of a copy)
static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    snap_reason = "tex2tex"; snapshots_invalidate(NULL);
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    lazy_read(st_), lazy_write(dt, false);  // (LARECOMP_VR_COPY_LAZY)
    vk_end_pass();
    if (npclr) pclr_flush_tex(st_), pclr_flush_tex(dt);  // (LARECOMP_VR_CLEAR_DEFER) either one's clear first
    ring_split();  // (the source may upload through the ring: a list of copies alone can fill it)
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "e%d copy texture %ux%u f%#x -> %ux%u f%#x (%06llx -> %06llx)", g_eye, st_->width, st_->height, st_->format,
            dt->width, dt->height, dt->format, (unsigned long long)((uintptr_t)st_ & 0xffffff), (unsigned long long)((uintptr_t)dt & 0xffffff));
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    renderer_mark_gpu_owned(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    // (VR mode) an image of the eyes' shape into one of the UI's own (the scene into the window image, in a frame that
    // shows it on the panel), and the other way
    bool same_size = st_->width == dt->width && st_->height == dt->height && s->scalable && d->scalable;
    bool eye_to_ui = same_size && renderer_texture_ui(dt) && !renderer_texture_ui(st_);
    if (same_size && renderer_texture_ui(st_) && !renderer_texture_ui(dt)) {
        static int n;
        if (n++ < 8) LOG("[stereo] a copy of the UI's image into one of the eyes' shape, %ux%u fmt %#x: stretched\n", dt->width, dt->height, dt->format);
    }
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)lroundf(st_->width * ssx), sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)lroundf(st_->height * ssy);
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)lroundf(dt->width * dsx), dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)lroundf(dt->height * dsy);
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    sly += vk_b_layer(s), dly += vk_b_layer(d);  // (multiview storage: the eye's layer of a twin)
    {   // whole-image regions are the contents' extent in the level, and every region stays inside its level: scaled
        // allocations (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies /
        // blits are undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's
        // users). Dynamic resolution draws into the top-left part of the allocation: the rest holds older frames, and
        // a whole-image copy of it into a texture of another scale (the save slot's screenshot, 192x108) took those
        // along (the frame small in a corner, stale frames around it)
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        int scw = content_extent(slw, s->scalable, s->sx, s->ax), sch = content_extent(slh, s->scalable, s->sy, s->ay);
        int dcw = content_extent(dlw, d->scalable, d->sx, d->ax), dch = content_extent(dlh, d->scalable, d->sy, d->ay);
        bool same_part = slw == dlw && slh == dlh && scw == dcw && sch == dch;  // (contents in the same part of equal images)
        if (!sr[3]) sw = scw - sx0;
        if (!sr[4]) sh = sch - sy0;
        if (!dr[3]) dw = dcw - dx0;
        if (!dr[4]) dh = dch - dy0;
        if (same_part && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == scw && sh == sch && dw == dcw && dh == dch)
            sw = dw = slw, sh = dh = slh;  // (the same part of images of one size: the whole image, which may alias)
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (eye_to_ui) {  // the panel shows the centre 16:9 part of it, as of a draw (draw_, the UI's box)
            float u = fminf(ssx, ssy);
            sx0 = (int)lroundf((st_->width * (ssx - u)) * 0.5f + sr[0] * u), sy0 = (int)lroundf((st_->height * (ssy - u)) * 0.5f + sr[1] * u);
            sw = (int)lroundf((sr[3] ? sr[3] : (int)st_->width - sr[0]) * u), sh = (int)lroundf((sr[4] ? sr[4] : (int)st_->height - sr[1]) * u);
            if (sx0 + sw > slw) sw = slw - sx0;
            if (sy0 + sh > slh) sh = slh - sy0;
        }
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
    if (g_debug_frame || ct_on())
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    // NVN's copy flag 8 mirrors the copy vertically (see renderer.m): never an alias or a plain copy
    bool mirror_y = (flags & 8) && !(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));
    if (!mirror_y && copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && alias_make(st_, dt, s, d)) {
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        if (pl_any()) pl_copy("alias", g_eye, st_, dt, sw, sh, dw, dh, true, 0);
        copy_aliased = true;
        return;
    }
    if (pl_any())
        pl_copy(s->samples > 1 && d->samples == 1 ? "resolve" : !mirror_y && sw == dw && sh == dh && s->format == d->format ? "copy" : "blit", g_eye,
                st_, dt, sw, sh, dw, dh, dx0 == 0 && dy0 == 0 && dw == (int)level_extent(d->width, dlv) && dh == (int)level_extent(d->height, dlv),
                vk_b_layered(d) ? vk_eye_layer : 0);
    alias_before_write(dt, 0, "copy dst");
    if (naliases) s = alias_read(st_)->backend;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (!mirror_y && s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        rec_CmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        return;
    }
    if (s->samples != d->samples) return;
    if (!mirror_y && sw == dw && sh == dh && s->format == d->format) {
        VkImageCopy c = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                         .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        rec_CmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        return;
    }
    // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
    bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (depth && s->format != d->format) return;
    static int via_color = -1;  // LARECOMP_VK_DEPTH_BLIT_VIA_COLOR=1: always (tests on GPUs that can blit depth)
    if (via_color < 0) via_color = getenv("LARECOMP_VK_DEPTH_BLIT_VIA_COLOR") ? atoi(getenv("LARECOMP_VK_DEPTH_BLIT_VIA_COLOR")) : 0;
    // a depth copy that upsamples, or rescales by an uneven ratio between images of different scales (the AO depth at the
    // Deck's 0.667x: 640x400 -> 480x270, issue #413), interpolates (as metal.m / renderer.m do: issue #356); nearest
    // skipped rows unevenly there. LARECOMP_DEPTH_UP_NEAREST=1: as before
    static int up_nearest = -1;
    if (up_nearest < 0) up_nearest = getenv("LARECOMP_DEPTH_UP_NEAREST") != NULL;
    bool uneven = dw > sw || dh > sh || ((ssx != dsx || ssy != dsy) && (sw % dw || sh % dh));
    if (depth && !up_nearest && (sa & da & VK_IMAGE_ASPECT_DEPTH_BIT) && uneven &&
        depth_upsample_draw(cb, s, d, slv, sly, sx0, sy0, sw, sh, dlv, dly, dx0, dy0, dw, dh))
        return;
    if (depth && (sa & da & VK_IMAGE_ASPECT_DEPTH_BIT) && (via_color || !depth_blit_ok(d->format) || !depth_blit_ok(s->format))) {
        dl_note("  depth blit via colour %p lv%u (%d,%d %dx%d) -> %p lv%u (%d,%d %dx%d)", (void *)s->image, slv, sx0, sy0, sw, sh,
                (void *)d->image, dlv, dx0, dy0, dw, dh);
        depth_blit_via_color(cb, s, d, slv, sly, sx0, sy0, sw, sh, dlv, dly, dx0, dy0, dw, dh);
        return;
    }
    VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sly, 1},
                      .srcOffsets = {{sx0, mirror_y ? sy0 + sh : sy0, 0}, {sx0 + sw, mirror_y ? sy0 : sy0 + sh, 1}},
                      .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dly, 1},
                      .dstOffsets = {{dx0, dy0, 0}, {dx0 + dw, dy0 + dh, 1}}};
    bool linear = ((flags & 1) || eye_to_ui) && !depth && !rt_kind(st_->format);
    dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
            s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
    rec_CmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// (LARECOMP_VR_COPY_LAZY, above) is this the scene's copy? Then it waits: true
static bool lazy_copy(const TexRefRec *sr, const TexRefRec *dr, uint64_t flags) {
    NvnTexture *s = (NvnTexture *)(uintptr_t)sr->tex, *d = (NvnTexture *)(uintptr_t)dr->tex;
    if (lazy.off || g_eye != 0 || !g_mv_run || !s || !d || s == d || !vr_saving(VR_COPY_LAZY) || !wx_scene_w) return false;
    TexBackend *a = s->backend, *b = d->backend;
    if (!a || !b || !a->image || !b->image || !vk_b_layered(a) || !vk_b_layered(b) || s->width != wx_scene_w || a->width != b->width || a->height != b->height ||
        s->width != d->width || s->height != d->height || a->aspect != VK_IMAGE_ASPECT_COLOR_BIT || b->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        vk_format(d->format) != VK_FORMAT_R16G16B16A16_SFLOAT || a->samples != 1 || b->samples != 1 || a->levels != 1 || b->levels != 1 || a->ui || b->ui ||
        renderer_texture_presented(d) || (sr->has_view && !view_plain(&sr->view, s)) || (dr->has_view && !view_plain(&dr->view, d)))
        return false;
    for (int i = 0; i < 5; i++) if ((i < 3 || (sr->region[i] && sr->region[i] != (int32_t)(i == 3 ? s->width : s->height))) && sr->region[i]) return false;
    for (int i = 0; i < 5; i++) if ((i < 3 || (dr->region[i] && dr->region[i] != (int32_t)(i == 3 ? d->width : d->height))) && dr->region[i]) return false;
    lazy_write(d, true);  // (one that waits for the same destination)
    if (lazy.n == (int)(sizeof lazy.c / sizeof lazy.c[0])) return false;
    if (npclr) pclr_flush_tex(s), pclr_flush_tex(d);
    alias_before_write(d, 0, "copy dst");
    renderer_mark_gpu_owned(d);  // (copy_texture's bookkeeping, as if it had been made)
    renderer_texture_first_write(d);
    renderer_texture_level_fresh(d);
    lazy.c[lazy.n++] = (LazyCopy){*sr, *dr, flags, s, d, NULL};
    if (pl_any()) pl_note("scene copy waits %06x>%06x", (unsigned)((uintptr_t)s & 0xffffff), (unsigned)((uintptr_t)d & 0xffffff));
    return true;
}

// (VR pass diet) the whole of src into dst, both twinned scene-sized targets of one format (vr_diet.c)
static void diet_copy(NvnTexture *src, NvnTexture *dst) {
    post_read(src, true), post_write(dst, true);  // (LARECOMP_VR_POST_FOLD)
    TexRefRec s = {.tex = (uint64_t)(uintptr_t)src}, d = {.tex = (uint64_t)(uintptr_t)dst};
    int nl = g_mv_run && g_eye == 0 && dst && vk_b_layered(dst->backend) ? 2 : 1;  // (multiview run: both layers)
    for (int l = 0; l < nl; l++) {
        if (nl == 2) vk_eye_layer = l;
        copy_aliased = false;
        copy_texture(&s, &d, 0);
        if (copy_aliased) break;  // (an alias of the whole image stands for both layers)
    }
    if (nl == 2) vk_eye_layer = 0;
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

// ---- decoded video into its texture (textures.c renderer_upload_nv12 / upload_pending, render thread): the NV12
// planes go into two images (R8, R8G8: reused while the size stays), and a fullscreen draw converts them into the
// texture through a UNORM view (the bytes as the RGBA upload wrote them: no sRGB encoding). Recorded into the upload
// command buffer, ahead of the frame that samples the texture.
static bool nv12_plane(TexBackend *p, VkFormat f, uint32_t w, uint32_t h, VkCommandBuffer cb) {
    if (p->image) vk_views_forget(p);  // (a new size: the old image is left to the driver's teardown - one per movie size)
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    *p = (TexBackend){0};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &p->image, &p->mem, NULL) != VK_SUCCESS) { p->image = VK_NULL_HANDLE; return false; }
    vk_image_init_layout(cb, p->image, VK_IMAGE_ASPECT_COLOR_BIT);
    p->format = f; p->width = w; p->height = h; p->depth = 1; p->levels = p->layers = p->samples = 1;
    p->aspect = VK_IMAGE_ASPECT_COLOR_BIT; p->base_type = VK_IMAGE_VIEW_TYPE_2D; p->gpu_owned = true;
    return true;
}

void vk_convert_nv12(TexBackend *b, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    static TexBackend py, puv;
    static VkDescriptorSetLayout dsl;
    static VkPipelineLayout layout;
    static VkPipeline pipes[2];  // RGBA8, BGRA8 targets
    VkCommandBuffer cb = vk_upload_cmd();
    bool bgra = b->format == VK_FORMAT_B8G8R8A8_UNORM || b->format == VK_FORMAT_B8G8R8A8_SRGB;
    VkFormat raw = bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    if (!layout) {
        VkDescriptorSetLayoutBinding bd[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
                                              {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bd};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &dsl));
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &layout));
        LOG("[movie] video frames converted to RGBA on the GPU\n");
    }
    if (!pipes[bgra]) {
        VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vk_builtin_shader("nv12.vert"), .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = vk_builtin_shader("nv12.frag"), .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
        VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                                   .pAttachments = &cba};
        VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        uint32_t ndyn = 2;
        fullscreen_vertex_dyn(dyn, &ndyn, 3);
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn,
                                               .pDynamicStates = dyn};
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                            .pColorAttachmentFormats = &raw};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                           .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                           .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                           .pDepthStencilState = &ds, .pColorBlendState = &cbs, .pDynamicState = &dy, .layout = layout};
        if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pipes[bgra]) != VK_SUCCESS) {
            LOG("[movie] NV12 pipeline failed\n");
            pipes[bgra] = VK_NULL_HANDLE;
            return;
        }
    }
    if (py.width != w || py.height != h || !py.image)
        if (!nv12_plane(&py, VK_FORMAT_R8_UNORM, w, h, cb) || !nv12_plane(&puv, VK_FORMAT_R8G8_UNORM, w / 2, h / 2, cb)) return;
    VkComponentMapping ident = {0};  // (VK_COMPONENT_SWIZZLE_IDENTITY)
    VkImageView vy = vk_image_view(&py, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8_UNORM, 0, 1, 0, 1, ident, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView vuv = vk_image_view(&puv, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8_UNORM, 0, 1, 0, 1, ident, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView vt = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, raw, 0, 1, 0, 1, ident, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!vy || !vuv || !vt) return;
    VkSpan s = vk_transient_copy(nv12, (uint64_t)uv_off + (uint64_t)stride * (h / 2), 16);
    VkBufferImageCopy c[2] = {
        {.bufferOffset = s.off, .bufferRowLength = stride, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {w, h, 1}},
        {.bufferOffset = s.off + uv_off, .bufferRowLength = stride / 2, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {w / 2, h / 2, 1}}};
    vk_full_barrier(cb);
    rec_CmdCopyBufferToImage(cb, s.buf, py.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c[0]);
    rec_CmdCopyBufferToImage(cb, s.buf, puv.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c[1]);
    vk_full_barrier(cb);
    VkDescriptorSet set = vk_alloc_set(dsl);
    VkDescriptorImageInfo ii[2] = {{vk_default_sampler(true), vy, VK_IMAGE_LAYOUT_GENERAL},
                                   {vk_default_sampler(true), vuv, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wr[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[1]}};
    rec_UpdateDescriptorSets(2, wr);
    uint32_t rw = w < b->width ? w : b->width, rh = h < b->height ? h : b->height;
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = vt,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {rw, rh}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[bgra]);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    VkViewport vp = {0, 0, (float)rw, (float)rh, 0, 1};
    VkRect2D sc = {{0, 0}, {rw, rh}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_full_barrier(cb);
}

// rcas: present_rcas.frag (FSR 1's sharpen folded into the present: post_process)
static VkPipeline present_pipeline_ex(VkFormat fmt, bool rcas) {
    static struct { VkFormat f; bool r; VkPipeline p; } cache[8];
    for (int i = 0; i < 8; i++) if (cache[i].p && cache[i].f == fmt && cache[i].r == rcas) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        // (vertex: flip + crop, 32 bytes; fragment: the screen filter, 16 more)
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(rcas ? "present_rcas.frag" : "present.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    uint32_t ndyn = 2;
    fullscreen_vertex_dyn(dyn, &ndyn, 3);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 8; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].r = rcas; cache[i].p = p; break; }
    return p;
}
static VkPipeline present_pipeline(VkFormat fmt) { return present_pipeline_ex(fmt, false); }

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
static VkImageView raw_view_layer(TexBackend *b, uint32_t layer) {
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, layer, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}
static VkImageView raw_view(TexBackend *b) { return raw_view_layer(b, 0); }
uint32_t vk_debug_save_layer;  // (vk_stereo_dump, the debug frame's pass dumps: the layer renderer_save_texture_tex reads)
#define save_layer vk_debug_save_layer

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX. Each pass: a fullscreen triangle into an RGBA8 image (gamma-encoded, like the input);
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

static void post_layout_init(void) {  // (post passes and depth_upsample_draw: up to three inputs, 32 bytes of constants)
    if (post_layout) return;
    VkDescriptorSetLayoutBinding b[3];
    for (uint32_t i = 0; i < 3; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
    VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
}

// kind: 0 a plain post pass; 1 SMAA edges also writing stencil 1 where they draw, 2 SMAA weights only where the
// stencil is 1 (g_vk.smaa_stencil; dsfmt: the stencil format)
static VkPipeline post_pipeline_kind(const char *fs, int kind, VkFormat dsfmt) {
    static struct { const char *fs; int kind; VkFormat f; VkPipeline p; } cache[16];
    for (int i = 0; i < 16; i++) if (cache[i].p && cache[i].fs == fs && cache[i].kind == kind && cache[i].f == dsfmt) return cache[i].p;
    post_layout_init();
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    uint32_t ndyn = 2;
    fullscreen_vertex_dyn(dyn, &ndyn, 3);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (kind == 1 || kind == 2) {
        ri.stencilAttachmentFormat = dsfmt;
        VkStencilOpState so = {.failOp = VK_STENCIL_OP_KEEP, .passOp = kind == 1 ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP,
                               .depthFailOp = VK_STENCIL_OP_KEEP, .compareOp = kind == 1 ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL,
                               .compareMask = 0xFF, .writeMask = kind == 1 ? 0xFF : 0, .reference = 1};
        ds.stencilTestEnable = VK_TRUE;
        ds.front = ds.back = so;
    }
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 16; i++) if (!cache[i].p) { cache[i].fs = fs; cache[i].kind = kind; cache[i].f = dsfmt; cache[i].p = p; break; }
    return p;
}

// Post image `i` at w x h (RGBA8, kept until the size changes). 0, 1: SMAA edges / weights, 2: SMAA output,
// 3, 4: FSR EASU / RCAS.
static TexBackend *post_image(int i, uint32_t w, uint32_t h) {
    static TexBackend img[5];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = VK_FORMAT_R8G8B8A8_UNORM; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        rec_CmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
// post_area_w / _h (> 0): only that top-left part of dst (Dynamic resolution: the contents' part)
static uint32_t post_area_w, post_area_h;
// (g_vk.smaa_stencil) a stencil image at w x h for SMAA's edge mask (kept until the size changes; NULL: none usable)
static TexBackend *smaa_stencil_image(VkCommandBuffer cb, uint32_t w, uint32_t h) {
    static TexBackend img;
    static bool unusable;
    TexBackend *d = &img;
    if (unusable) return NULL;
    if (d->image && (d->width != w || d->height != h)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        static const VkFormat cand[3] = {VK_FORMAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
        VkFormat f = VK_FORMAT_UNDEFINED;
        for (int i = 0; i < 3 && !f; i++) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(g_vk.phys, cand[i], &fp);
            if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) f = cand[i];
        }
        if (!f) { unusable = true; LOG("[vk] SMAA stencil: no stencil format, off\n"); return NULL; }
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) { d->image = VK_NULL_HANDLE; return NULL; }
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1; d->samples = 1;
        d->aspect = f == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(cb, d->image, d->aspect);
        LOG("[vk] SMAA stencil image %ux%u format %d\n", w, h, f);
    }
    return d;
}

static void post_pass_ex(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                         bool clear, TexBackend *sten, int kind);
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear) {
    post_pass_ex(cb, fs, srcs, n, dst, pc, clear, NULL, 0);
}
// sten / kind (g_vk.smaa_stencil): kind 1 clears sten and writes 1 where the pass draws, kind 2 draws only there
static void post_pass_ex(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                         bool clear, TexBackend *sten, int kind) {
    if (!sten) kind = 0;
    uint32_t aw = post_area_w && post_area_w < dst->width ? post_area_w : dst->width;
    uint32_t ah = post_area_h && post_area_h < dst->height ? post_area_h : dst->height;
    // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    VkPipeline pipe = post_pipeline_kind(fs, kind, sten ? sten->format : VK_FORMAT_UNDEFINED);
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {aw, ah}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    VkRenderingAttachmentInfo sa = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (kind) {
        static const VkComponentMapping id = {0};
        sa.imageView = vk_image_view(sten, VK_IMAGE_VIEW_TYPE_2D, sten->format, 0, 1, 0, 1, id, sten->aspect);
        sa.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        sa.loadOp = kind == 1 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        sa.storeOp = kind == 1 ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        ri.pStencilAttachment = &sa;
    }
    rec_CmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    rec_UpdateDescriptorSets((uint32_t)n, w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {aw, ah}};  // (the viewport stays the whole image: gl_FragCoord is the pixel)
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    rec_CmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
}

// Depth copy that upsamples (copy_texture): a fullscreen draw writing bilinear depth (depthup.frag) into the destination
// rectangle; stencil is kept. Nearest copies (blit / via colour) made stairs of sloped ground when the guest-sized AO
// depth (textures.c tex_ao) comes from a scaled pyramid of lower resolution: dark horizontal lines in the
// game's ambient occlusion (issue #356, 25% in a window). A placeholder colour attachment, as game passes get on Intel
// (a depth-only pass crashed the UHD 630's driver). False: the copy falls back to the nearest paths.
static bool depth_upsample_draw(VkCommandBuffer cb, TexBackend *s, TexBackend *d, uint32_t slv, uint32_t sly, int sx, int sy,
                                int sw, int sh, uint32_t dlv, uint32_t dly, int dx, int dy, int dw, int dh) {
    if (s->samples != 1 || d->samples != 1 || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return false;
    static VkPipeline pipes[4];
    static VkFormat fmts[4];
    VkFormat df = d->format;
    bool sten = (d->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    VkPipeline pipe = VK_NULL_HANDLE;
    int slot = -1;
    for (int i = 0; i < 4; i++) {
        if (pipes[i] && fmts[i] == df) { pipe = pipes[i]; break; }
        if (!pipes[i] && slot < 0) slot = i;
    }
    if (!pipe) {  // (before the rendering begins, as post_pass_ex)
        if (slot < 0) return false;
        post_layout_init();
        VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vk_builtin_shader("post.vert"), .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = vk_builtin_shader("depthup.frag"), .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0};
        VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                   .attachmentCount = 1, .pAttachments = &cba};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                                                    .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE,
                                                    .depthCompareOp = VK_COMPARE_OP_ALWAYS};
        VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        uint32_t ndyn = 2;
        fullscreen_vertex_dyn(dyn, &ndyn, 3);
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn,
                                               .pDynamicStates = dyn};
        VkFormat cf = VK_FORMAT_R8_UNORM;
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                            .pColorAttachmentFormats = &cf, .depthAttachmentFormat = df,
                                            .stencilAttachmentFormat = sten ? df : VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                           .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                           .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                           .pDepthStencilState = &ds, .pColorBlendState = &cbs, .pDynamicState = &dy,
                                           .layout = post_layout};
        if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pipe) != VK_SUCCESS) return false;
        pipes[slot] = pipe; fmts[slot] = df;
        LOG("[vk] upsampling depth copies interpolate (format %d)\n", df);
    }
    static const VkComponentMapping id = {0};
    VkImageView src = vk_image_view(s, VK_IMAGE_VIEW_TYPE_2D, s->format, slv, 1, sly, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView dst = vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, dlv, 1, dly, 1, id, d->aspect);
    uint32_t lw = level_extent(d->width, dlv), lh = level_extent(d->height, dlv);
    VkImageView col = vk_dummy_color_view(lw, lh, 1);
    if (!src || !dst || !col) return false;
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = col,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE};
    VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dst,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{dx, dy}, {(uint32_t)dw, (uint32_t)dh}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = &da,
                          .pStencilAttachment = sten ? &da : NULL};
    rec_CmdBeginRendering(cb, &ri);
    VkDescriptorSet set = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(false), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &set, 0, NULL);
    VkViewport vp = {(float)dx, (float)dy, (float)dw, (float)dh, 0, 1};
    VkRect2D sc = {{dx, dy}, {(uint32_t)dw, (uint32_t)dh}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    float pc[8] = {(float)dx, (float)dy, (float)sw / (float)dw, (float)sh / (float)dh,
                   (float)sx, (float)sy, (float)(sx + sw - 1), (float)(sy + sh - 1)};
    rec_CmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    ss_forget();  // (the next game draw binds its own pipeline and state)
    vk_full_barrier(cb);
    return true;
}

// The view the present samples: the game image, or its anti-aliased / upscaled version. ow x oh: the whole image's
// size in the window (its crop is drawn into the viewport).
// rcas_present: the present draws the upscaled image 1:1 (no crop), so FSR's sharpen can run in it (*rcas_done false):
// one pass and one full-window image less (LARECOMP_VK_RCAS_PASS=1: the separate pass anyway).
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, float fx, float fy, double ow_d, double oh_d, bool *upscaled,
                                bool rcas_present, bool *rcas_done) {
    VkImageView v = raw_view(b);
    bool smaa = g_settings.antialias == AA_SMAA && !vr_diet(DIET_SMAA);  // (VR: the window image is the HUD quad's)
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    uint32_t cw = (uint32_t)lroundf(b->width * fx), ch = (uint32_t)lroundf(b->height * fy);  // (the contents' size)
    bool fsr = g_settings.upscaler == UPSCALE_FSR1 && (ow > cw + 1 || oh > ch + 1);  // (an upscale only)
    *upscaled = fsr;
    static int rcas_pass = -1;
    if (rcas_pass < 0) rcas_pass = getenv("LARECOMP_VK_RCAS_PASS") && atoi(getenv("LARECOMP_VK_RCAS_PASS"));
    *rcas_done = !(fsr && rcas_present && !rcas_pass);
    if (!smaa && !fsr) return v;
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height), *weights = post_image(1, b->width, b->height);
        TexBackend *out = post_image(2, b->width, b->height);
        // Dynamic resolution: only the contents' part, and 64 pixels past it (the edge searches reach 2 x 16 pixels, so
        // the contents' pixels never read past it) - the window step's cost then scales with the factor like the game's
        post_area_w = cw + 64, post_area_h = ch + 64;
        // (g_vk.smaa_stencil, integrated GPUs) the weights only where the edge pass found edges (its shader discards
        // the others), as SMAA's reference integration does with a stencil
        TexBackend *sten = g_vk.smaa_stencil ? smaa_stencil_image(cb, b->width, b->height) : NULL;
        VkImageView in[3] = {v};
        post_pass_ex(cb, "smaa_edge.frag", in, 1, edges, m, true, sten, 1);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass_ex(cb, "smaa_weight.frag", wi, 3, weights, m, true, sten, 2);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        post_area_w = post_area_h = 0;
        v = post_view(out);
    }
    if (fsr) {
        float iw = (float)cw, ih = (float)ch;  // (EASU fetches texels of the contents: a larger texture needs no uv scale)
        TexBackend *e = post_image(3, ow, oh);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        v = post_view(e);
    }
    if (fsr && *rcas_done) {
        TexBackend *r = post_image(4, ow, oh);
        float pr[8] = {exp2f(-0.2f), 0, 0, 0, (float)ow, (float)oh};  // (sharpness 0.2 stops: AMD's default)
        VkImageView ri_[3] = {v};
        post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
        v = post_view(r);
    }
    vk_full_barrier(cb);
    vk_frame_resume();
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pfs = -1;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || smaa != psm || fsr != pfs)
            LOG("[post] %ux%u%s%s -> %ux%u\n", b->width, b->height, smaa ? " smaa" : "", fsr ? " fsr1" : "", ow, oh);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = smaa; pfs = fsr;
    }
    return v;
}

// The game image as drawn into the window this frame (its view, the uv rect shown): NULL until vk_present_draw
// (device.c vk_frame_begin clears it)
VkImageView g_vk_scene_view;
float g_vk_scene_uv[4];

// The image vk_present_draw shows for the presented texture b: the HUD clone in a frame with the scene's composite.
const TexBackend *vk_present_source(const TexBackend *b) { return st_hud_alpha && g_hud_ok && g_hud.backend ? g_hud.backend : b; }

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (hud_log() && g_eye_out_ok) {  // (hudbox diagnostics) presents with / without the HUD clone
        static unsigned n_alpha, n_opaque, n;
        if (st_hud_alpha) n_alpha++; else n_opaque++;
        if (!st_hud_alpha && n_opaque < 40) LOG("[hudlog] opaque present at frame %llu\n", (unsigned long long)renderer_exec_frame());
        if (++n % 300 == 0) { extern const char *game_level_name(void); LOG("[hudlog] presents: %u with the HUD clone, %u opaque (level %s)\n", n_alpha, n_opaque, game_level_name()); n_alpha = n_opaque = 0; }
    }
    if (st_hud_alpha && g_hud_ok && g_hud.backend) b = g_hud.backend;  // (stereo: the HUD clone, alpha and all)
    g_hud_win = NULL;
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    // Dynamic: the image occupies the top-left part of the texture; FSR maps that part to its whole output, otherwise
    // the present samples the part
    float fx = b->scalable && b->ax > 0 ? b->sx / b->ax : 1, fy = b->scalable && b->ay > 0 ? b->sy / b->ay : 1;
    bool upscaled = false, rcas_done = true;
    bool whole = pv[4] == 0 && pv[5] == 0 && pv[6] == 1 && pv[7] == 1;  // (no crop: the upscaled image lands 1:1)
    VkImageView src = st_hud_alpha ? raw_view(b)  // (stereo's HUD: no SMAA / FSR, which drop the alpha)
                    : post_process(cb, b, fx, fy, pv[6] > 0 ? vw / pv[6] : vw, pv[7] > 0 ? vh / pv[7] : vh, &upscaled, whole, &rcas_done);
    float pvc[8];
    memcpy(pvc, pv, sizeof pvc);
    if (!upscaled) { pvc[4] *= fx; pvc[5] *= fy; pvc[6] *= fx; pvc[7] *= fy; }
    pv = pvc;
    g_vk_scene_view = src;  // (the open menu's glare guard reads it: runtime/ui/plastic.mm)
    memcpy(g_vk_scene_uv, pv + 4, sizeof g_vk_scene_uv);
    VkPipeline p = present_pipeline_ex(g_vk.sc_format, !rcas_done);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = vk_sc_viewport(vx, vy, vw, vh);  // (turned with the swapchain's pre-rotation, as the triangle: pc[1])
    rec_CmdSetViewport(cb, 0, 1, &vp);
    float pc[12];
    memcpy(pc, pv, 32);
    pc[1] = (float)g_vk.sc_quarter;
    screen_filter_params(pc + 8);
    pc[11] = st_hud_alpha ? 1.0f : 0.0f;  // (stereo: this frame's window image is the HUD over a transparent clear)
    st_hud_alpha = false;
    rec_CmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_phys.width, (float)g_vk.sc_phys.height, 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &full);
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
// Only the part its contents occupy (Dynamic resolution: the top-left part; the rest holds older frames).
void renderer_save_texture_tex(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_")) memcpy(crop, vk_shot_crop(), sizeof crop);
    float fx = (float)content_extent((int)b->width, b->scalable, b->sx, b->ax) / (float)b->width;
    float fy = (float)content_extent((int)b->height, b->scalable, b->sy, b->ay) / (float)b->height;
    crop[0] *= fx; crop[1] *= fy; crop[2] *= fx; crop[3] *= fy;
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkPipeline p = present_pipeline(VK_FORMAT_R8G8B8A8_UNORM);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view_layer(b, save_layer), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &wr);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    float pv[12] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
    if (strstr(path, "frame_")) screen_filter_params(pv + 8);  // (shots of the game image: as shown)
    rec_CmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pv);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    rec_CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_save_png(path, out.ptr, w, h);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// ================================================================== executor (renderer.m exec_list)
static void exec_list(uint64_t handle, int depth) {
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = r->extra;
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) exec_list(h[i], depth + 1);
            break;
        }
        case CMD_BIND_PROGRAM: st.program = (NvnProgram *)(uintptr_t)r->x[0]; break;
        case CMD_BIND_BLEND: { uint8_t *b = x; memcpy(st.blend[b[0] & 7], b, 8); break; }
        case CMD_BIND_CHANNEL_MASK: memcpy(&st.channel_mask, x, 4); break;
        case CMD_BIND_COLOR: memcpy(st.color_state, x, 4); break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE: memcpy(st.ms, x, 0x18); break;
        case CMD_BIND_POLYGON: memcpy(st.poly, x, 4); break;
        case CMD_BIND_VERTEX_ATTRIB:
            st.nattrib = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.attrib, x, st.nattrib * 4);
            break;
        case CMD_BIND_VERTEX_STREAM:
            st.nstream = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.stream, x, st.nstream * 8);
            break;
        case CMD_BIND_VERTEX_BUFFERS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++)
                memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            static int always = -1;
            if (always < 0) always = getenv("LARECOMP_VK_PASS_RESTART") != NULL;
            if (always || memcmp(&prev, &st.rt, sizeof prev)) st.rt_dirty = true;
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: {
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            if (getenv("LARECOMP_LOG_CLEARS") && index < st.rt.ncolor && st.rt.color[index])
                LOG("[cclear] frame %llu idx %d %ux%u f%#x mask %#x\n", (unsigned long long)renderer_present_count(), index,
                    st.rt.color[index]->width, st.rt.color[index]->height, st.rt.color[index]->format, (uint32_t)r->x[2]);
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            if (eye1_skip_rt() || ib_skip_rt(1) || post_reuse(st.rt.ncolor ? st.rt.color[0] : NULL, 1)) break;
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            if (index < st.rt.ncolor && st.rt.color[index] && (lazy.n || pf.n || post_bits(st.rt.color[index]))) {
                NvnTexture *t = st.rt.color[index];
                bool whole = (r->x[2] & 0xF) == 0xF && (!st.rt.has_cview[index] || view_plain(&st.rt.cview[index], t)) && st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 &&
                             (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)t->width && (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)t->height;
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < t->width || st.rt.color[i]->height < t->height)) whole = false;
                if (st.rt.depth && (st.rt.depth->width < t->width || st.rt.depth->height < t->height)) whole = false;
                lazy_write(t, whole);
                post_write(t, whole);
            }
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t || (g_eye == 1 && (!vk_tex_twinned(t) || (g_mv_run && vk_b_layered(t->backend))))) break;  // (mv: eye 0 did both)
            if (g_interp_replaying && g_eye == 0 && ib_shared_skip_on() && !vk_tex_twinned(t)) { ib_shared_skipped[1]++; break; }
            if (post_reuse(t, 1)) break;
            if (g_eye == 0 && g_mv_run && vk_tex_twinned(t) && !vk_b_layered(t->backend)) mv_need_eye1 = true;
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            alias_before_write(t, 0, "clear");
            {
                bool whole = (!ct->has_view || view_plain(&ct->view, t)) && region_whole(ct->region, t) && ((uint32_t)r->x[4] == 0 || ((uint32_t)r->x[4] & 0xF) == 0xF);
                lazy_write(t, whole);
                post_write(t, whole);
            }
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            if (eye1_skip_rt() || ib_skip_rt(1) || post_reuse(st.rt.ncolor ? st.rt.color[0] : st.rt.depth, 1)) break;
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth && naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < d->width || st.rt.color[i]->height < d->height)) whole = false;
                VkImageAspectFlags full = 0;
                if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (ct_on())
                    LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                        (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                        st.rt.dview.setmask, st.rt.ncolor);
                alias_before_write(d, full, "clear");
            }
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
            }
            break;
        case CMD_DISPATCH:
            if (g_interp_replaying || g_eye == 1) break;  // (stereo: compute runs once, eye 0's results are shared)  // (a replayed frame: the frame's compute results are already there)
            dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]);
            break;
        case CMD_DRAW_ARRAYS: draw(r, false); break;
        case CMD_DRAW_ELEMENTS: draw(r, true); break;
        case CMD_UPDATE_UNIFORM_BUFFER:
            if (g_interp_replaying) break;  // (replay: the draws read their logged uniform copies)
            if (g_eye == 0) gw_save(r->x[0] + r->x[2], r->x[3]);  // (stereo: undone before eye 1, which redoes it)
            memcpy((void *)(uintptr_t)(r->x[0] + r->x[2]), x, r->x[3]);
            guest_copy_flush();  // (cbuf copies shared within the submission are stale now)
            break;
        case CMD_FENCE_SYNC: {
            if (g_interp_replaying) break;  // (replays leave the game's fences, counters and memory alone)
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("LARECOMP_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (g_eye >= 0) {  // (stereo: signalled after eye 1, stereo_execute; eye 0 must not let the game write early)
                if (g_eye == 0 && r->x[1] && st_fence_n < (int)(sizeof st_fence / sizeof *st_fence)) st_fence[st_fence_n++] = r->x[1];
                else if (g_eye == 0 && r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
                break;
            }
            if (r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
            break;
        }
        case CMD_REPORT_COUNTER: {
            if (g_interp_replaying || g_eye == 1) break;
            // The game times its GPU work with these (two per frame) and drops to 30 fps when that looks slow: the
            // host clock now, replaced by the GPU's time at this point once the submission is done (cq_resolve).
            uint64_t *out = (uint64_t *)(uintptr_t)r->x[1];
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (mode == 1 && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(plat_now_ns()); }
            if (!out) break;
            out[0] = 0;
            out[1] = mode == 1 ? frame_ts : mode == 3 ? SDL_GetTicksNS() : ns_to_gpu_ticks(plat_now_ns());  // (3 legacy: ns, the old bug)
            static uint64_t *prev_out;  // (frame pacing: the pair's start)
            // (overlap) the game reads this pair before its GPU work is done: the end counter reports the latest
            // completed pair's GPU span after this pair's start (the frame before, as a frame-late measurement)
            if (mode == 2 && overlap_on() && prev_out && out - prev_out == 2) out[1] = prev_out[1] + atomic_load(&g_last_gpu_frame_ticks);
            if (mode == 0 || mode == 2) out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            {   // (test) LARECOMP_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull;
                if (delay < 0) delay = getenv("LARECOMP_TEST_COUNTER_DELAY_MS") ? atof(getenv("LARECOMP_TEST_COUNTER_DELAY_MS")) : 0;
                if (delay > 0 && vk_frame_counter() != delayed_frame) {
                    delayed_frame = vk_frame_counter();
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0) {  // (type 0: timestamp)
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                bool two = in_pass && pass_view_mask;  // (in a multiview pass a timestamp writes one query per view)
                if (q->pool && q->n + two < CQ_MAX) {
                    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
                    q->out[q->n++] = out;
                    if (two) q->out[q->n++] = out;
                }
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: case CMD_DOWNSAMPLE: case CMD_COPY_BUFFER_TO_TEXTURE: {
            const TexRefRec *t = x;
            const TexRefRec *dst = r->op == CMD_COPY_BUFFER_TO_TEXTURE ? &t[0] : &t[1];
            if (g_debug_frame) {
                NvnTexture *s_ = r->op == CMD_COPY_BUFFER_TO_TEXTURE ? NULL : (NvnTexture *)(uintptr_t)t[0].tex, *d_ = (NvnTexture *)(uintptr_t)dst->tex;
                LOG("[dbgcopy] e%d op %d %p (%ux%u tw %d) -> %p (%ux%u fmt %#x tw %d)\n", g_eye, r->op, (void *)s_, s_ ? s_->width : 0,
                    s_ ? s_->height : 0, s_ ? vk_tex_twinned(s_) : -1, (void *)d_, d_ ? d_->width : 0, d_ ? d_->height : 0,
                    d_ ? d_->format : 0, d_ ? vk_tex_twinned(d_) : -1);
            }
            {
                NvnTexture *d_ = (NvnTexture *)(uintptr_t)dst->tex;
                bool tw = vk_tex_twinned(d_), lay = d_ && vk_b_layered(d_->backend);
                if (g_eye == 1 && (!tw || (g_mv_run && lay))) { st_skipped[1]++; break; }  // (stereo: shared; mv: eye 0 did both layers)
                if (g_interp_replaying && g_eye == 0 && !tw && ib_shared_skip_on()) { ib_shared_skipped[2]++; break; }  // (in-between: the frame made it)
                if (post_reuse(d_, 2)) break;
                NvnTexture *s_ = r->op == CMD_COPY_BUFFER_TO_TEXTURE ? NULL : (NvnTexture *)(uintptr_t)t[0].tex;
                post_copy(s_, d_), post_read(s_, true), post_write(d_, false);
                if (g_eye == 0 && g_mv_run && tw && !lay) mv_need_eye1 = true;  // (a twin without an eye-1 layer: eye 1 copies)
            }
            if (r->op == CMD_COPY_TEXTURE_TO_TEXTURE && g_eye == 0 && st_hud_alpha && g_hud_ok && g_hud_win &&
                (NvnTexture *)(uintptr_t)t[0].tex == g_hud_win && (NvnTexture *)(uintptr_t)dst->tex != g_hud_win &&
                renderer_texture_presented((NvnTexture *)(uintptr_t)dst->tex) && vr_saving(VR_PRESENT_COPY)) {
                // (LARECOMP_VR_PRESENT_COPY=0) the game's copy of its window image into the texture it presents: this frame
                // the scene went to the eye outputs and the HUD to its clone, and the present shows the clone
                // (vk_present_draw), so the window image holds only its clear and nothing reads the copy. A frame without
                // the composite (menus) presents the window and keeps its copy (st_hud_alpha is false there).
                static uint64_t n;
                if (!n++) LOG("[diet] the window image's copy into the presented texture is left out while the HUD clone is presented\n");
                NvnTexture *d_ = (NvnTexture *)(uintptr_t)dst->tex;  // (copy_texture's bookkeeping, as if it had been copied)
                vk_tex(d_, true);
                renderer_mark_gpu_owned(d_);
                renderer_texture_first_write(d_);
                renderer_texture_level_fresh(d_);
                if (pl_any()) pl_note("present copy left out");
                break;
            }
            if (g_eye == 0 && r->op != CMD_COPY_BUFFER_TO_TEXTURE && !vk_tex_twinned((NvnTexture *)(uintptr_t)dst->tex) &&
                vk_tex_twinned((NvnTexture *)(uintptr_t)t[0].tex)) {
                // (a shared target made from a twin: eye 1 would see eye 0's) the destination is twinned from now on, so
                // eye 1 runs this copy into its own image (filled with eye 0's first: vk_stereo_twin_add)
                NvnTexture *s_ = (NvnTexture *)(uintptr_t)t[0].tex, *d_ = (NvnTexture *)(uintptr_t)dst->tex;
                vk_end_pass();  // (multiview: the twin add copies the image into its eye-1 layer now, outside a pass)
                lazy_write(d_, false);
                if (naliases) alias_before_write(d_, 0, "twin add");  // (its image is re-made: an alias of it ends first)
                vk_tex(d_, true);
                bool added = vk_stereo_twin_add(d_);
                static int n;
                if (n++ < 32) LOG("[stereo] copy from a twinned %ux%u into a shared %ux%u fmt %#x (frame %llu): %s\n", s_->width, s_->height,
                                  d_->width, d_->height, d_->format, (unsigned long long)renderer_exec_frame(),
                                  added ? "twinned from now on" : "not twinnable: eye 1 gets eye 0's");
            }
            if (r->op == CMD_COPY_TEXTURE_TO_TEXTURE && lazy_copy(&t[0], &t[1], r->x[6])) break;
            {   // (multiview run: into both layers of a twin)
                NvnTexture *d_ = (NvnTexture *)(uintptr_t)dst->tex;
                int nl = g_mv_run && g_eye == 0 && d_ && vk_b_layered(d_->backend) ? 2 : 1;
                mvs.copies += nl == 2;
                for (int l = 0; l < nl; l++) {
                    if (nl == 2) vk_eye_layer = l;
                    copy_aliased = false;
                    if (r->op == CMD_COPY_TEXTURE_TO_TEXTURE) copy_texture(&t[0], &t[1], r->x[6]);
                    else if (r->op == CMD_DOWNSAMPLE) copy_texture(&t[0], &t[1], 1);
                    else copy_buffer_to_texture(r->x[0], x);
                    if (copy_aliased) break;  // (an alias of the whole image stands for both layers)
                }
                if (nl == 2) vk_eye_layer = 0;
                NvnTexture *s_ = r->op == CMD_COPY_BUFFER_TO_TEXTURE ? NULL : (NvnTexture *)(uintptr_t)t[0].tex;
                if (s_ && s_->backend && d_ && d_->backend && ((TexBackend *)d_->backend)->ui == 2 && s_->width == d_->width &&
                    s_->height == d_->height && !((TexBackend *)s_->backend)->ui)
                    ((TexBackend *)s_->backend)->ui = 1;  // (the window image; after the copy: at its next use it is made anew)
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_BUFFER: if (!g_interp_replaying && g_eye != 1) copy_texture_to_buffer(x, r->x[3]); break;
        case CMD_COPY_BUFFER_TO_BUFFER:
            if (g_interp_replaying) break;
            wait_why = "buffer -> buffer copy";
            renderer_flush();
            if (g_eye == 0) gw_save(r->x[1], r->x[2]);
            memmove((void *)(uintptr_t)r->x[1], (void *)(uintptr_t)r->x[0], r->x[2]);
            break;
        default: break;
        }
        p += r->size;
    }
}

// (frame interpolation's stats line: replays' copies of the frame's vertex / index data, guest_direct)
void renderer_interp_geo_stats(uint64_t *binds, uint64_t *differed, uint64_t *missed) {
    *binds = iv_binds, *differed = 0, *missed = iv_missed;
    iv_binds = iv_missed = 0;
}

// Frame interpolation (runtime/nvn/interp.c; renderer.m renderer_interp_replay): the bound state at the frame's first
// list, and a replay of the frame's lists with the logged (blended) uniforms - the game's own state is restored after
// it. The caller holds interp_replay_lock and has set the render scale the frame was drawn at. The replay draws into
// the game's own targets (the frame's image is composed before, the in-between's after).
static __typeof__(st) st_frame_begin;
void renderer_interp_replay(void) {
    const uint64_t *h;
    uint32_t n = interp_handles(&h);
    __typeof__(st) st_end = st;
    bool log = g_interp_log;
    st = st_frame_begin;
    g_interp_log = true;
    iv_rp = 0;
    interp_replay_begin();
    for (uint32_t i = 0; i < n; i++) exec_list(h[i], 0);
    vk_end_pass();
    renderer_submit();
    interp_replay_end();
    g_interp_log = log;
    st = st_end;
}

// ---- stereo executor (stereo.h): each list once per eye
// The game's memory writes of eye 0 (uniform updates, buffer-to-buffer copies) are logged with their old bytes, undone
// in reverse order before eye 1, and redone by eye 1: both eyes see the memory as the list's start did.
static struct { uint64_t addr, size, off; } *gw_rec;
static int gw_n, gw_cap;
static uint8_t *gw_buf;
static uint64_t gw_used, gw_bcap;
static void gw_save(uint64_t addr, uint64_t size) {
    if (!addr || !size) return;
    if (gw_n == gw_cap) { gw_cap = gw_cap ? gw_cap * 2 : 256; gw_rec = realloc(gw_rec, gw_cap * sizeof *gw_rec); }
    if (gw_used + size > gw_bcap) { while (gw_used + size > gw_bcap) gw_bcap = gw_bcap ? gw_bcap * 2 : 65536; gw_buf = realloc(gw_buf, gw_bcap); }
    memcpy(gw_buf + gw_used, (const void *)(uintptr_t)addr, size);
    gw_rec[gw_n].addr = addr, gw_rec[gw_n].size = size, gw_rec[gw_n].off = gw_used;
    gw_n++, gw_used += size;
}
static void gw_restore(void) {
    for (int i = gw_n - 1; i >= 0; i--) memcpy((void *)(uintptr_t)gw_rec[i].addr, gw_buf + gw_rec[i].off, gw_rec[i].size);
    if (gw_n) guest_copy_flush();  // (cbuf copies made from the later bytes are stale)
    gw_n = 0, gw_used = 0;
}

// Per-eye GPU time: a timestamp before and after each eye's run of a list (ALL_COMMANDS: after the work before it),
// summed per game frame and resolved once the submissions are done (at the present).
#define STQ 4096
static VkQueryPool st_qp;
typedef struct { uint64_t frame, seq; uint32_t q; uint8_t eye; } StTs;
static StTs st_ts[STQ / 2];
static uint32_t st_ts_head, st_ts_tail;  // ring of pairs (st_ts[i] uses queries 2i, 2i+1 % STQ)
static uint32_t st_ts_begin(void) {
    if (!st_qp) {
        if (!g_vk.props.limits.timestampComputeAndGraphics) return ~0u;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = STQ};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &st_qp) != VK_SUCCESS) { st_qp = VK_NULL_HANDLE; return ~0u; }
    }
    if (st_ts_head - st_ts_tail >= STQ / 2) return ~0u;  // (ring full: not timed)
    uint32_t q = (st_ts_head % (STQ / 2)) * 2;
    VkCommandBuffer cb = vk_cmd();
    rec_CmdResetQueryPool(cb, st_qp, q, 2);
    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, st_qp, q);
    return q;
}
static void st_ts_end(uint32_t q, int eye) {
    if (q == ~0u) return;
    rec_CmdWriteTimestamp2(vk_cmd(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, st_qp, q + 1);
    StTs *t = &st_ts[st_ts_head % (STQ / 2)];
    t->frame = renderer_exec_frame(), t->seq = vk_pending_seq(), t->q = q, t->eye = (uint8_t)eye;
    st_ts_head++;
}
static void st_ts_resolve(void) {  // (the present) finished frames' sums
    static uint64_t cur_frame = ~0ull;
    static double ms[2];
    static int lists;
    uint64_t done = vk_completed_seq();
    double per = g_vk.props.limits.timestampPeriod;
    while (st_ts_tail != st_ts_head) {
        StTs *t = &st_ts[st_ts_tail % (STQ / 2)];
        if (t->seq > done) break;
        if (t->frame != cur_frame) {
            if (cur_frame != ~0ull) stereo_note_gpu(cur_frame, ms[0], ms[1], lists);
            cur_frame = t->frame, ms[0] = ms[1] = 0, lists = 0;
        }
        uint64_t v[2];
        if (vkGetQueryPoolResults(g_vk.dev, st_qp, t->q, 2, sizeof v, v, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && v[1] >= v[0])
            ms[t->eye] += (double)(v[1] - v[0]) * per / 1e6;
        if (t->eye == 0) lists++;
        st_ts_tail++;
    }
}

// render-thread time of each eye's run of the lists, per game frame, every 2 s (what sharing eye 1's work could save)
static void stereo_note_cpu(uint64_t ns0, uint64_t ns1) {
    static uint64_t frame = ~0ull, s0, s1, t_last;
    static unsigned nf;
    uint64_t f = renderer_exec_frame(), now = plat_now_ns();
    if (f != frame) frame = f, nf++;
    s0 += ns0, s1 += ns1;
    if (!t_last) t_last = now;
    if (now - t_last >= 2000000000ull && nf) {
        LOG("[stereo] render CPU per game frame: eye 0 %.2f ms, eye 1 %.2f ms over %u frames\n", s0 / 1e6 / nf, s1 / 1e6 / nf, nf);
        s0 = s1 = 0, nf = 0, t_last = now;
    }
}

// (multiview storage) the twins' layer that views and copies take from now on
static void mv_layer(int l) {
    extern uint32_t vk_view_gen;
    vk_eye_layer = l;
    vk_view_gen++;  // (the texture memo and cached sets hold the other layer's views)
    snap_reason = "eye layer"; snapshots_invalidate(NULL);
}
// ---- (stereo) camera check (st_cc_*): see st_cc_mask
static uint64_t cc_ubo_hash(void) {  // (LARECOMP_STEREO_CAMCHECK=2) the bytes of the draw's bound uniform ranges (<= 4 KB)
    uint64_t h = 1469598103934665603ull;
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < 18; i++) {
            Range r = st.ubuf[sg][i];
            if (r.addr && r.size && r.size <= 4096) h = hmix(h ^ ((uint64_t)(sg * 18 + i) << 56), (const void *)(uintptr_t)r.addr, r.size);
        }
    return h;
}
static struct { uint64_t draws, bad[2], frames, bad_frames[2], lists, unmatched, unlatched, t0, frame, cur_bad[2]; } cc;
static void stereo_cc_draw(const void *rec, uint32_t stale0) {
    if (!(st_cc_mask >> 62 & 1)) return;  // (not drawn: skipped before its uniforms)
    bool tw = false;
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i] && vk_tex_twinned(st.rt.color[i])) tw = true;
    if (st.rt.depth && vk_tex_twinned(st.rt.depth)) tw = true;
    if (!tw) return;  // (shared targets: eye 0 only)
    uint64_t m = st_cc_mask | (g_cam_stale != stale0 ? 1ull << 63 : 0);
    if (st_cc_mask & ((1ull << 36) - 1)) {
        uint64_t f = renderer_exec_frame();
        if (st_cam_frame[g_eye] != f) st_cam_frame[g_eye] = f, st_cam_draws[g_eye] = 0;
        st_cam_draws[g_eye]++;
    }
    uint32_t k = st_cc_n[g_eye]++;
    if (g_eye == 0) {
        if (!cam_override_latched(renderer_exec_frame())) cc.unlatched++;  // (both eyes: the previous frame's camera)
        if (k >= ST_CC_MAX) return;
        st_cc_rec[k] = m, st_cc_rp[k] = rec;
        if (st_cc_on == 2) st_cc_hash[k] = cc_ubo_hash();
        return;
    }
    // eye 1: the same draw record next in eye 0's (a draw eye 0 ran into a target that was twinned only from eye 1 on is
    // not there: not compared)
    uint32_t n0 = st_cc_n[0] < ST_CC_MAX ? st_cc_n[0] : ST_CC_MAX, j = st_cc_cur;
    while (j < n0 && j < st_cc_cur + 64 && st_cc_rp[j] != rec) j++;
    if (j >= n0 || st_cc_rp[j] != rec) { cc.unmatched++; return; }
    st_cc_cur = j + 1;
    k = j;
    uint64_t m0 = st_cc_rec[k];
    cc.draws++;
    uint64_t sub = (1ull << 36) - 1;
    bool bad0 = (m0 >> 63 & 1) || (m & ~m0 & sub), bad1 = (m >> 63 & 1) || (m0 & ~m & sub);
    if (bad0) cc.cur_bad[0]++, cc.bad[0]++;
    if (bad1) cc.cur_bad[1]++, cc.bad[1]++;
    static unsigned nlog;
    if ((bad0 || bad1) && st_cc_on == 2 && nlog < 40) {
        nlog++;
        uint64_t h1 = cc_ubo_hash();
        LOG("[stereo] camcheck f%llu draw %u: eye 0 slots %#llx%s, eye 1 slots %#llx%s; uniform bytes %s between the eyes\n",
            (unsigned long long)renderer_exec_frame(), k, (unsigned long long)(m0 & sub), m0 >> 63 ? " (stale camera)" : "",
            (unsigned long long)(m & sub), m >> 63 ? " (stale camera)" : "", h1 == st_cc_hash[k] ? "the same" : "CHANGED");
        uint64_t d = (m ^ m0) & sub;
        for (int b = 0; b < 36; b++)
            if (d >> b & 1) {
                Range r = st.ubuf[b / 18][b % 18];
                LOG("[stereo] camcheck   stage %d slot %d: %#llx size %llu, substituted in eye %d only\n", b / 18, b % 18,
                    (unsigned long long)r.addr, (unsigned long long)r.size, (m0 >> b & 1) ? 0 : 1);
            }
    }
}
static void stereo_cc_list(void) {  // (after eye 1 of a list)
    st_cc_n[0] = st_cc_n[1] = st_cc_cur = 0;
    cc.lists++;
    uint64_t f = renderer_exec_frame(), now = plat_now_ns();
    if (f != cc.frame) {
        cc.frame = f, cc.frames++;
        for (int e = 0; e < 2; e++) if (cc.cur_bad[e]) cc.bad_frames[e]++, cc.cur_bad[e] = 0;
    }
    if (!cc.t0) cc.t0 = now;
    if (now - cc.t0 >= 10000000000ull) {
        for (int e = 0; e < 2; e++)
            if (cc.bad[e]) LOG("[stereo] eye %d drew %llu draws with the game's own camera in %llu of %llu frames (10 s)\n", e,
                               (unsigned long long)cc.bad[e], (unsigned long long)cc.bad_frames[e], (unsigned long long)cc.frames);
        LOG("[stereo] camera check (10 s): %llu frames, %llu draws compared (%llu of eye 1's not in eye 0's); game's own camera: "
            "eye 0 %llu draws, eye 1 %llu; %llu draws before the frame's camera was latched\n", (unsigned long long)cc.frames,
            (unsigned long long)cc.draws, (unsigned long long)cc.unmatched, (unsigned long long)cc.bad[0], (unsigned long long)cc.bad[1],
            (unsigned long long)cc.unlatched);
        uint64_t keep = cc.frame;
        memset(&cc, 0, sizeof cc);
        cc.t0 = now, cc.frame = keep;
    }
}

// (stereo) The frame's main camera, latched before eye 0 runs the list: the latch used to happen at the frame's first
// draw with the camera bound, inside eye 0. Eye 0's draws before it (the level's geometry reads the view-projection
// from the pass's own 1 KB scene blocks, not from the camera) were patched against the previous frame's latch, which
// their blocks no longer matched once the camera moved: eye 0 drew them with the game's own camera (one eye flat while
// moving), eye 1 (after the latch) with its eye camera. The list's records are walked for the vertex slot-5 binding up
// to its first draw with a camera there (as the draws' latch, which stays for flat mode). LARECOMP_STEREO_PRELATCH=0: off.
static bool prelatch_walk(uint64_t p, Range *s5, uint64_t frame, int depth) {
    for (int guard = 0; guard < 10000000; guard++) {
        const CmdRec *r = (const CmdRec *)(uintptr_t)p;
        switch (r->op) {
        case CMD_END: return false;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = (const uint64_t *)r->extra;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) if (prelatch_walk(h[i], s5, frame, depth + 1)) return true;
            break;
        }
        case CMD_BIND_UNIFORM_BUFFERS:
            if (r->x[0] == 0 && r->x[1] <= 5 && r->x[1] + r->x[2] > 5) memcpy(s5, (const uint8_t *)r->extra + (5 - r->x[1]) * 16, 16);
            break;
        case CMD_DRAW_ARRAYS: case CMD_DRAW_ELEMENTS: case CMD_DRAW_ARRAYS_INDIRECT: case CMD_DRAW_ELEMENTS_INDIRECT:
            if (s5->addr && s5->size == 320) {
                cc_latch((const float *)(uintptr_t)s5->addr, s5->addr, s5->size, frame);
                if (cam_override_latched(frame)) return true;
            }
            break;
        default: break;
        }
        p += r->size;
    }
    return false;
}
static void stereo_prelatch(uint64_t handle) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_STEREO_PRELATCH") || atoi(getenv("LARECOMP_STEREO_PRELATCH")) != 0;
    uint64_t f = renderer_exec_frame();
    if (!on || !cam_override_active() || cam_override_latched(f)) return;
    Range s5 = st.ubuf[0][5];
    prelatch_walk(handle, &s5, f, 0);
}

static void stereo_execute(uint64_t handle) {
    static bool cams;
    if (!cams) { cams = true; stereo_cameras_init(); }
    __typeof__(st) start = st;
    vk_end_pass();
    gw_n = 0, gw_used = 0;
    if (st_cc_on < 0) st_cc_on = getenv("LARECOMP_STEREO_CAMCHECK") ? atoi(getenv("LARECOMP_STEREO_CAMCHECK")) : 1;
    st_cc_n[0] = st_cc_n[1] = st_cc_cur = 0;
    stereo_prelatch(handle);  // (the frame's camera before eye 0's first draw: both eyes patch against the same latch)
    idx_memo_gen++;
    g_eye = 0;
    cam_override_set_eye(0);
    if (vk_mv_on()) vk_mv_latch();  // (multiview storage: the candidates' eye-1 layers from now on)
    g_mv_run = mv_passes_on();  // (multiview: one run draws both eyes; eye 1 runs only for the passes that can't)
    mv_need_eye1 = false;
    uint64_t t0 = plat_now_ns();
    // (a replay, inbetween.c: not the game frame's eye times; eye 1 replays the draws eye 0 did)
    uint32_t q = g_interp_replaying ? ~0u : st_ts_begin(), rpm[3], ivm = iv_rp;
    if (g_interp_replaying) interp_replay_mark(rpm);
    exec_list(handle, 0);
    if (pf.n && !pf.drawn) post_make("the list ended");
    pclr_flush_all();  // (LARECOMP_VR_CLEAR_DEFER: nothing waits past a list run)
    vk_end_pass();
    st_ts_end(q, 0);
    if (g_mv_run) {
        if (mv_need_eye1) mvs.lists2++; else mvs.lists1++;
        static uint64_t t_log;
        uint64_t now = plat_now_ns();
        if (now - t_log > 5000000000ull) {
            t_log = now;
            LOG("[mv] 5 s: lists %llu one run, %llu with eye 1's; passes %llu multiview, %llu twinned+shared (eye 1 drew %llu); "
                "%llu copies into both layers; draws: %llu multiview programs, %llu base, %llu skipped (building); "
                "not per eye: %llu textures, %llu blocks; camera check: %llu per-eye camera bindings, %llu with eye 0's in both views\n",
                (unsigned long long)mvs.lists1, (unsigned long long)mvs.lists2, (unsigned long long)mvs.passes,
                (unsigned long long)mvs.other, (unsigned long long)mvs.eye1_passes, (unsigned long long)mvs.copies,
                (unsigned long long)mvs.mvprog, (unsigned long long)mvs.baseprog, (unsigned long long)mvs.building,
                (unsigned long long)mvs.bad_tex, (unsigned long long)mvs.bad_cb, (unsigned long long)mvs.cam_draws,
                (unsigned long long)mvs.cam_shared);
            uint64_t bt = mvs.bad_tex, bc = mvs.bad_cb;
            memset(&mvs, 0, sizeof mvs);
            mvs.bad_tex = bt, mvs.bad_cb = bc;  // (their logs stay limited)
        }
        if (!mv_need_eye1) {  // (both eyes drawn: eye 0's memory writes stand, the fences are done after this submission)
            if (!g_interp_replaying) stereo_note_cpu(plat_now_ns() - t0, 0);
            goto done;
        }
    }
    gw_restore();
    uint64_t t1 = plat_now_ns();
    st = start;
    st.rt_dirty = true;
    // (frame interpolation, interp.c: a list's draws are logged once, by eye 0's run or the multiview run)
    bool ip_log = g_interp_log;
    if (!g_interp_replaying) g_interp_log = false;
    g_eye = 1;
    cam_override_set_eye(1);
    if (vk_mv_on()) vk_mv_latch(), mv_layer(1);  // (multiview storage: eye 1's layer of the twins)
    else vk_stereo_swap(true);
    if (g_interp_replaying) interp_replay_rewind(rpm), iv_rp = ivm;
    q = g_interp_replaying ? ~0u : st_ts_begin();
    exec_list(handle, 0);
    pclr_flush_all();
    vk_end_pass();
    st_ts_end(q, 1);
    if (vk_mv_on()) mv_layer(0);
    else vk_stereo_swap(false);
    g_interp_log = ip_log;
    if (st_cc_on && cam_override_active()) stereo_cc_list();
    if (!g_interp_replaying) stereo_note_cpu(t1 - t0, plat_now_ns() - t1);
done:
    g_mv_run = false;
    g_eye = -1;
    cam_override_set_eye(0);
    st.rt_dirty = true;
    gw_n = 0, gw_used = 0;
    if (st_fence_n) {  // (the list's fences: done once both eyes' work is, the submission after this)
        extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
        uint64_t seq = renderer_fence_seq();
        for (int i = 0; i < st_fence_n; i++) nvn_sync_set_seq(st_fence[i], seq);
        st_fence_n = 0;
    }
}

// ---- the VR eyes' anti-aliasing and upscale (docs/af/STEREO.md "Anti-aliasing of the eyes"; off by default)
// The game has no anti-aliasing of its own and the flat present's SMAA runs on the window image, which in VR holds the
// HUD only. These run on each eye's output before it is drawn into the XR eye image (by the present or the edge pass),
// with the post passes above (RGBA8 images, gamma-encoded like the eye output; one eye after the other in the same
// command buffer, each image read by its own eye's draw before the next eye writes it):
//   LARECOMP_VR_AA=fxaa   one pass (vr_fxaa.frag);  =smaa  SMAA 1x, three passes (edges, weights, blending)
//   LARECOMP_VR_UPSCALE=fsr  below full eye size (dynamic resolution) FSR 1 (EASU, then RCAS) to the XR image's size
//                            in place of the present's bilinear stretch
// The VR tab's Anti-aliasing and Upscaler rows set them while the game runs (vk_vr_eye_post_set).
static int vr_aa = -1, vr_up = -1;  // (VRS_AA_* / VRS_UP_*: 0 off, 1 fxaa, 2 smaa; 0 off, 1 fsr)
static void vr_post_cfg(void) {
    if (vr_aa >= 0) return;
    const char *e = getenv("LARECOMP_VR_AA");
    vr_aa = e && !strcmp(e, "fxaa") ? 1 : e && !strcmp(e, "smaa") ? 2 : 0;
    e = getenv("LARECOMP_VR_UPSCALE");
    vr_up = e && !strcmp(e, "fsr") ? 1 : 0;
    if (vr_aa || vr_up) LOG("[vrpost] eyes: anti-aliasing %s, upscale %s\n", vr_aa == 1 ? "fxaa" : vr_aa == 2 ? "smaa" : "off", vr_up ? "fsr1" : "off");
}
void vk_vr_eye_post_set(int aa, int up) {
    vr_post_cfg();
    if (aa >= 0 && aa <= 2 && aa != vr_aa) LOG("[vrpost] anti-aliasing %s (VR settings)\n", aa == 1 ? "fxaa" : aa == 2 ? "smaa" : "off"), vr_aa = aa;
    if (up >= 0 && up <= 1 && up != vr_up) LOG("[vrpost] upscale %s (VR settings)\n", up ? "fsr1" : "off"), vr_up = up;
}
// Eye output b (its layer ly, filled fx x fy) for an XR image of ow x oh: the view to draw from instead of the output's
// own and its filled part, or false (nothing to do: the output as it is).
static bool vr_eye_post(VkCommandBuffer cb, TexBackend *b, uint32_t ly, uint32_t ow, uint32_t oh, float fx, float fy,
                        VkImageView *view, float *ofx, float *ofy) {
    vr_post_cfg();
    uint32_t cw = (uint32_t)lroundf(b->width * fx), ch = (uint32_t)lroundf(b->height * fy);
    bool fsr = vr_up == 1 && (ow > cw + 1 || oh > ch + 1);
    if (!vr_aa && !fsr) return false;
    VkImageView v = raw_view_layer(b, ly);
    float w = (float)b->width, h = (float)b->height;
    if (vr_aa == 2) {  // SMAA 1x, as post_process (no stencil): the filled part and 64 px past it
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height), *weights = post_image(1, b->width, b->height);
        TexBackend *out = post_image(2, b->width, b->height);
        post_area_w = cw + 64, post_area_h = ch + 64;
        VkImageView in[3] = {v};
        post_pass(cb, "smaa_edgec.frag", in, 1, edges, m, true);  // (colour edges: smaa_edgec.frag)
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass(cb, "smaa_weight.frag", wi, 3, weights, m, true);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        post_area_w = post_area_h = 0;
        v = post_view(out);
    } else if (vr_aa == 1) {
        TexBackend *out = post_image(2, b->width, b->height);
        float m[8] = {1.0f / w, 1.0f / h, w, h, (cw - 0.5f) / w, (ch - 0.5f) / h};
        post_area_w = cw + 1, post_area_h = ch + 1;
        VkImageView in[3] = {v};
        post_pass(cb, "vr_fxaa.frag", in, 1, out, m, false);
        post_area_w = post_area_h = 0;
        v = post_view(out);
    }
    *ofx = fx, *ofy = fy;
    if (fsr) {  // the filled part to the whole XR image: EASU, then RCAS (AMD's default sharpness)
        float iw = (float)cw, ih = (float)ch;
        TexBackend *e = post_image(3, ow, oh), *r = post_image(4, ow, oh);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        float pr[8] = {exp2f(-0.2f), 0, 0, 0, (float)ow, (float)oh};
        VkImageView ri_[3] = {post_view(e)};
        post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
        v = post_view(r);
        *ofx = *ofy = 1;
    }
    vk_full_barrier(cb);
    *view = v;
    {
        static int said_aa = -1, said_up = -1;
        if (said_aa != vr_aa || said_up != (int)fsr)
            LOG("[vrpost] eye %ux%u (filled %ux%u)%s%s -> %ux%u\n", b->width, b->height, cw, ch, vr_aa == 2 ? " smaa" : vr_aa == 1 ? " fxaa" : "",
                fsr ? " fsr1" : "", ow, oh), said_aa = vr_aa, said_up = fsr;
    }
    return true;
}

// (device.c vk_frame_end, VR mode, between xr_set_begin and xr_set_submit, outside any rendering) each eye's output
// into its eye swapchain image (the present shader: any size, the bytes as they are, the flat present's orientation).
// The eyes this frame drew no composite into keep the last one. Returns the eyes drawn (bit mask).
// own: the set's (its views, its re-shown refreshes); not: an in-between's (stereo_inbetween), into images of their own
static int stereo_eyes(VkCommandBuffer cb, bool (*eye_target)(int, VkImage *, VkImageView *, VkFormat *, VkExtent2D *), bool own,
                       uint32_t filled[2][2]) {
    if (!g_eye_out_ok || !g_eye_out.backend) return 0;
    int drawn = 0, fresh = 0;
    for (int eye = 0; eye < 2; eye++) {
        TexBackend *b = g_eye_out.backend;
        bool lay = vk_b_layered(b);  // (multiview storage: eye 1 is layer 1)
        if (eye == 1 && !lay) b = b->twin;
        if (!b || !b->image || !g_eye_out_frame[eye]) continue;
        uint32_t ly = lay ? (uint32_t)eye : 0;
        if (g_eye_posted[eye] != g_eye_out_n[eye]) {  // (a new output: the eye post hook, once)
            g_eye_posted[eye] = g_eye_out_n[eye];
            TexBackend *zb = g_eye_depth[eye];
            StereoEyePost ep = {.eye = eye, .cb = cb, .color = b, .depth = zb, .width = b->width, .height = b->height,
                                .layer = ly, .depth_layer = vk_b_layered(zb) ? (uint32_t)eye : 0,
                                .ax = b->scalable && b->ax > 0 ? b->sx / b->ax : 1, .ay = b->scalable && b->ay > 0 ? b->sy / b->ay : 1,
                                .dax = zb && zb->scalable && zb->ax > 0 ? zb->sx / zb->ax : 1,
                                .day = zb && zb->scalable && zb->ay > 0 ? zb->sy / zb->ay : 1,
                                .capture = g_eye_capture[eye], .added = g_eye_added[eye],
                                .zn = g_eye_zr[eye][0], .zf = g_eye_zr[eye][1]};
            TexBackend *fb = g_eye_full_depth[eye];
            if (fb && fb->image) {
                ep.depth_full = fb, ep.depth_full_layer = vk_b_layered(fb) ? (uint32_t)eye : 0;
                ep.fax = fb->scalable && fb->ax > 0 ? fb->sx / fb->ax : 1, ep.fay = fb->scalable && fb->ay > 0 ? fb->sy / fb->ay : 1;
                ep.fzn = g_eye_full_zr[eye][0], ep.fzf = g_eye_full_zr[eye][1];
            }
            ep.have_matrices = stereo_eye_matrices(eye, ep.V, ep.P);
            if (!ep.have_matrices) for (int i = 0; i < 16; i++) ep.V[i] = ep.P[i] = i % 5 == 0;
            extern void scene_eye_post(const StereoEyePost *e);  // (scene.c: the Surroundings row's Backdrop, into the output)
            extern void reproj_eye_post(const StereoEyePost *e);  // (reproj.c: the depth the re-shown refreshes are drawn with)
            scene_eye_post(&ep);
            stereo_eye_post(&ep);
            reproj_eye_post(&ep);
            extern void late_eye_post(const StereoEyePost *e);  // (late.c: the depth every refresh's picture is moved with)
            late_eye_post(&ep);
            fresh |= 1 << eye;
        }
        VkImage img;
        VkImageView view;
        VkFormat fmt;
        VkExtent2D ext;
        if (!eye_target(eye, &img, &view, &fmt, &ext)) continue;
        vk_full_barrier(cb);
        float fx = b->scalable && b->ax > 0 ? b->sx / b->ax : 1, fy = b->scalable && b->ay > 0 ? b->sy / b->ay : 1;
        VkImageView src = raw_view_layer(b, ly);
        float sfx = fx, sfy = fy;
        gp_mark(cb, "eye %d post (anti-aliasing, upscale)", eye);
        bool post = vr_eye_post(cb, b, ly, ext.width, ext.height, fx, fy, &src, &sfx, &sfy);
        gp_mark(cb, "eye %d into the XR image (edge pass or present)", eye);
        bool up = post && (sfx != fx || sfy != fy);  // (upscaled into the XR image's size: the whole of it)
        filled[eye][0] = up ? ext.width : (uint32_t)lroundf(b->width * fx), filled[eye][1] = up ? ext.height : (uint32_t)lroundf(b->height * fy);
        edge_color_override(eye, post ? src : VK_NULL_HANDLE, sfx, sfy, vr_aa > 0);
        if (edge_eye(cb, eye, view, fmt, ext.width, ext.height)) { drawn |= 1 << eye; continue; }  // (the edge pass instead of the present draw)
        VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view,
                                        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, ext}, .layerCount = 1,
                              .colorAttachmentCount = 1, .pColorAttachments = &ca};
        rec_CmdBeginRendering(cb, &ri);
        VkRect2D sc = {{0, 0}, ext};
        rec_CmdSetScissor(cb, 0, 1, &sc);
        VkPipeline p = present_pipeline_ex(fmt, false);
        VkDescriptorSet ds = vk_alloc_set(present_set_layout);
        VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
        rec_UpdateDescriptorSets(1, &w);
        rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
        VkViewport vp = {0, 0, (float)ext.width, (float)ext.height, 0, 1};
        rec_CmdSetViewport(cb, 0, 1, &vp);
        float pc[12] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, 0, 0, sfx, sfy};
        screen_filter_params(pc + 8);
        pc[10] = stereo_eye_gain();
        rec_CmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pc);
        fullscreen_vertex_bind(cb);
        rec_CmdDraw(cb, 3, 1, 0, 0);
        rec_CmdEndRendering(cb);
        drawn |= 1 << eye;
    }
    gp_mark(cb, "(eyes done)");
    if (drawn == 3 && own) {
        stereo_set_views();  // (the layer: the poses these outputs were rendered with)
        extern bool inbetween_takes_set(void);  // (LARECOMP_XR_INBETWEEN: the set's later refreshes are in-betweens)
        extern void reproj_eyes(bool new_outputs, const uint32_t filled[2][2]);  // (LARECOMP_XR_REPROJ: the set's re-shown refreshes)
        if (!inbetween_takes_set()) reproj_eyes(fresh == 3, filled);
        extern void late_eyes(VkCommandBuffer cb, bool fresh);  // (LARECOMP_XR_LATE: the set's depth)
        late_eyes(cb, fresh == 3);
    }
    return drawn;
}
int vk_stereo_eyes(VkCommandBuffer cb, bool (*eye_target)(int, VkImage *, VkImageView *, VkFormat *, VkExtent2D *)) {
    st_ts_resolve();
    uint32_t filled[2][2] = {{0}};  // (each eye's rendered size as its XR image shows it: reproj.c)
    return stereo_eyes(cb, eye_target, true, filled);
}

// In-between frames (inbetween.c, LARECOMP_XR_INBETWEEN): the frame presented last (interp.c interp_replay_last, its
// logged uniforms) run again through the stereo executor with the views the caller set (stereo.c stereo_replay_views),
// its eye outputs drawn into eye_target's images (with the eye post: the Backdrop, the Table Edge pass, anti-aliasing),
// all in one submission (*seq), counted as a replay's (the game's GPU and render times leave it out). The caller holds
// interp_replay_lock and has set the render scale the frame was drawn at. As renderer_interp_replay, the game's own
// state is restored after it; the replay draws into the game's own targets, whose next frame draws them anew.
// filled: each eye's rendered size in its image. Returns the eyes drawn (bit mask).
int stereo_inbetween(bool (*eye_target)(int, VkImage *, VkImageView *, VkFormat *, VkExtent2D *), uint64_t *seq, uint32_t filled[2][2]) {
    const uint64_t *h;
    uint32_t n = interp_handles(&h);
    __typeof__(st) st_end = st;
    bool log = g_interp_log;
    st = st_frame_begin;
    g_interp_log = true;  // (the draws' keys: the replay's cursor)
    iv_rp = 0;
    interp_replay_begin();
    for (uint32_t i = 0; i < n; i++) stereo_execute(h[i]);
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    int drawn = stereo_eyes(cb, eye_target, false, filled);
    *seq = vk_pending_seq();
    renderer_submit();
    interp_replay_end();
    g_interp_log = log;
    st = st_end;
    st.rt_dirty = true;
    return drawn;
}

// The eye post hook's default (stereo.h): nothing. edge.c defines the real one.
__attribute__((weak)) void stereo_eye_post(const StereoEyePost *e) { (void)e; }

// (device.c, LARECOMP_STEREO_DUMP_AT=<frame>,...: the eye outputs as PNGs, <dir>/stereo_<frame>_eye<n>.png)
// LARECOMP_STEREO_DUMP_XR=1: also the eye images as the runtime gets them (Table Edge applied): <dir>/xr.req asks the mock
// runtime (tools/xrmock, MOCK_XR_SHOT_REQ=<dir>/xr.req) for <dir>/stereo_<frame>_xr_eye<n>.png a few refreshes later
void vk_stereo_dump(const char *dir, uint64_t frame) {
    if (!g_eye_out_ok || !g_eye_out.backend) return;
    char p[512];
    if (getenv("LARECOMP_STEREO_DUMP_XR") && atoi(getenv("LARECOMP_STEREO_DUMP_XR")) > 0) {
        snprintf(p, sizeof p, "%s/xr.req", dir);
        FILE *f = fopen(p, "w");
        if (f) fprintf(f, "%s/stereo_%05llu_xr\n", dir, (unsigned long long)frame), fclose(f);
    }
    for (int e = 0; e < 2; e++) {
        TexBackend *b = g_eye_out.backend;
        bool lay = vk_b_layered(b);
        if (e && !lay) b = b->twin;
        if (!b) continue;
        snprintf(p, sizeof p, "%s/stereo_%05llu_eye%d.png", dir, (unsigned long long)frame, e);
        save_layer = lay ? (uint32_t)e : 0;
        renderer_save_texture_tex(b, p);
        save_layer = 0;
    }
    if (g_hud_ok && g_hud.backend) {
        snprintf(p, sizeof p, "%s/stereo_%05llu_hud.png", dir, (unsigned long long)frame);
        renderer_save_texture_tex(g_hud.backend, p);
    }
}

void backend_execute(uint64_t handle) {
    PROF_T0();
    if (interp_list_submitted(handle)) st_frame_begin = st;  // (frame interpolation: the frame's first list)
    if (stereo_active()) stereo_execute(handle);
    else exec_list(handle, 0);
    PROF_ADD(prof_exec);
    if (prof) cum_exec += SDL_GetTicksNS() - prof_t0_;
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("LARECOMP_SYNC_SUBMIT") ? 1 : 0;
    if (sync_submit) renderer_flush();
    else renderer_submit();
}
