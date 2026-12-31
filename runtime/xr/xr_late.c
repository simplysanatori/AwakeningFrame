// The head correction's display side (xr_late.h).
//
// SteamVR shows a picture on every refresh until the next one comes, and each time where the head was predicted to be
// when the game drew it: 50 ms before, and for two or more refreshes the same place, while the head moves on. That is
// the doubled world. Here the XR thread takes the newest finished picture right before each refresh, asks where the
// head will be at that refresh (30 ms ahead, always the same) and draws the picture again as seen from there, with the
// scene's depth, so near and far things move by their own amounts.
//
// That has to be done in time whatever the game is drawing. On the game's queue it would wait behind a whole frame, so
// it runs on a second device whose queue has a high global priority: on the Steam Frame (Turnip) the GPU stops the
// game's work for it and goes on after. A device can have only one such queue here and the runtime's swapchain images
// cannot be shared, so the session and its swapchains belong to the second device, and the game draws into images of
// ours that both devices see (VK_KHR_external_memory_fd).
//
// The hand-over is the XR thread's (xr_loop.c): a set is taken once the game's GPU work for it is done
// (vk_completed_seq), and its images go back to the game only when the last reads here are done (xr_late_idle).
//
//   LARECOMP_XR_LATE=0|1|force  off, on where a high priority is given (the Steam Frame's default), or at any priority
//                               (a desktop test: then it waits behind the game)
//   LARECOMP_XR_LATE_ITER       depth reads of the search (2)
//   LARECOMP_XR_LATE_SHARP=0    plain bilinear reads of the picture instead of the sharper ones (Catmull-Rom)
//   LARECOMP_XR_LATE_ROUND=<r>  the sharper ones only within r picture heights of where the eye looks (0, the default: everywhere)
//   LARECOMP_XR_LATE_WAIT=1     a test: each one waited for right away, and how long it took logged
//   LARECOMP_XR_LATE_SHOW=1     a test: the depth (half of 1 / metres, as grey) instead of the picture
#include "xr_late.h"
#include "xr_input.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"

#if !defined(__linux__) || defined(__ANDROID__) || defined(XR_LATE_NONE)
bool xr_late_on(void) { return false; }
bool xr_late_failed(void) { return false; }
bool xr_late_devices(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci,
                     VkResult (*session_device)(VkPhysicalDevice, const VkDeviceCreateInfo *, VkDevice *), VkDevice *game, VkResult *r) {
    return (void)phys, (void)ci, (void)session_device, (void)game, (void)r, false;
}
bool xr_late_images(VkFormat fmt, uint32_t w, uint32_t h, uint32_t hud_w, uint32_t hud_h) { return (void)fmt, (void)w, (void)h, (void)hud_w, (void)hud_h, false; }
XrChain *xr_late_out(void) { return NULL; }
XrChain *xr_late_hud(void) { return NULL; }
void xr_late_destroy(void) {}
void xr_late_destroy_device(void) {}
bool xr_late_draw(const XrSet *s, bool eyes, XrTime t, XrView at[2], XrSpace *space) { return (void)s, (void)eyes, (void)t, (void)at, (void)space, false; }
bool xr_late_idle(uint64_t ns) { return (void)ns, true; }
void xr_late_log(void) {}
bool xr_late_set_images(VkImage *eyes, VkImage *hud) { return (void)eyes, (void)hud, false; }
bool xr_late_depth(bool fresh, XrEyeTarget out[2]) { return (void)fresh, (void)out, false; }
void xr_late_no_depth(void) {}
#else
#include <unistd.h>

uint32_t *vk_glsl_to_spirv(const char *src, int stage, const char *name, size_t *nwords);  // (runtime/nvn/vulkan/shaders.c)
#include "../nvn/maxwell/shader.h"  // STAGE_*

enum { LATE_PAIRS = XR_PAIRS, DEPTHS = XR_PAIRS + 1, SLOTS = 3 };  // (a depth more: the set being built has one before it has to)
typedef struct {
    VkImage gimg, img;            // the game's device's, the session's: the same memory
    VkDeviceMemory gmem, mem;
    VkImageView view;             // the session's (all layers)
    VkImageView gview[2];         // the game's, one a layer
} Shared;

static struct {
    bool on, failed;
    VkDevice gdev;                // the game's
    uint32_t qfam;
    Shared eye[LATE_PAIRS], hud[LATE_PAIRS], z[DEPTHS];
    uint32_t w, h, zw, zh, hw, hh;
    XrChain out[2], out_hud;
    int z_last;                   // (presenting thread) the depth of the latest new pictures (+ 1; 0: none)
    // what draws
    VkShaderModule vs, fs;
    VkSampler smp;
    VkDescriptorSetLayout sl;
    VkDescriptorPool dp;
    VkDescriptorSet ds_eye[LATE_PAIRS], ds_z[DEPTHS];
    VkPipelineLayout pl;
    VkPipeline p;
    VkCommandPool pool;
    VkQueryPool qp;
    double ts_ms;                 // ms a timestamp tick (0: none)
    struct { VkCommandBuffer cb; VkFence f; bool busy, timed; uint64_t at; } slot[SLOTS];
    uint32_t next;
    int iter;
    bool sharp, wait, show;
    float round_;  // (LARECOMP_XR_LATE_ROUND)
    uint64_t hud_serial, eye_serial;  // the sets whose HUD / pictures were taken over (XrSet.serial)
    bool have;
    XrView at[2];
    XrSpace space;
} L;

