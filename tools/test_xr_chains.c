// The VR mode's swapchains against a runtime that gives few of them (runtime/xr/xr_vk.c, xr_loop.c, xr_pointer.c as they are,
// over an OpenXR runtime and a Vulkan device made up here, on a clock of its own). The XR thread runs one refresh at a time;
// between two, this thread is the game's: it draws and submits each frame and its in-betweens as device.c and inbetween.c do.
// Every picture is remembered by swapchain, image and layer with the eye and the display time it was drawn for, so each
// xrEndFrame says what the headset would show: the right eye, the pose it was drawn with, a picture of that refresh's own.
// At 90 and 120 Hz with the game at 60 and 30, both eyes in one swapchain and one an eye, a runtime that refuses array
// swapchains, a change of the game's rate at 90 Hz, a hold at 30 that comes and goes, and limits below 16.
// Build + run: tools/test_xr_chains.sh. The same with the game and a real device: MOCK_XR_MAX_SWAPCHAINS (tools/xrmock).
#include <math.h>
#include <semaphore.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "rt.h"
#include "xr/xr_input.h"
#include "xr/xr_internal.h"
#include "xr/xr_pointer.h"

void xr_set_game_fps(int fps);  // (xr_loop.c, for the VR tab)

#define CHAINS 256
#define VIEWS 4096
#define IMAGES 3
static int hz = 90, limit = 16, no_arrays;     // the runtime's
static uint64_t now = 1000000000ull;
static int errors, refusals, live, peak, made;

static void bad(const char *what) {
    if (errors++ < 5) fprintf(stderr, "ERROR %s\n", what);
}