// (the XR thread's, xr_late_log)
static struct {
    uint64_t drawn, huds, gpu_n, slow, stuck, fail, still, flat, wait_n;
    double gpu, gpu_max, cpu, cpu_max, deg, deg_max, mm, mm_max, wait, wait_max;
} st;

bool xr_late_on(void) { return L.on; }
bool xr_late_failed(void) { return L.failed; }
XrChain *xr_late_out(void) { return L.out; }
XrChain *xr_late_hud(void) { return &L.out_hud; }

// 0 no, 1 at a high priority, 2 at any
static int wanted(void) {
    const char *e = getenv("LARECOMP_XR_LATE");
    if (e && *e) return !strcmp(e, "force") ? 2 : atoi(e) != 0;
#ifdef __aarch64__
    return 1;
#else
    return 0;
#endif
}

// ---- the devices
#define SHARE VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
#define DEPTH_FMT VK_FORMAT_R16_SFLOAT  // 1 / the distance along the view, in 1/m; 0: infinitely far

static VkImageCreateInfo image_info(VkFormat fmt, VkImageUsageFlags usage, uint32_t w, uint32_t h, uint32_t layers, const void *next) {
    return (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = next, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                               .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = layers, .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
}
#define EYE_USE (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
#define HUD_USE (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)

static bool shareable(VkPhysicalDevice phys, VkFormat fmt, VkImageUsageFlags usage) {
    VkPhysicalDeviceExternalImageFormatInfo ex = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .handleType = SHARE};
    VkPhysicalDeviceImageFormatInfo2 fi = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, .pNext = &ex, .format = fmt,
                                           .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    VkExternalImageFormatProperties ep = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 fp = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &ep};
    const VkExternalMemoryFeatureFlags need = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
    return vkGetPhysicalDeviceImageFormatProperties2(phys, &fi, &fp) == VK_SUCCESS && fp.imageFormatProperties.maxArrayLayers >= 2 &&
           (ep.externalMemoryProperties.externalMemoryFeatures & need) == need;
}

bool xr_late_devices(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci,
                     VkResult (*session_device)(VkPhysicalDevice, const VkDeviceCreateInfo *, VkDevice *), VkDevice *game, VkResult *result) {
    int want = wanted();
    if (!want || !ci->queueCreateInfoCount) return false;
    const char *why = NULL;
    L.qfam = ci->pQueueCreateInfos[0].queueFamilyIndex;
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, NULL);
    VkExtensionProperties *xp = calloc(n ? n : 1, sizeof *xp);
    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, xp);
    bool fd = false;
    const char *prio_ext = NULL;
    for (uint32_t i = 0; i < n; i++) {
        fd |= !strcmp(xp[i].extensionName, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        if (!strcmp(xp[i].extensionName, VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME)) prio_ext = VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME;
        else if (!prio_ext && !strcmp(xp[i].extensionName, VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME)) prio_ext = VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME;
    }
    free(xp);
    if (!fd) why = "the driver shares no images";
    else if (!prio_ext && want < 2) why = "the driver has no queue priorities";
    else if (!shareable(phys, VK_FORMAT_B8G8R8A8_UNORM, HUD_USE) || !shareable(phys, DEPTH_FMT, EYE_USE)) why = "the driver shares no images of these kinds";
    VkDevice dev = VK_NULL_HANDLE;
    const char *at = "";
    if (!why) {
        // The session's device: what SteamVR's own shaders on it need (device.c, the game's) and what the pass here does
        VkPhysicalDeviceVulkan13Features h13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features h12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &h13};
        VkPhysicalDeviceVulkan11Features h11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &h12};
        VkPhysicalDeviceFeatures2 hf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &h11};
        vkGetPhysicalDeviceFeatures2(phys, &hf);
        VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                                .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE, .maintenance4 = h13.maintenance4};
        VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13,
                                                .timelineSemaphore = h12.timelineSemaphore,
                                                .shaderOutputViewportIndex = h12.shaderOutputViewportIndex, .shaderOutputLayer = h12.shaderOutputLayer};
        VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12, .multiview = h11.multiview};
        VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11,
                                       .features = {.samplerAnisotropy = hf.features.samplerAnisotropy}};
        static const struct { VkQueueGlobalPriorityKHR p; const char *name; } level[] = {
            {VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR, "high"}, {VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR, "the game's own"}};
        for (int i = 0; i < want && !dev; i++) {
            float one = 1.0f;
            VkDeviceQueueGlobalPriorityCreateInfoKHR gp = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR, .globalPriority = level[i].p};
            bool ask = prio_ext && i == 0;
            VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .pNext = ask ? &gp : NULL,
                                          .queueFamilyIndex = L.qfam, .queueCount = 1, .pQueuePriorities = &one};
            const char *ext[2] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, prio_ext};
            VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
                                     .enabledExtensionCount = ask ? 2 : 1, .ppEnabledExtensionNames = ext};
            VkResult r = session_device(phys, &di, &dev);
            if (r != VK_SUCCESS) dev = VK_NULL_HANDLE, LOG("[late] no device with a queue of %s priority (%d)\n", level[i].name, r);
            at = level[i].name;
        }
        if (!dev) why = "no queue that goes before the game's";
    }
    if (why) {
        L.failed = true;
        LOG("[late] head correction off: %s\n", why);
        return false;
    }
    // the game's own, as it asked for it, and able to share its images
    const char **ext = calloc(ci->enabledExtensionCount + 1, sizeof *ext);
    bool there = false;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)
        ext[i] = ci->ppEnabledExtensionNames[i], there |= !strcmp(ext[i], VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    VkDeviceCreateInfo gi = *ci;
    if (!there) ext[gi.enabledExtensionCount++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
    gi.ppEnabledExtensionNames = ext;
    *result = vkCreateDevice(phys, &gi, NULL, game);
    free(ext);
    if (*result != VK_SUCCESS) return true;  // (the caller says so and stops, as ever)
    g_xr.vdev = dev;
    vkGetDeviceQueue(dev, L.qfam, 0, &g_xr.queue);
    L.gdev = *game;
    L.on = true;
    LOG("[late] head correction: a device of its own for the headset, its queue's priority %s\n", at);
    return true;
}

// ---- the images both devices see
static uint32_t local_type(uint32_t bits) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_xr.vphys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if (bits >> i & 1 && mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) return i;
    return UINT32_MAX;
}

static void shared_free(Shared *s) {
    for (int e = 0; e < 2; e++) if (s->gview[e]) vkDestroyImageView(L.gdev, s->gview[e], NULL);
    if (s->view) vkDestroyImageView(g_xr.vdev, s->view, NULL);
    if (s->img) vkDestroyImage(g_xr.vdev, s->img, NULL);
    if (s->mem) vkFreeMemory(g_xr.vdev, s->mem, NULL);
    if (s->gimg) vkDestroyImage(L.gdev, s->gimg, NULL);
    if (s->gmem) vkFreeMemory(L.gdev, s->gmem, NULL);
    memset(s, 0, sizeof *s);
}

static bool shared_make(Shared *s, const char *what, VkFormat fmt, VkImageUsageFlags usage, uint32_t w, uint32_t h, uint32_t layers) {
    const char *at = "the image";
    VkExternalMemoryImageCreateInfo ex = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = SHARE};
    VkImageCreateInfo ci = image_info(fmt, usage, w, h, layers, &ex);
    VkResult r = vkCreateImage(L.gdev, &ci, NULL, &s->gimg);
    if (r != VK_SUCCESS) goto bad;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(L.gdev, s->gimg, &mr);
    at = "its memory";
    VkMemoryDedicatedAllocateInfo de = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = s->gimg};
    VkExportMemoryAllocateInfo xp = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &de, .handleTypes = SHARE};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &xp, .allocationSize = mr.size, .memoryTypeIndex = local_type(mr.memoryTypeBits)};
    r = ai.memoryTypeIndex == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkAllocateMemory(L.gdev, &ai, NULL, &s->gmem);
    if (r == VK_SUCCESS) r = vkBindImageMemory(L.gdev, s->gimg, s->gmem, 0);
    if (r != VK_SUCCESS) goto bad;
    at = "its handle";
    PFN_vkGetMemoryFdKHR get = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(L.gdev, "vkGetMemoryFdKHR");
    VkMemoryGetFdInfoKHR gf = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = s->gmem, .handleType = SHARE};
    int fd = -1;
    r = get ? get(L.gdev, &gf, &fd) : VK_ERROR_EXTENSION_NOT_PRESENT;
    if (r != VK_SUCCESS) goto bad;
    at = "the headset device's image";
    r = vkCreateImage(g_xr.vdev, &ci, NULL, &s->img);
    if (r == VK_SUCCESS) {
        VkMemoryRequirements m2;
        vkGetImageMemoryRequirements(g_xr.vdev, s->img, &m2);
        de.image = s->img;
        VkImportMemoryFdInfoKHR im = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .pNext = &de, .handleType = SHARE, .fd = fd};
        ai.pNext = &im;
        r = m2.size > mr.size ? VK_ERROR_INVALID_EXTERNAL_HANDLE : vkAllocateMemory(g_xr.vdev, &ai, NULL, &s->mem);
    }
    if (r != VK_SUCCESS) close(fd);  // (imported, it is the driver's)
    else r = vkBindImageMemory(g_xr.vdev, s->img, s->mem, 0);
    if (r != VK_SUCCESS) goto bad;
    at = "a view";
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s->img, .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY, .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
    r = vkCreateImageView(g_xr.vdev, &vi, NULL, &s->view);
    vi.image = s->gimg, vi.viewType = VK_IMAGE_VIEW_TYPE_2D, vi.subresourceRange.layerCount = 1;
    for (uint32_t e = 0; e < layers && r == VK_SUCCESS; e++)
        vi.subresourceRange.baseArrayLayer = e, r = vkCreateImageView(L.gdev, &vi, NULL, &s->gview[e]);
    if (r == VK_SUCCESS) return true;
bad:
    LOG("[late] no shared %s image %ux%u: %s failed (%d)\n", what, w, h, at, r);
    shared_free(s);
    return false;
}