// ---- the runtime's swapchains
typedef struct { int eye; XrTime t; } Pic;  // (eye + 1; 0: nothing drawn)
static struct { bool there; uint32_t w, h, layers; int next, acquired, waited, last; Pic pic[IMAGES][2]; } sc[CHAINS];
static struct { int chain, img; uint32_t base, n; bool there; } view[VIEWS];
static int nviews;
static int chain_of(XrSwapchain h) {
    int c = (int)(uintptr_t)h - 1;
    if (c < 0 || c >= made || !sc[c].there) return bad("a swapchain that is not there"), -1;
    return c;
}
static XRAPI_ATTR XrResult XRAPI_CALL t_CreateSwapchain(XrSession s, const XrSwapchainCreateInfo *ci, XrSwapchain *out) {
    (void)s;
    if (ci->arraySize > 1 && no_arrays) return refusals++, XR_ERROR_FEATURE_UNSUPPORTED;
    if (limit && live >= limit) return refusals++, XR_ERROR_LIMIT_REACHED;
    if (made == CHAINS) return bad("too many made"), XR_ERROR_RUNTIME_FAILURE;
    memset(&sc[made], 0, sizeof sc[made]);
    sc[made].there = true, sc[made].w = ci->width, sc[made].h = ci->height, sc[made].layers = ci->arraySize, sc[made].last = -1;
    if (++live > peak) peak = live;
    *out = (XrSwapchain)(uintptr_t)++made;
    return XR_SUCCESS;
}
static XRAPI_ATTR XrResult XRAPI_CALL t_DestroySwapchain(XrSwapchain h) {
    int c = chain_of(h);
    if (c < 0) return XR_ERROR_HANDLE_INVALID;
    for (int i = 0; i < nviews; i++) if (view[i].there && view[i].chain == c) bad("destroyed with a view left");
    sc[c].there = false, live--;
    return XR_SUCCESS;
}
static XRAPI_ATTR XrResult XRAPI_CALL t_EnumerateSwapchainImages(XrSwapchain h, uint32_t cap, uint32_t *n, XrSwapchainImageBaseHeader *im) {
    int c = chain_of(h);
    *n = IMAGES;
    for (uint32_t i = 0; i < IMAGES && cap; i++) ((XrSwapchainImageVulkan2KHR *)im)[i].image = (VkImage)(uintptr_t)(0x10000 + c * IMAGES + (int)i);
    return XR_SUCCESS;
}
static XRAPI_ATTR XrResult XRAPI_CALL t_AcquireSwapchainImage(XrSwapchain h, const XrSwapchainImageAcquireInfo *ai, uint32_t *i) {
    (void)ai;
    int c = chain_of(h);
    if (c < 0 || sc[c].acquired) return bad("acquired twice"), XR_ERROR_CALL_ORDER_INVALID;
    *i = (uint32_t)sc[c].next, sc[c].acquired = 1;
    sc[c].pic[*i][0] = sc[c].pic[*i][1] = (Pic){0};
    return XR_SUCCESS;
}
static XRAPI_ATTR XrResult XRAPI_CALL t_WaitSwapchainImage(XrSwapchain h, const XrSwapchainImageWaitInfo *wi) {
    (void)wi;
    int c = chain_of(h);
    if (c < 0 || !sc[c].acquired || sc[c].waited) return bad("waited out of turn"), XR_ERROR_CALL_ORDER_INVALID;
    sc[c].waited = 1;
    return XR_SUCCESS;
}
static XRAPI_ATTR XrResult XRAPI_CALL t_ReleaseSwapchainImage(XrSwapchain h, const XrSwapchainImageReleaseInfo *ri) {
    (void)ri;
    int c = chain_of(h);
    if (c < 0 || !sc[c].waited) return bad("released out of turn"), XR_ERROR_CALL_ORDER_INVALID;
    sc[c].last = sc[c].next, sc[c].next = (sc[c].next + 1) % IMAGES, sc[c].acquired = sc[c].waited = 0;
    return XR_SUCCESS;
}
static XRAPI_ATTR XrResult XRAPI_CALL t_EnumerateSwapchainFormats(XrSession s, uint32_t cap, uint32_t *n, int64_t *f) {
    (void)s;
    *n = 1;
    if (cap) f[0] = VK_FORMAT_B8G8R8A8_SRGB;
    return XR_SUCCESS;
}
static XRAPI_ATTR XrResult XRAPI_CALL t_EnumerateViewConfigurationViews(XrInstance i, XrSystemId s, XrViewConfigurationType t, uint32_t cap, uint32_t *n,
                                                                        XrViewConfigurationView *v) {
    (void)i, (void)s, (void)t;
    *n = 2;
    for (uint32_t e = 0; e < cap; e++) v[e].recommendedImageRectWidth = v[e].recommendedImageRectHeight = 1728, v[e].maxImageRectWidth = v[e].maxImageRectHeight = 4096;
    return XR_SUCCESS;
}
// (a pose says which eye and which display time it is for: x and y)
static float pose_x(XrTime t) { return (float)(t / 1000 % 10000000) * 1e-3f; }
static XRAPI_ATTR XrResult XRAPI_CALL t_LocateViews(XrSession s, const XrViewLocateInfo *li, XrViewState *vs, uint32_t cap, uint32_t *n, XrView *v) {
    (void)s;
    *n = 2;
    vs->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    for (uint32_t e = 0; e < cap; e++)
        v[e].pose = (XrPosef){{0, 0, 0, 1}, {pose_x(li->displayTime), (float)e, 0}}, v[e].fov = (XrFovf){-0.8f, 0.8f, 0.8f, -0.8f};
    return XR_SUCCESS;
}
static XRAPI_ATTR XrResult XRAPI_CALL t_LocateSpace(XrSpace s, XrSpace b, XrTime t, XrSpaceLocation *l) {
    (void)s, (void)b, (void)t;
    l->locationFlags = 0;
    return XR_SUCCESS;
}

// ---- the refreshes: the XR thread waits in xrWaitFrame until step() lets it make one
static sem_t go, back;
static bool stopping;
static struct { int refreshes, own, eyes, black; bool count; } seen;  // (eyes: with a projection layer of the eyes'; black: of the black image)
static uint8_t upload[512 * 512 * 4];  // (what was copied into the small images' swapchain)
static const uint8_t *small(int x, int y) { return upload + 4 * (y * 128 + x); }
static XRAPI_ATTR XrResult XRAPI_CALL t_WaitFrame(XrSession s, const XrFrameWaitInfo *wi, XrFrameState *f) {
    (void)s, (void)wi;
    sem_post(&back);
    sem_wait(&go);
    int64_t per = 1000000000ll / hz;
    if (!stopping) now += (uint64_t)per;
    f->predictedDisplayTime = (XrTime)now + 2 * per, f->predictedDisplayPeriod = per, f->shouldRender = XR_TRUE;
    return XR_SUCCESS;
}
static XRAPI_ATTR XrResult XRAPI_CALL t_BeginFrame(XrSession s, const XrFrameBeginInfo *bi) { return (void)s, (void)bi, XR_SUCCESS; }
static XRAPI_ATTR XrResult XRAPI_CALL t_EndFrame(XrSession s, const XrFrameEndInfo *ei) {
    (void)s;
    seen.refreshes += seen.count;
    for (uint32_t i = 0; i < ei->layerCount; i++) {
        const XrCompositionLayerProjection *p = (const XrCompositionLayerProjection *)ei->layers[i];
        bool proj = p->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION;
        int own = 0;
        for (uint32_t e = 0; e < (proj ? p->viewCount : 1); e++) {
            const XrSwapchainSubImage *si = proj ? &p->views[e].subImage : &((const XrCompositionLayerQuad *)p)->subImage;
            int c = chain_of(si->swapchain);
            if (c < 0) continue;
            const XrRect2Di *r = &si->imageRect;
            if (sc[c].acquired) bad("a layer names a swapchain with an image acquired");
            if (sc[c].last < 0) { bad("a layer names a swapchain with nothing released"); continue; }
            if (si->imageArrayIndex >= sc[c].layers) { bad("a layer past the array"); continue; }
            if (r->offset.x < 0 || r->offset.y < 0 || r->offset.x + r->extent.width > (int)sc[c].w || r->offset.y + r->extent.height > (int)sc[c].h) bad("a rect outside its image");
            if (!proj) continue;
            if (r->extent.width == XR_BLACK_S && r->extent.height == XR_BLACK_S) {  // (Black Frame Insertion's dark refresh)
                for (int y = r->offset.y; y < r->offset.y + XR_BLACK_S; y++)
                    for (int x = r->offset.x; x < r->offset.x + XR_BLACK_S; x++)
                        if (memcmp(small(x, y), "\0\0\0\xff", 4)) { bad("the black image is not black"); y = x = 1 << 20; }
                seen.black += seen.count && e == 0;
                continue;
            }
            if (r->extent.width != 1728 || r->extent.height != 1728) { bad("not the eye's size"); continue; }
            Pic pic = sc[c].pic[sc[c].last][si->imageArrayIndex];
            if (pic.eye != (int)e + 1) bad(pic.eye ? "the other eye's picture" : "an eye nobody drew");
            const XrVector3f *at = &p->views[e].pose.position;
            if (at->x != pose_x(pic.t) || at->y != (float)e) bad("a pose its picture was not drawn with");
            own += llabs(pic.t - ei->displayTime) < 1000000;
            seen.eyes += seen.count && e == 0;
        }
        if (proj && seen.count && own == 2) seen.own++;
    }
    return XR_SUCCESS;
}

// ---- the device: a view knows its image and layer, drawing leaves a Pic there
VkResult vkCreateImageView(VkDevice d, const VkImageViewCreateInfo *vi, const VkAllocationCallbacks *a, VkImageView *v) {
    (void)d, (void)a;
    if (nviews == VIEWS) return VK_ERROR_OUT_OF_HOST_MEMORY;
    int im = (int)(uintptr_t)vi->image - 0x10000;
    const VkImageSubresourceRange *r = &vi->subresourceRange;
    if (r->baseArrayLayer + r->layerCount > sc[im / IMAGES].layers || (vi->viewType == VK_IMAGE_VIEW_TYPE_2D && r->layerCount != 1)) bad("a view past its image");
    view[nviews] = (typeof(view[0])){im / IMAGES, im % IMAGES, r->baseArrayLayer, r->layerCount, true};
    *v = (VkImageView)(uintptr_t)++nviews;
    return VK_SUCCESS;
}
void vkDestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) { (void)d, (void)a, view[(uintptr_t)v - 1].there = false; }
static void draw(const XrEyeTarget *t, int eye, XrTime at) {
    typeof(view[0]) *v = &view[(uintptr_t)t->view - 1];
    if (!v->there || v->n != 1) { bad("drawn through no view of one eye"); return; }
    if ((int)(uintptr_t)t->image != 0x10000 + v->chain * IMAGES + v->img || t->layer != v->base) bad("a target whose image and view differ");
    if (!sc[v->chain].waited || sc[v->chain].next != v->img) bad("drawn into an image not acquired");
    sc[v->chain].pic[v->img][v->base] = (Pic){eye + 1, at};
}
VkResult vkQueueWaitIdle(VkQueue q) { return (void)q, VK_SUCCESS; }
PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance i, const char *n) { return (void)i, (void)n, NULL; }
VkResult vkAllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *i, VkCommandBuffer *o) { return (void)d, (void)i, *o = NULL, VK_SUCCESS; }
VkResult vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo *i, const VkAllocationCallbacks *a, VkDeviceMemory *o) { return (void)d, (void)i, (void)a, *o = (VkDeviceMemory)1, VK_SUCCESS; }
VkResult vkBeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *i) { return (void)c, (void)i, VK_SUCCESS; }
VkResult vkBindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize o) { return (void)d, (void)b, (void)m, (void)o, VK_SUCCESS; }
void vkCmdCopyBufferToImage(VkCommandBuffer c, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r) { (void)c, (void)b, (void)i, (void)l, (void)n, (void)r; }
void vkCmdPipelineBarrier(VkCommandBuffer c, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier *m, uint32_t nb,
                          const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *i) { (void)c, (void)s, (void)d, (void)f, (void)nm, (void)m, (void)nb, (void)b, (void)ni, (void)i; }