// ---- the pass
// p: a place in the picture to be shown (0..1, top down); its ray in the eye there, and where the source picture has
// it: first by the turn alone, then moved `m.z` times by the miss of that point's projection. The depth is 1 / distance,
// so a point is (ray, 1 / distance) up to scale, and nothing there (0) is infinitely far without a case of its own.
// Past the source's edge its last pixels go on for a twentieth of the picture and fade to nothing.
static const char *vs_src =
    "#version 450\n"
    "void main() {\n"
    "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char *fs_src =
    "#version 450\n"
    "layout(push_constant) uniform P {\n"
    "  vec4 r[3];  // source eye -> shown eye: the turn's rows, w the move in metres\n"
    "  vec4 ts;    // the source's fov: tan left, right, up, down\n"
    "  vec4 tt;    // the shown one's\n"
    "  vec4 m;     // the size drawn (x y), depth reads, layer + 2 when sharp\n"
    "  vec4 g;     // where the eye looks (x y, 0..1), the sharp reads' radius round it squared (in heights)\n"
    "} u;\n"
    "layout(set = 0, binding = 0) uniform sampler2DArray src;\n"
    "layout(set = 1, binding = 0) uniform sampler2DArray dep;\n"
    "layout(location = 0) out vec4 o;\n"
    "vec3 ray_at(vec2 p, vec4 t) { return vec3(mix(t.x, t.y, p.x), mix(t.z, t.w, p.y), -1.0); }\n"
    "vec2 pos_of(vec3 v, vec4 t) { vec2 a = v.xy / max(-v.z, 1e-6); return vec2((a.x - t.x) / (t.y - t.x), (t.z - a.y) / (t.z - t.w)); }\n"
    // (Catmull-Rom in five bilinear reads, the corners left out, kept within what is around the point: no halos)
    "vec4 sharp(vec2 p, float layer) {\n"
    "  vec2 n = vec2(textureSize(src, 0).xy), x = p * n, c = floor(x - 0.5) + 0.5, f = x - c;\n"
    "  vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
    "  vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f), w = w1 + w2;\n"
    "  vec2 a = (c - 1.0) / n, b = (c + w2 / w) / n, d = (c + 2.0) / n;\n"
    "  vec4 m = textureLod(src, vec3(b, layer), 0.0);\n"
    "  vec4 l = textureLod(src, vec3(a.x, b.y, layer), 0.0), r = textureLod(src, vec3(d.x, b.y, layer), 0.0);\n"
    "  vec4 t = textureLod(src, vec3(b.x, a.y, layer), 0.0), e = textureLod(src, vec3(b.x, d.y, layer), 0.0);\n"
    "  float kl = w0.x * w.y, kr = w3.x * w.y, kt = w.x * w0.y, ke = w.x * w3.y, km = w.x * w.y;\n"
    "  vec4 s = (l * kl + r * kr + t * kt + e * ke + m * km) / (kl + kr + kt + ke + km);\n"
    "  return clamp(s, min(m, min(min(l, r), min(t, e))), max(m, max(max(l, r), max(t, e))));\n"
    "}\n"
    "void main() {\n"
    "  bool fine = u.m.w > 1.5;\n"
    "  float layer = fine ? u.m.w - 2.0 : u.m.w;\n"
    "  vec2 p = gl_FragCoord.xy / u.m.xy, gd = (p - u.g.xy) * vec2(u.m.x / u.m.y, 1.0);\n"
    "  fine = fine && dot(gd, gd) < u.g.z;\n"
    "  vec3 r = ray_at(p, u.tt);\n"
    "  vec2 ps = pos_of(u.r[0].xyz * r.x + u.r[1].xyz * r.y + u.r[2].xyz * r.z, u.ts);\n"
    "  for (int i = 0; i < int(u.m.z); i++) {\n"
    "    vec4 v = vec4(ray_at(ps, u.ts), textureLod(dep, vec3(ps, layer), 0.0).r);\n"
    "    ps += p - pos_of(vec3(dot(u.r[0], v), dot(u.r[1], v), dot(u.r[2], v)), u.tt);\n"
    "  }\n"
    "  if (u.m.z < 0.0) { o = vec4(vec3(textureLod(dep, vec3(p, layer), 0.0).r * 0.5), 1.0); return; }\n"
    "  vec2 past = max(abs(ps - 0.5) - 0.5, vec2(0.0));\n"
    "  o = (fine ? sharp(ps, layer) : textureLod(src, vec3(ps, layer), 0.0)) * (1.0 - clamp(max(past.x, past.y) * 20.0, 0.0, 1.0));\n"
    "}\n";
typedef struct { float r[3][4], ts[4], tt[4], m[4], g[4]; } Push;