VkResult vkCreateBuffer(VkDevice d, const VkBufferCreateInfo *i, const VkAllocationCallbacks *a, VkBuffer *o) { return (void)d, (void)a, *o = (VkBuffer)1, i->size <= sizeof upload ? VK_SUCCESS : VK_ERROR_UNKNOWN; }
VkResult vkCreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *i, const VkAllocationCallbacks *a, VkCommandPool *o) { return (void)d, (void)i, (void)a, *o = (VkCommandPool)1, VK_SUCCESS; }
VkResult vkCreateFence(VkDevice d, const VkFenceCreateInfo *i, const VkAllocationCallbacks *a, VkFence *o) { return (void)d, (void)i, (void)a, *o = (VkFence)1, VK_SUCCESS; }
void vkDestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) { (void)d, (void)b, (void)a; }
void vkDestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) { (void)d, (void)p, (void)a; }
void vkDestroyFence(VkDevice d, VkFence f, const VkAllocationCallbacks *a) { (void)d, (void)f, (void)a; }
VkResult vkEndCommandBuffer(VkCommandBuffer c) { return (void)c, VK_SUCCESS; }
void vkFreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) { (void)d, (void)m, (void)a; }
void vkGetBufferMemoryRequirements(VkDevice d, VkBuffer b, VkMemoryRequirements *r) { (void)d, (void)b, *r = (VkMemoryRequirements){sizeof upload, 1, 1}; }
void vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice d, VkPhysicalDeviceMemoryProperties *p) {
    (void)d, memset(p, 0, sizeof *p);
    p->memoryTypeCount = 1, p->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
}
VkResult vkMapMemory(VkDevice d, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize s, VkMemoryMapFlags f, void **p) { return (void)d, (void)m, (void)o, (void)s, (void)f, *p = upload, VK_SUCCESS; }
VkResult vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) { return (void)q, (void)n, (void)s, (void)f, VK_SUCCESS; }
void vkUnmapMemory(VkDevice d, VkDeviceMemory m) { (void)d, (void)m; }
VkResult vkWaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 a, uint64_t t) { return (void)d, (void)n, (void)f, (void)a, (void)t, VK_SUCCESS; }

// ---- the rest of the program
XrCore g_xr = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
__thread bool xr_rt_call;
#define DEF(n) PFN_##n p_##n;
XR_FUNCS(DEF)
static uint64_t seq;
static int vsyncs, lock30, held30, pacer_told;
bool xr_ok_(XrResult r, const char *what) { return XR_SUCCEEDED(r) || (LOG("[xr] %s failed: %d\n", what, r), false); }
bool xr_time_to_plat(XrTime t, int64_t *ns) { return *ns = t, true; }
bool xr_session_create(void) { return true; }
void xr_session_destroy(void) {}
bool xr_instance_create(void) { return false; }
void xr_poll_events(bool *quit) { (void)quit; }
void xr_request_app_quit(void) {}
void xr_update_app_space(XrTime t) { (void)t; }
void xr_input_frame(void) {}
void xr_input_pointer(XrTime t) {  // (the menu laser up all along: its layers' rects are checked too)
    (void)t;
    XrPointerPose p = {.shown = true, .dot = true, .dir = {0, 0, -1}, .length = 2, .head = {0, 1, 0}};
    xr_pointer_set(&p);
}
bool xr_input_gaze(XrSpace s, XrTime t, float d[3]) { return (void)s, (void)t, (void)d, false; }
void vk_queue_lock(void) {}
void vk_queue_unlock(void) {}
uint64_t vk_completed_seq(void) { return seq; }
uint64_t rec_submitted(void) { return seq; }
uint64_t plat_now_ns(void) { return now; }
void plat_sleep_until_ns(uint64_t t) { (void)t; }
void plat_thread_realtime(uint64_t ns) { (void)ns; }
void plat_thread_perf_core(int what) { (void)what; }
bool edge_passthrough_wanted(void) { return false; }
bool pace_is_slow(void) { return false; }
bool pace_target_30(void) { return false; }
bool pace_held_30(void) { return lock30 || held30; }
void pace_xr_frame_ms(double ms) { (void)ms, pacer_told++; }
void pace_xr_lock(int fps) { lock30 = fps == 30, pacer_told++; }
void vi_external_vsync(uint64_t t) { (void)t, vsyncs++; }
static const char *root;
const char *rt_data_root(void) { return root; }

static void step(void) { sem_post(&go), sem_wait(&back); }

// The game: a frame every vsync (every second one held at 30), its poses located there, submitted at once or as soon as
// the set before leaves room, then its in-betweens
static bool game_waits;
static void game(void) {
    static int at;
    static uint64_t id;
    static XrEyeView ev[2];
    if (!game_waits) {
        if (vsyncs - at < 1 + (lock30 || held30)) return;
        at = vsyncs;
        if (!xr_latch_views_id(ev, &id)) return;
    }
    uint32_t hud;
    if ((game_waits = !xr_set_begin(0, &hud))) return;
    for (int e = 0; e < 2; e++) {
        XrEyeTarget t;
        if (xr_eye_target(e, &t)) draw(&t, e, xr_latch_time(id));
        else bad("no image for an eye");
    }
    uint64_t ids[2] = {id, id};
    if (xr_set_views(ids, ev)) bad("the set's poses are not its eyes'");
    int64_t times[4];
    xr_reshow_times(times);
    xr_set_submit(++seq);
    uint64_t latch;
    bool hidden = false;
    int n = xr_ib_due(times, &latch, &hidden);
    if (!xr_ib_room()) return;
    for (int k = 1; k < n && k < (int)ceilf(xr_refreshes_avg() - 0.01f); k++) {
        XrEyeTarget t[2];
        bool both = xr_ib_target(k, 0, &t[0]) && xr_ib_target(k, 1, &t[1]);
        XrEyeView v[2];
        uint64_t kid;
        if (both && xr_ib_views(k, v, &kid)) for (int e = 0; e < 2; e++) draw(&t[e], e, times[k]);
        xr_ib_ready(k, ++seq, both ? t[0].extent.width : 0, t[0].extent.height);
    }
}

static double play_from(double secs, double from) {  // (counted from there on); the share of refreshes with a picture of their own
    memset(&seen, 0, sizeof seen);
    for (int r = 0; r < (int)(secs * hz); r++) {
        seen.count = r >= (int)(from * hz);
        step(), game();
    }
    if (seen.eyes + seen.black < seen.refreshes) bad("a refresh without the eyes");
    return seen.refreshes ? (double)seen.own / seen.refreshes : 0;
}
static double play(double secs) { return play_from(secs, 1); }
static void start(int rate, int fps) {
    sem_init(&go, 0, 0), sem_init(&back, 0, 0);
    hz = rate;
    g_xr.session = (XrSession)1, g_xr.app = (XrSpace)1, g_xr.running = true, g_xr.display_hz = (float)hz, g_xr.begin_ns = now;
    g_xr.lead = XR_LEAD_NONE, g_xr.quad_dist = 2, g_xr.quad_width = 2.2f;
    setenv("LARECOMP_XR_FPS", fps == 60 ? "60" : "30", 1);
    XrChainInfo hud;
    if (!xr_start((VkQueue)1, 0, 1920, 1080, &hud)) bad("no start");
    sem_wait(&back);
    xr_set_grid(1);  // (in-betweens made)
}
static void end(void) {
    stopping = true;
    g_xr.stop = true;
    sem_post(&go);
    g_xr.inst = (XrInstance)1;
    xr_shutdown();
    if (live) bad("swapchains left at the end");
    for (int i = 0; i < nviews; i++) if (view[i].there) { bad("views left at the end"); break; }
}