static VkShaderModule module(const char *src, int stage, const char *name) {
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(src, stage, name, &n);
    if (!spv) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n * 4, .pCode = spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(g_xr.vdev, &ci, NULL, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
    free(spv);
    return m;
}

static bool pass_make(VkFormat fmt) {
    VkDevice d = g_xr.vdev;
    L.vs = module(vs_src, STAGE_VERTEX, "late.vert"), L.fs = module(fs_src, STAGE_FRAGMENT, "late.frag");
    if (!L.vs || !L.fs) return false;
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    if (vkCreateSampler(d, &si, NULL, &L.smp) != VK_SUCCESS) return false;
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
    if (vkCreateDescriptorSetLayout(d, &li, NULL, &L.sl) != VK_SUCCESS) return false;
    enum { N = LATE_PAIRS + DEPTHS };
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, N};
    VkDescriptorPoolCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = N, .poolSizeCount = 1, .pPoolSizes = &ps};
    if (vkCreateDescriptorPool(d, &di, NULL, &L.dp) != VK_SUCCESS) return false;
    for (int i = 0; i < N; i++) {
        VkDescriptorSet *s = i < LATE_PAIRS ? &L.ds_eye[i] : &L.ds_z[i - LATE_PAIRS];
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = L.dp, .descriptorSetCount = 1, .pSetLayouts = &L.sl};
        if (vkAllocateDescriptorSets(d, &ai, s) != VK_SUCCESS) return false;
        VkDescriptorImageInfo ii = i < LATE_PAIRS ? (VkDescriptorImageInfo){L.smp, L.eye[i].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
                                                  : (VkDescriptorImageInfo){L.smp, L.z[i - LATE_PAIRS].view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = *s, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
        vkUpdateDescriptorSets(d, 1, &w, 0, NULL);
    }
    VkDescriptorSetLayout both[2] = {L.sl, L.sl};
    VkPushConstantRange pr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = both,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(d, &pi, NULL, &L.pl) != VK_SUCCESS) return false;
    VkPipelineShaderStageCreateInfo stage[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = L.vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = L.fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo bs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
    VkGraphicsPipelineCreateInfo gi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = stage,
                                       .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &bs, .pDynamicState = &dy, .layout = L.pl};
    if (vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, &gi, NULL, &L.p) != VK_SUCCESS) return false;
    VkCommandPoolCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = L.qfam};
    if (vkCreateCommandPool(d, &pc, NULL, &L.pool) != VK_SUCCESS) return false;
    for (int i = 0; i < SLOTS; i++) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = L.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkAllocateCommandBuffers(d, &ai, &L.slot[i].cb) != VK_SUCCESS || vkCreateFence(d, &fi, NULL, &L.slot[i].f) != VK_SUCCESS) return false;
    }
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(g_xr.vphys, &pp);
    if (pp.limits.timestampComputeAndGraphics) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 * SLOTS};
        if (vkCreateQueryPool(d, &qi, NULL, &L.qp) == VK_SUCCESS) L.ts_ms = pp.limits.timestampPeriod / 1e6;
    }
    return true;
}

// (the pairs' chains as the game's side sees them: no swapchain, one image)
static void own_chain(XrChain *c, const Shared *s, VkFormat fmt, uint32_t w, uint32_t h, uint32_t layers) {
    memset(c, 0, sizeof *c);
    c->fmt = fmt, c->view_fmt = fmt, c->w = w, c->h = h, c->count = 1, c->layers = layers;
    c->img[0] = s->gimg, c->view[0] = s->gview[0];
    if (layers > 1) c->eye_view[0][0] = s->gview[0], c->eye_view[0][1] = s->gview[1];
}

bool xr_late_images(VkFormat fmt, uint32_t w, uint32_t h, uint32_t hud_w, uint32_t hud_h) {
    L.w = w, L.h = h, L.zw = (w + 1) / 2, L.zh = (h + 1) / 2, L.hw = hud_w, L.hh = hud_h;
    const char *e = getenv("LARECOMP_XR_LATE_ITER");
    L.iter = e && atoi(e) > 0 ? atoi(e) > 8 ? 8 : atoi(e) : 2;
    e = getenv("LARECOMP_XR_LATE_SHARP");
    L.sharp = !e || atoi(e) != 0;
    L.round_ = (e = getenv("LARECOMP_XR_LATE_ROUND")) ? (float)atof(e) : 0;
    L.show = getenv("LARECOMP_XR_LATE_SHOW") && atoi(getenv("LARECOMP_XR_LATE_SHOW")) != 0;
    L.wait = getenv("LARECOMP_XR_LATE_WAIT") && atoi(getenv("LARECOMP_XR_LATE_WAIT")) != 0;
    for (int p = 0; p < LATE_PAIRS; p++) {
        if (!shared_make(&L.eye[p], "eyes'", fmt, EYE_USE, w, h, 2) || !shared_make(&L.hud[p], "HUD", fmt, HUD_USE, hud_w, hud_h, 1)) return false;
        own_chain(&g_xr.eyes[p][0], &L.eye[p], fmt, w, h, 2);
        own_chain(&g_xr.hud[p], &L.hud[p], fmt, hud_w, hud_h, 1);
    }
    for (int i = 0; i < DEPTHS; i++) if (!shared_make(&L.z[i], "depth", DEPTH_FMT, EYE_USE, L.zw, L.zh, 2)) return false;
    if (!pass_make(fmt)) { LOG("[late] the pass could not be made\n"); return false; }
    LOG("[late] eyes %ux%u, depth %ux%u, %d depth reads, %s\n", w, h, L.zw, L.zh, L.iter, L.sharp ? "sharp reads" : "bilinear reads");
    return true;
}