// ---- the cases, each a process of its own (the code keeps its choices for the session)
static int failed;
static char text[400];
#define CASE(name, env, ...)                                                                                              \
    do {                                                                                                                  \
        fflush(stdout);                                                                                                   \
        pid_t p = fork();                                                                                                 \
        if (!p) {                                                                                                         \
            char f[600];                                                                                                  \
            snprintf(f, sizeof f, "%s/chains-%d.log", root, __COUNTER__);                                                 \
            if (!freopen(f, "w", stderr)) exit(3);                                                                        \
            if (env) putenv((char[]){"LARECOMP_XR_EYE_LAYERS=0"});                                                        \
            bool ok = true;                                                                                               \
            snprintf(text, sizeof text, "%s", name);                                                                      \
            __VA_ARGS__                                                                                                   \
            end();                                                                                                        \
            printf("%s %s; %d errors\n", ok && !errors ? "ok  " : "FAIL", text, errors);                                  \
            fflush(stdout);                                                                                               \
            _exit(!(ok && !errors));                                                                                      \
        }                                                                                                                 \
        int st = 1;                                                                                                       \
        waitpid(p, &st, 0);                                                                                               \
        if (st && !WIFEXITED(st)) printf("FAIL %s: signal %d\n", name, WTERMSIG(st));                                     \
        failed += st != 0;                                                                                                \
    } while (0)
#define SAY(...) snprintf(text + strlen(text), sizeof text - strlen(text), __VA_ARGS__)
static bool logged(const char *what) {
    fflush(stderr);
    char f[600], line[2048];
    snprintf(f, sizeof f, "/proc/self/fd/%d", fileno(stderr));
    FILE *in = fopen(f, "r");
    bool yes = false;
    while (in && fgets(line, sizeof line, in)) yes |= strstr(line, what) != NULL;
    if (in) fclose(in);
    return yes;
}