void xr_late_destroy(void) {
    if (!L.on) return;
    VkDevice d = g_xr.vdev;
    vkDeviceWaitIdle(d);
    vk_queue_lock();
    vkDeviceWaitIdle(L.gdev);  // (it draws into the images)
    vk_queue_unlock();
    xr_chain_destroy(&L.out[0]), xr_chain_destroy(&L.out[1]), xr_chain_destroy(&L.out_hud);
    for (int i = 0; i < SLOTS; i++) if (L.slot[i].f) vkDestroyFence(d, L.slot[i].f, NULL);
    if (L.pool) vkDestroyCommandPool(d, L.pool, NULL);
    if (L.qp) vkDestroyQueryPool(d, L.qp, NULL);
    if (L.p) vkDestroyPipeline(d, L.p, NULL);
    if (L.pl) vkDestroyPipelineLayout(d, L.pl, NULL);
    if (L.dp) vkDestroyDescriptorPool(d, L.dp, NULL);
    if (L.sl) vkDestroyDescriptorSetLayout(d, L.sl, NULL);
    if (L.smp) vkDestroySampler(d, L.smp, NULL);
    if (L.vs) vkDestroyShaderModule(d, L.vs, NULL);
    if (L.fs) vkDestroyShaderModule(d, L.fs, NULL);
    for (int p = 0; p < LATE_PAIRS; p++) {
        shared_free(&L.eye[p]), shared_free(&L.hud[p]);
        memset(&g_xr.eyes[p][0], 0, sizeof(XrChain)), memset(&g_xr.hud[p], 0, sizeof(XrChain));
    }
    for (int i = 0; i < DEPTHS; i++) shared_free(&L.z[i]);
}

void xr_late_destroy_device(void) {
    if (!L.on) return;
    vkDestroyDevice(g_xr.vdev, NULL);
    g_xr.vdev = VK_NULL_HANDLE, g_xr.queue = VK_NULL_HANDLE;
    L.on = false;
}

// ---- the game's side (runtime/nvn/vulkan/late.c; the presenting thread, between xr_set_begin and xr_set_submit)
bool xr_late_set_images(VkImage *eyes, VkImage *hud) {
    if (!L.on || !g_xr.in_set) return false;
    *eyes = L.eye[g_xr.building.pair].gimg, *hud = L.hud[g_xr.building.pair].gimg;
    return true;
}

// A set that shows new pictures (fresh) gets a depth image no other set has now; one that shows older ones again keeps
// the depth drawn with those. The images are three, for a set shown, one that waits and one being made
bool xr_late_depth(bool fresh, XrEyeTarget out[2]) {
    if (!L.on || !g_xr.in_set) return false;
    XrSet *s = &g_xr.building;
    s->depth = L.z_last;
    if (!fresh) return false;
    int used = 0, i = 0;
    pthread_mutex_lock(&g_xr.mu);
    if (g_xr.shown_any) used |= 1 << g_xr.shown.depth;
    for (int p = 0; p < g_xr.npending; p++) used |= 1 << g_xr.pending[p].depth;
    pthread_mutex_unlock(&g_xr.mu);
    while (i < DEPTHS && used >> (i + 1) & 1) i++;
    if (i == DEPTHS) return s->depth = 0, false;
    s->depth = L.z_last = i + 1;
    for (int e = 0; e < 2; e++) out[e] = (XrEyeTarget){L.z[i].gimg, L.z[i].gview[e], DEPTH_FMT, {L.zw, L.zh}, (uint32_t)e};
    return true;
}
void xr_late_no_depth(void) { L.z_last = 0, g_xr.building.depth = 0; }

// ---- each refresh (the XR thread)
static void slot_done(int i) {
    L.slot[i].busy = false;
    uint64_t v[2];
    if (!L.slot[i].timed || vkGetQueryPoolResults(g_xr.vdev, L.qp, 2 * (uint32_t)i, 2, sizeof v, v, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || v[1] < v[0]) return;
    double ms = (double)(v[1] - v[0]) * L.ts_ms;
    st.gpu_n++, st.gpu += ms, st.gpu_max = fmax(st.gpu_max, ms);
}
bool xr_late_idle(uint64_t ns) {
    uint64_t end = plat_now_ns() + ns;
    for (int i = 0; i < SLOTS; i++) {
        if (!L.slot[i].busy) continue;
        uint64_t now = plat_now_ns();
        if (vkWaitForFences(g_xr.vdev, 1, &L.slot[i].f, VK_TRUE, now < end ? end - now : 0) != VK_SUCCESS) return false;
        slot_done(i);
    }
    return true;
}

static void turn(const XrQuaternionf *q, float m[9]) {  // (rows: the space from the eye)
    float x = q->x, y = q->y, z = q->z, w = q->w;
    m[0] = 1 - 2 * (y * y + z * z), m[1] = 2 * (x * y - w * z), m[2] = 2 * (x * z + w * y);
    m[3] = 2 * (x * y + w * z), m[4] = 1 - 2 * (x * x + z * z), m[5] = 2 * (y * z - w * x);
    m[6] = 2 * (x * z - w * y), m[7] = 2 * (y * z + w * x), m[8] = 1 - 2 * (x * x + y * y);
}
static void fov_tan(const XrFovf *f, float t[4]) { t[0] = tanf(f->angleLeft), t[1] = tanf(f->angleRight), t[2] = tanf(f->angleUp), t[3] = tanf(f->angleDown); }

// The source eye's points into the eye they are shown to: p' = Rt^T (Rs p + ps - pt). deg / mm: how far apart they are
static void push_of(const XrView *from, const XrView *to, Push *u, float *deg, float *mm) {
    float s[9], t[9], d[3] = {from->pose.position.x - to->pose.position.x, from->pose.position.y - to->pose.position.y, from->pose.position.z - to->pose.position.z};
    turn(&from->pose.orientation, s), turn(&to->pose.orientation, t);
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) u->r[r][c] = t[r] * s[c] + t[3 + r] * s[3 + c] + t[6 + r] * s[6 + c];
        u->r[r][3] = t[r] * d[0] + t[3 + r] * d[1] + t[6 + r] * d[2];
    }
    fov_tan(&from->fov, u->ts), fov_tan(&to->fov, u->tt);
    float x = u->r[2][1] - u->r[1][2], y = u->r[0][2] - u->r[2][0], z = u->r[1][0] - u->r[0][1];
    *deg = 57.29578f * atan2f(0.5f * sqrtf(x * x + y * y + z * z), 0.5f * (u->r[0][0] + u->r[1][1] + u->r[2][2] - 1));
    *mm = 1000 * sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
}