int main(int argc, char **argv) {
    root = argc > 1 ? argv[1] : ".";
#define SET(n) p_xr##n = t_##n;
    SET(CreateSwapchain) SET(DestroySwapchain) SET(EnumerateSwapchainImages) SET(AcquireSwapchainImage) SET(WaitSwapchainImage) SET(ReleaseSwapchainImage)
    SET(EnumerateSwapchainFormats) SET(EnumerateViewConfigurationViews) SET(LocateViews) SET(LocateSpace) SET(WaitFrame) SET(BeginFrame) SET(EndFrame)
    static const int mode[4][2] = {{90, 60}, {90, 30}, {120, 60}, {120, 30}};
    // the swapchains there are, and the share of refreshes with a picture of their own (one an eye at 120 Hz and 30 FPS
    // wants 19: of four refreshes the last has none)
    static const int count[2][4] = {{10, 9, 7, 11}, {11, 15, 11, 15}};
    static const double want[2][4] = {{1, 1, 1, 1}, {1, 1, 1, 0.75}};
    for (int way = 0; way < 3; way++)
        for (int m = 0; m < 4; m++)
            CASE(way == 0 ? "both eyes in one" : way == 1 ? "one an eye" : "arrays refused", way == 1, {
                no_arrays = way == 2;
                start(mode[m][0], mode[m][1]);
                double s = play(8);
                int e = way > 0;
                SAY(", %d Hz, game at %d: %d swapchains (%d expected), %d refused, %.1f%% of refreshes with a picture of their own", mode[m][0], mode[m][1], peak,
                    count[e][m], refusals, 100 * s);
                ok = live == count[e][m] && fabs(s - want[e][m]) < 0.01 && peak <= 16 && (want[e][m] < 1 || refusals == (way == 2));
                if (want[e][m] < 1) ok &= logged("IN-BETWEEN PICTURES MISSING");
                else ok &= !logged("PICTURES MISSING");
            });
    for (int way = 0; way < 2; way++)
        for (int first = 60; first >= 30; first -= 30)
            CASE(way ? "one an eye" : "both eyes in one", way, {
                start(90, first);
                double a = play(8);
                xr_set_game_fps(first == 60 ? 0 : 60);
                double b = play(8);
                xr_set_game_fps(first == 60 ? 60 : 0);
                double c = play(8);
                SAY(", 90 Hz, game at %d, then %d, then %d: %d swapchains, %d refused, %.1f / %.1f / %.1f%%", first, 90 - first, first, peak, refusals, 100 * a, 100 * b, 100 * c);
                ok = peak <= 16 && !refusals && a > 0.99 && b > 0.99 && c > 0.99;
            });
    // the pacer holds the game at 30 where the display's rate gives 60, and lets it go: four refreshes a frame at 120 Hz, three at
    // 90, each with a picture of its own, a few refreshes at a change aside; the pacer is not told (it would end its hold)
    for (int way = 0; way < 2; way++)
        for (int rate = 90; rate <= 120; rate += 30)
            CASE(way ? "one an eye" : "both eyes in one", way, {
                start(rate, 60);
                bool all = rate == 90 || !way;  // (one an eye at 120 Hz: the last of four has none, as above)
                double a = play(8);
                int told = pacer_told;
                held30 = 1;
                play_from(1, 0);
                int in = seen.refreshes - seen.own;
                double b = play(8);
                float refr = xr_refreshes_avg();
                held30 = 0;
                play_from(1, 0);
                int out = seen.refreshes - seen.own;
                double c = play(8);
                ok = a > 0.99 && c > 0.99 && (all ? b > 0.99 : fabs(b - 0.75) < 0.01) && refr == rate / 30 && xr_refreshes_avg() == xr_refreshes_unheld() && pacer_told == told &&
                     peak <= 16 && (!all || in <= 6) && out <= 6;
                int most = 0;
                for (int i = 0; i < 40 && all; i++) {  // (many of them, on every refresh of the cadence)
                    held30 = !held30;
                    play_from(0.5 + i * 0.011, 0);
                    if (seen.refreshes - seen.own > most) most = seen.refreshes - seen.own;
                }
                SAY(", %d Hz, game at 60, held at 30, at 60: %.0f refreshes a frame held, %d swapchains, %.1f / %.1f / %.1f%%; without one of their own at the change %d and %d, at most %d in 40",
                    rate, refr, peak, 100 * a, 100 * b, 100 * c, in, out, most);
                ok &= most <= 6 && pacer_told == told;
            });
    CASE("room for 8", false, {  // (the in-betweens' come first, and no half of a third pair stays)
        limit = 8;
        start(90, 60);
        double s = play(8);
        SAY(", 90 Hz, game at 60: %d swapchains, %.1f%%", live, 100 * s);
        ok = live == 7 && s > 0.99;
    });
    CASE("room for 5", false, {  // (none for the in-betweens: said, nothing left behind, and made once there is room)
        limit = 5;
        start(90, 30);
        double s = play(60);
        int n = refusals;
        bool said = logged("IN-BETWEEN PICTURES MISSING");
        limit = 0;
        play(170);
        double b = play(8);
        SAY(", 90 Hz, game at 30: %d swapchains, %.1f%%, asked %d times in a minute%s; then no limit: %.1f%%", limit ? live : 5, 100 * s, n, said ? "" : ", NOT SAID", 100 * b);
        ok = said && s < 0.4 && n >= 2 && n <= 4 && b > 0.99;
    });
    CASE("the black image and the laser's", false, {
        setenv("LARECOMP_XR_BFI", "1", 1);
        start(120, 60);
        xr_set_grid(0);
        play(8);
        XrCompositionLayerQuad q[2];
        ok = xr_pointer_layers(q) == 2;
        const XrRect2Di beam = q[0].subImage.imageRect, dot = q[1].subImage.imageRect;
        for (int y = 0; y < 512; y++) {  // (clear on both sides of the beam and left of the dot)
            const int x[4] = {beam.offset.x - 1, beam.offset.x + beam.extent.width, dot.offset.x - 1, XR_BLACK_S + 8};
            for (int i = 0; i < 4; i++) ok &= !memcmp(small(x[i], y), "\0\0\0", 4);
        }
        ok &= small(beam.offset.x + 16, 500)[3] > 100 && small(dot.offset.x + 32, dot.offset.y + 32)[3] == 255 && !small(dot.offset.x, dot.offset.y)[3];
        SAY(", 120 Hz, Black Frame Insertion: %d swapchains, %d of %d refreshes black", live, seen.black, seen.refreshes);
        ok &= live == 5 && abs(2 * seen.black - seen.refreshes) < 10;
    });
    printf(failed ? "%d failed\n" : "all passed\n", failed);
    return failed != 0;
}