// Where the eye looks in the picture being drawn: past it the picture itself was drawn coarser (foveation.c), so plain reads
// do. No gaze: sharp everywhere.
static void gaze_of(const XrView *v, XrSpace space, XrTime at, Push *u) {
    float g[3], t[9];
    u->g[0] = u->g[1] = 0.5f, u->g[2] = 100, u->g[3] = 0;
    static float mock[2];
    static int mocked = -1;  // (foveation.c's LARECOMP_VR_GAZE_MOCK=tx,ty)
    if (mocked < 0) mocked = getenv("LARECOMP_VR_GAZE_MOCK") && sscanf(getenv("LARECOMP_VR_GAZE_MOCK"), "%f,%f", &mock[0], &mock[1]) == 2;
    if (!(L.round_ > 0)) return;
    turn(&v->pose.orientation, t);
    if (mocked) for (int r = 0; r < 3; r++) g[r] = t[3 * r] * mock[0] + t[3 * r + 1] * mock[1] - t[3 * r + 2];
    else if (!g_xr.has_gaze || !xr_input_gaze(space, at, g)) return;
    float x = t[0] * g[0] + t[3] * g[1] + t[6] * g[2], y = t[1] * g[0] + t[4] * g[1] + t[7] * g[2], z = t[2] * g[0] + t[5] * g[1] + t[8] * g[2];
    if (z > -0.1f) return;
    u->g[0] = (x / -z - u->tt[0]) / (u->tt[1] - u->tt[0]), u->g[1] = (u->tt[2] - y / -z) / (u->tt[2] - u->tt[3]), u->g[2] = L.round_ * L.round_;
}

static void barrier(VkCommandBuffer cb, VkImage img, uint32_t layers, VkImageLayout from, VkImageLayout to, bool taken) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = taken ? 0 : VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = taken ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = taken ? L.qfam : VK_QUEUE_FAMILY_IGNORED, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

bool xr_late_draw(const XrSet *s, bool eyes, XrTime t, XrView at[2], XrSpace *space) {
    uint64_t t0 = plat_now_ns();
    bool hud = s->serial != L.hud_serial;
    int k = (int)(L.next % SLOTS);
    if (!hud && !eyes) goto last;
    if (L.slot[k].busy) {  // (three refreshes ago's: done long since, or the GPU hangs)
        if (vkWaitForFences(g_xr.vdev, 1, &L.slot[k].f, VK_TRUE, 2000000) != VK_SUCCESS) { st.stuck++; goto last; }
        slot_done(k);
    }
    for (int i = 0; i < SLOTS; i++) if (L.slot[i].busy && vkGetFenceStatus(g_xr.vdev, L.slot[i].f) == VK_SUCCESS) slot_done(i);
    if (eyes && L.slot[(L.next + SLOTS - 1) % SLOTS].busy) st.slow++;  // (the refresh before's is still being drawn)
    // the images first: waiting for one takes time the head's pose would be older by
    uint32_t ie[2] = {0, 0}, ih = 0;
    int ne = L.out[0].layers > 1 ? 1 : 2, got = 0;
    if (eyes) while (got < ne && xr_chain_acquire(&L.out[got], &ie[got])) got++;
    bool got_hud = hud && xr_chain_acquire(&L.out_hud, &ih);
    if (eyes && got < ne) st.fail++, eyes = false;
    VkCommandBuffer cb = L.slot[k].cb;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    L.slot[k].timed = L.ts_ms > 0 && eyes;
    if (L.slot[k].timed) vkCmdResetQueryPool(cb, L.qp, 2 * (uint32_t)k, 2), vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, L.qp, 2 * (uint32_t)k);
    if (got_hud) {
        barrier(cb, L.hud[s->pair].img, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, true);
        barrier(cb, L.out_hud.img[ih], 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false);
        VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {L.hw, L.hh, 1}};
        vkCmdCopyImage(cb, L.hud[s->pair].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, L.out_hud.img[ih], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        barrier(cb, L.out_hud.img[ih], 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false);
        L.hud_serial = s->serial, st.huds++;
    }
    if (eyes) {
        if (s->serial != L.eye_serial) {
            barrier(cb, L.eye[s->pair].img, 2, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true);
            if (s->depth) barrier(cb, L.z[s->depth - 1].img, 2, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, true);
            L.eye_serial = s->serial;
        }
        int mode = xr_late_mode();
        XrView now[2];
        if (mode == XR_REPROJ_OFF || !xr_locate_in(t, s->space, now)) now[0] = s->views[0], now[1] = s->views[1], st.still++;
        for (int i = 0; i < ne; i++) barrier(cb, L.out[i].img[ie[i]], L.out[i].layers, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, L.p);
        VkDescriptorSet ds[2] = {L.ds_eye[s->pair], L.ds_z[s->depth ? s->depth - 1 : 0]};
        // (no depth: nothing reads it, but its set has to name an image in its layout; the first picture has drawn one by then
        // or the read count is 0)
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, L.pl, 0, 2, ds, 0, NULL);
        VkViewport vp = {0, 0, (float)L.w, (float)L.h, 0, 1};
        VkRect2D sc = {{0, 0}, {L.w, L.h}};
        vkCmdSetViewport(cb, 0, 1, &vp), vkCmdSetScissor(cb, 0, 1, &sc);
        float deg = 0, mm = 0;
        for (int e = 0; e < 2; e++) {
            Push u;
            push_of(&s->views[e], &now[e], &u, &deg, &mm);
            gaze_of(&now[e], s->space, t, &u);
            u.m[0] = (float)L.w, u.m[1] = (float)L.h, u.m[2] = s->depth && mode >= XR_REPROJ_POS ? (float)L.iter : 0, u.m[2] = L.show ? -1 : u.m[2], u.m[3] = (float)(e + (L.sharp ? 2 : 0));
            VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = ne == 1 ? L.out[0].eye_view[ie[0]][e] : L.out[e].view[ie[e]],
                                            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = sc, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
            vkCmdBeginRendering(cb, &ri);
            vkCmdPushConstants(cb, L.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof u, &u);
            vkCmdDraw(cb, 3, 1, 0, 0);
            vkCmdEndRendering(cb);
        }
        for (int i = 0; i < ne; i++) barrier(cb, L.out[i].img[ie[i]], L.out[i].layers, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false);
        L.at[0] = now[0], L.at[1] = now[1], L.space = s->space, L.have = true;
        st.flat += !s->depth;
        st.drawn++, st.deg += deg, st.mm += mm, st.deg_max = fmax(st.deg_max, deg), st.mm_max = fmax(st.mm_max, mm);
    }
    if (L.slot[k].timed) vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, L.qp, 2 * (uint32_t)k + 1);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    vkResetFences(g_xr.vdev, 1, &L.slot[k].f);
    xr_queue_lock();
    uint64_t t1 = plat_now_ns();
    VkResult r = vkQueueSubmit(g_xr.queue, 1, &si, L.slot[k].f);
    xr_queue_unlock();
    if (r == VK_SUCCESS) L.slot[k].busy = true, L.next++;
    else st.fail++;
    if (L.wait && r == VK_SUCCESS && eyes && vkWaitForFences(g_xr.vdev, 1, &L.slot[k].f, VK_TRUE, 50000000) == VK_SUCCESS) {
        double ms = (double)(plat_now_ns() - t1) / 1e6;
        st.wait_n++, st.wait += ms, st.wait_max = fmax(st.wait_max, ms);
    }
    for (int i = 0; i < got; i++) xr_chain_release(&L.out[i]);
    if (got_hud) xr_chain_release(&L.out_hud);
    double ms = (double)(plat_now_ns() - t0) / 1e6;
    st.cpu += ms, st.cpu_max = fmax(st.cpu_max, ms);
last:
    if (!L.have) return false;
    at[0] = L.at[0], at[1] = L.at[1], *space = L.space;
    return true;
}

void xr_late_log(void) {
    if (!L.on || !(st.drawn + st.stuck + st.fail)) return;
    double n = st.drawn ? (double)st.drawn : 1;
    char w[96] = "";
    if (st.wait_n) snprintf(w, sizeof w, "; done %.2f ms after its submission, at most %.2f", st.wait / st.wait_n, st.wait_max);
    LOG("[late] %llu refreshes with the picture moved to the head (%llu as it was, %llu without a depth): by %.2f degrees and %.1f mm on average, at most %.2f and %.1f; GPU %.2f ms, at most %.2f; "
        "the XR thread %.2f ms, at most %.2f; %llu still being drawn a refresh later, %llu waited for in vain, %llu failed; %llu HUDs%s\n",
        (unsigned long long)st.drawn, (unsigned long long)st.still, (unsigned long long)st.flat, st.deg / n, st.mm / n, st.deg_max, st.mm_max, st.gpu_n ? st.gpu / st.gpu_n : -1.0, st.gpu_max,
        st.cpu / n, st.cpu_max, (unsigned long long)st.slow, (unsigned long long)st.stuck, (unsigned long long)st.fail, (unsigned long long)st.huds, w);
    memset(&st, 0, sizeof st);
}
#endif
