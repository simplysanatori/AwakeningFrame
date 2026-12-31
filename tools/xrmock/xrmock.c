// A mock OpenXR runtime for testing a Vulkan OpenXR app (the frame loop,
// swapchains, layers, pacing) without a headset.  Loaded by the OpenXR loader
// through XR_RUNTIME_JSON (runtime.json from build.sh), in the app's process.
// The Vulkan instance and device are made through it with the app's own
// loader (XR_KHR_vulkan_enable2, up to Vulkan 1.3 by default), so validation
// layers and Turnip apply as on the Frame.  Never touches SteamVR.
//
// What it models: a session lifecycle (IDLE, READY, SYNCHRONIZED, VISIBLE,
// FOCUSED, STOPPING, EXITING), LOCAL / LOCAL_FLOOR / VIEW / STAGE reference
// spaces and action spaces, two views from one scripted head pose, a frame
// clock (xrWaitFrame paced at MOCK_XR_HZ), colour and depth swapchains made
// of VkImages on the app's device, projection and quad layers, depth info.
// It checks the call discipline where an app can get it wrong and keeps a
// deterministic call trace plus a separate timing file.  It can dump the
// images the app submitted to PNG.
//
// Environment (all optional):
//   MOCK_XR_TRACE=<file>     call trace (no times, so two runs can be diffed;
//                            tools/xrmock/trace-compare.sh)
//   MOCK_XR_TIMING=<file>    one CSV line per frame (header lists the columns)
//   MOCK_XR_SECONDS=<s>      session length before STOPPING is sent (20; 0 = until the app quits)
//   MOCK_XR_FRAMES=<n>       or stop after n frames (0 = off)
//   MOCK_XR_HZ=<hz>          display refresh, 120 default (90, 72 ...); xrEnumerateDisplayRefreshRatesFB offers 72/90/120
//                            <hz>,<hz>@<s>,...: then each rate from that many seconds into the session (the period
//                            only, no event: SteamVR's switch 90 -> 120 on the Frame reported 144 Hz periods for 2.5 s)
//   MOCK_XR_PERIOD_BLIP=n:ms every nth xrWaitFrame reports predictedDisplayPeriod = ms (one-frame blips, as SteamVR at 120 Hz)
//   MOCK_XR_PIPELINE=<n>     refreshes from xrWaitFrame's return to the predicted display time (2)
//   MOCK_XR_DEADLINE_MS=<ms> an xrEndFrame later than this before the display time counts as late (period / 2)
//   MOCK_XR_SKIP=0           a frame loop that falls behind loses refreshes (the wait grid jumps), as on a headset; 0 makes it catch up instead (on by default)
//   MOCK_XR_WAIT_STALL=ms:from[:every[:until]]  xrWaitFrame blocks for ms once, `from` seconds in, then every `every`
//                            seconds until `until` (a compositor that stalls: the refreshes meanwhile are lost)
//   MOCK_XR_QUEUE_STALL=ms:from[:every[:until]]  the same, but the app's Vulkan queue does nothing for ms from that
//                            refresh's xrEndFrame on (the GPU taken by others): xrWaitFrame keeps its pace
//   MOCK_XR_EYE_SIZE=WxH     recommended per-eye size (1680x1760, the Frame's default at 120 Hz); max is 4096x4096
//   MOCK_XR_IPD=<m>          eye separation (0.064)
//   MOCK_XR_FOV=l,r,u,d      per-eye fov in degrees (-48,48,48,-48)
//   MOCK_XR_FOV_RIGHT=l,r,u,d the right eye's own fov (default: MOCK_XR_FOV; "mirror": MOCK_XR_FOV mirrored, -r,-l,u,d,
//                            as a headset whose eyes see further outward than inward)
//   MOCK_XR_FOV_FLIP=<tan>   each eye's fov shifted sideways and up by this (in tangents), the other way at every other
//                            display time: SteamVR on the Frame flips between two shapes, +-0.0445, for minutes at a time
//   MOCK_XR_CANT=<deg>       each eye's view turned outward by this (canted displays; 0)
//   MOCK_XR_POSE=<spec>      head pose in STAGE: sway (default: yaw +-17 deg at 0.5 Hz, 1.6 m up) |
//                            static[:x,y,z,yaw[,pitch[,roll]]] (metres, degrees) | file:<path>
//                            (lines "t x y z yaw pitch roll [gaze_yaw gaze_pitch]", t in seconds from xrBeginSession,
//                            linear, held at the ends; the gaze columns, relative to the head, are what MOCK_XR_GAZE=file
//                            plays; the game's LARECOMP_XR_POSE_LOG writes this format, tools/xrmock/headpose.py makes it)
//   MOCK_XR_SHOT=<spec>      write the submitted images to PNG for these frames (1-based, as in the trace):
//                            "30", "10,20", "5-8", "every:60", "all"; a frame without a projection layer (the app's
//                            LARECOMP_XR_BFI dark refresh) is written again from the next frame with one, under that number
//                            (a dumped frame stalls the loop for ~0.5 s per image: copy and PNG on the CPU)
//   MOCK_XR_SHOT_VIEW=1      with MOCK_XR_SHOT: also f<frame>_view.png, what the left eye sees (half size): its projection
//                            image with the quad layers over it in order, each where its pose puts it (nearest sample)
//   MOCK_XR_SHOT_DIR=<dir>   where (default .): f<frame>_proj<layer>_eye<0|1>.png, f<frame>_quad<layer>.png
//   MOCK_XR_SHOT_REQ=<file>  a shot the app asks for: when <file> exists (its first line a path prefix), the projection
//                            layer's eye images of the MOCK_XR_SHOT_REQ_DELAY'th frame ended after it (4; the first with a
//                            projection layer from there) are written to
//                            <prefix>_eye<0|1>.png and the file is removed (the game's LARECOMP_STEREO_DUMP_XR: the eye
//                            images as the headset gets them, Table Edge applied, at its own dump frames)
//   MOCK_XR_SHIFT=<file>     per refresh, the projection layer's pose against the head's at the display time; per new
//                            eye image, its content's shift against a reference image, measured without stalling the
//                            loop (tools/xrmock/shift-report.py, step-report.py); per ended frame an "end" line with its
//                            projection and quad layer counts, a refresh without a projection layer too (bfi-report.py)
//   MOCK_XR_SHIFT_PROBE=0    the poses only, no image copied or measured: measuring takes the frame loop 8 to 11 ms a
//                            refresh with eyes of 3036x3036 (a PC headset's), which then runs at 60 instead of 120
//   MOCK_XR_SHIFT_REF=<s>    the reference image: each eye's first image this many seconds in (30)
//   MOCK_XR_SHIFT_DUMP=<dir> also write the probed images (the centre 2/3, luma, half size) as PGM, for the
//   MOCK_XR_SHIFT_DUMP_AT=a,b  display times a to b seconds (tools/xrmock/reproj-report.py: per refresh, the content
//                            shown against the head at its display time)
//   MOCK_XR_PREDICT=extrap[,ms]  xrLocateViews for a time ahead returns the head's pose at the call carried on at the
//                            velocity of the last ms (10) of the script, as a runtime predicts, instead of the script's
//                            own pose then (an oracle a predicting app cannot have)
//   MOCK_XR_FLICK=<dir>      every new eye image whole, reduced on the GPU, as PGM luma with an index of the poses it was
//                            submitted with, without stalling the loop (tools/flicker.py); MOCK_XR_FLICK_AT=a,b display times
//                            a to b s (all), MOCK_XR_FLICK_SHIFT=n reduced by 2^n (2: a quarter), MOCK_XR_FLICK_EYES=0|1|both,
//                            MOCK_XR_FLICK_BG=<luma>: the image over a background of that luma by its alpha (a layer blended
//                            over the room: Table Edge Passthrough's alpha shows)
//   MOCK_XR_COMPOSITOR=lead[,from]  (MOCK_XR_COMPOSITOR_PRIO=realtime|high|medium|none: its priority) a compositor's GPU job (two eye-sized blits) on its own high-priority device, lead
//                            ms before each vsync; the summary gives its latency and the refreshes it would have missed,
//                            counted from `from` seconds on (MOCK_XR_COMPOSITOR_LOG=<file>: one line per refresh)
//   MOCK_XR_VK_MAX=1.3       highest Vulkan version offered (1.2 is what SteamVR offers; the instance is refused above it)
//   MOCK_XR_BUSY_MS=<ms>     at each release wait for the app's queue to go idle; longer than this is an error
//                            (the app released an image whose GPU work was unfinished).  Off unless set.
//   MOCK_XR_AIM=<spec>       point a controller: "t0-t1:right|left:x,y,z;..." from t0 to t1 s after xrBeginSession that hand's
//                            action spaces (aim, grip) turn so their -z points at STAGE point x,y,z (else straight ahead)
//   MOCK_XR_GAZE=yaw,pitch[,ay,ap,hz[,jitter]]  the eye gaze (XR_EXT_eye_gaze_interaction's pose action space) relative to
//                            the head, degrees: yaw / pitch, plus a Lissajous path of amplitudes ay / ap (hz in yaw, 0.7 hz in
//                            pitch) and a fixation jitter of +-jitter degrees, new every 1/240 s (else the gaze is a hand pose)
//                            | file (the gaze columns of the MOCK_XR_POSE file) | file:<path> (those of another pose file)
//   MOCK_XR_EXTENSIONS=a,b   replace the extension list offered (a plain PC runtime with Touch controllers:
//                            XR_KHR_vulkan_enable2,XR_KHR_convert_timespec_time - no Frame profile, no eye gaze)
//   MOCK_XR_PROFILE=<p>[,<s>:<p>]  the controller profile in use, frame or touch (default: the Frame's when the app
//                            suggested it, else Touch), named by xrGetCurrentInteractionProfile and an
//                            INTERACTION_PROFILE_CHANGED event once the session is focused; ",<s>:<p>" switches at s seconds.
//                            Inputs (MOCK_XR_INPUT) reach an action only through a binding of the profile in use
//   MOCK_XR_NO_LOCAL_FLOOR=1 refuse LOCAL_FLOOR spaces
//   MOCK_XR_MAX_SWAPCHAINS=<n>  swapchains there can be at a time (16, what SteamVR on the Frame allowed; 0: no limit).
//                            The next xrCreateSwapchain returns XR_ERROR_LIMIT_REACHED until one is destroyed
//   MOCK_XR_NO_ARRAYS=1      refuse swapchains with more than one array layer
//
// Checks (ERROR lines in the trace and stderr, counted in the summary printed
// at xrEndSession): call order of xrWaitFrame / xrBeginFrame / xrEndFrame and
// of swapchain acquire / wait / release; swapchain mips (SteamVR on the Frame
// allocates level 0 only); layers: the swapchain exists, its image was
// released (not still acquired) and not never rendered, the rect fits, fov and
// pose are sane, both eyes come from one xrLocateViews; Vulkan handles made by
// the runtime; the Vulkan version.
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>

#include "xrmock_vk.h"
#include "xrmock_png.h"

static FILE *gTrace, *gTiming, *gShift;
static int gFrame = 0;  // xrWaitFrame calls so far (the frame number in the trace)
static int gErrors = 0, gWarns = 0;

void xrmock_trace(const char* fmt, ...) {
    if (!gTrace) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(gTrace, "f%d ", gFrame);
    vfprintf(gTrace, fmt, ap);
    fputc('\n', gTrace);
    va_end(ap);
    fflush(gTrace);
}
void xrmock_error(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gErrors++;
    xrmock_trace("ERROR %s", buf);
    fprintf(stderr, "xrmock: ERROR f%d %s\n", gFrame, buf);
}
static void warnf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gWarns++;
    xrmock_trace("WARN %s", buf);
}
#define trace xrmock_trace

static int64_t nowNs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}
static int64_t gT0 = 0, gPeriod = 8333333, gEndAt = 0;
static double msSince(int64_t t) { return (double)(t - gT0) / 1e6; }

// ---- pose maths -----------------------------------------------------------
typedef struct { float x, y, z, w; } Q;
typedef struct { Q q; XrVector3f p; } Pose;
static Q qmul(Q a, Q b) {
    return (Q){a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
               a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
static Q qconj(Q a) { return (Q){-a.x, -a.y, -a.z, a.w}; }
static XrVector3f qrot(Q q, XrVector3f v) {
    Q r = qmul(qmul(q, (Q){v.x, v.y, v.z, 0}), qconj(q));
    return (XrVector3f){r.x, r.y, r.z};
}
static Pose pcompose(Pose a, Pose b) {
    XrVector3f t = qrot(a.q, b.p);
    return (Pose){qmul(a.q, b.q), {a.p.x + t.x, a.p.y + t.y, a.p.z + t.z}};
}
static Pose pinv(Pose a) {
    Q c = qconj(a.q);
    XrVector3f t = qrot(c, a.p);
    return (Pose){c, {-t.x, -t.y, -t.z}};
}
static Q qeuler(float yaw, float pitch, float roll) {  // yaw about Y, pitch about X, roll about Z
    Q y = {0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f)}, x = {sinf(pitch * 0.5f), 0, 0, cosf(pitch * 0.5f)}, z = {0, 0, sinf(roll * 0.5f), cosf(roll * 0.5f)};
    return qmul(qmul(y, x), z);
}
static XrPosef toXr(Pose p) { return (XrPosef){{p.q.x, p.q.y, p.q.z, p.q.w}, p.p}; }
static Pose fromXr(XrPosef p) { return (Pose){{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}, p.position}; }

// ---- head pose script -----------------------------------------------------
typedef struct { double t; float v[6]; } Key;  // x y z yaw pitch roll (radians)
static Key* gKeys;
static int gKeyCount = 0, gKeyCap = 0, gPoseMode = 0;  // 0 sway, 1 static/script
// the gaze columns of a pose file (yaw, pitch relative to the head, radians; MOCK_XR_GAZE=file)
typedef struct { double t; float yaw, pitch; } GazeKey;
static GazeKey* gGazeKeys;
static int gGazeKeyCount = 0, gGazeKeyCap = 0;
#define D2R 0.017453292519943295f

// the last key at or before t (keys sorted by t; a recording has thousands of lines, so no linear walk per call)
static int keyBefore(const void* keys, size_t stride, int n, double t) {
    int lo = 0, hi = n - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (*(const double*)((const char*)keys + (size_t)mid * stride) <= t) lo = mid;
        else hi = mid - 1;
    }
    return lo;
}
static Pose headPoseAt(double t) {  // in STAGE
    float v[6] = {0, 1.6f, 0, 0, 0, 0};
    if (gPoseMode == 0) {
        v[3] = (float)(0.3 * sin(t * 2.0 * 3.14159265358979 * 0.5));
    } else if (gKeyCount == 1 || t <= gKeys[0].t) {
        memcpy(v, gKeys[0].v, sizeof(v));
    } else if (t >= gKeys[gKeyCount - 1].t) {
        memcpy(v, gKeys[gKeyCount - 1].v, sizeof(v));
    } else {
        int k = keyBefore(gKeys, sizeof(Key), gKeyCount, t);
        if (k > gKeyCount - 2) k = gKeyCount - 2;
        double f = (t - gKeys[k].t) / (gKeys[k + 1].t - gKeys[k].t);
        for (int i = 0; i < 6; i++) v[i] = (float)(gKeys[k].v[i] + f * (gKeys[k + 1].v[i] - gKeys[k].v[i]));
    }
    return (Pose){qeuler(v[3], v[4], v[5]), {v[0], v[1], v[2]}};
}
// MOCK_XR_GAZE=file: the gaze at t from the file's gaze columns (linear, held at the ends); 0 when there are none
static int gazeFileAt(double t, float* yaw, float* pitch) {
    if (!gGazeKeyCount) return 0;
    const GazeKey* g = gGazeKeys;
    int n = gGazeKeyCount;
    if (n == 1 || t <= g[0].t) { *yaw = g[0].yaw, *pitch = g[0].pitch; return 1; }
    if (t >= g[n - 1].t) { *yaw = g[n - 1].yaw, *pitch = g[n - 1].pitch; return 1; }
    int k = keyBefore(g, sizeof(GazeKey), n, t);
    if (k > n - 2) k = n - 2;
    float f = (float)((t - g[k].t) / (g[k + 1].t - g[k].t));
    *yaw = g[k].yaw + f * (g[k + 1].yaw - g[k].yaw), *pitch = g[k].pitch + f * (g[k + 1].pitch - g[k].pitch);
    return 1;
}
// Reads a pose file: lines "t x y z yaw pitch roll [gaze_yaw gaze_pitch]" (seconds, metres, degrees; '#' comments).
// head: the head keys (else only the gaze columns are taken). The gaze columns are optional; "nan" there is no gaze.
static int readPoseFile(const char* path, int head) {
    FILE* f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "xrmock: cannot read pose script %s\n", path);
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#') continue;
        Key k;
        float gy, gp;
        int n = sscanf(line, "%lf %f %f %f %f %f %f %f %f", &k.t, &k.v[0], &k.v[1], &k.v[2], &k.v[3], &k.v[4], &k.v[5], &gy, &gp);
        if (n < 7) continue;
        if (head) {
            for (int i = 3; i < 6; i++) k.v[i] *= D2R;
            if (gKeyCount == gKeyCap) gKeyCap = gKeyCap ? gKeyCap * 2 : 4096, gKeys = (Key*)realloc(gKeys, sizeof(Key) * (size_t)gKeyCap);
            gKeys[gKeyCount++] = k;
        }
        if (n == 9 && gy == gy && gp == gp) {  // (NaN: no gaze on that line)
            if (gGazeKeyCount == gGazeKeyCap)
                gGazeKeyCap = gGazeKeyCap ? gGazeKeyCap * 2 : 4096, gGazeKeys = (GazeKey*)realloc(gGazeKeys, sizeof(GazeKey) * (size_t)gGazeKeyCap);
            gGazeKeys[gGazeKeyCount++] = (GazeKey){k.t, gy * D2R, gp * D2R};
        }
    }
    fclose(f);
    return 0;
}
static void loadPose(const char* spec) {
    if (!spec || !*spec || !strcmp(spec, "sway")) return;
    gPoseMode = 1;
    gKeyCap = 4096, gKeys = (Key*)calloc((size_t)gKeyCap, sizeof(Key));
    gKeys[0] = (Key){0, {0, 1.6f, 0, 0, 0, 0}};
    gKeyCount = 1;
    if (!strncmp(spec, "static", 6)) {
        if (spec[6] == ':') {
            float a[6] = {0, 1.6f, 0, 0, 0, 0};
            sscanf(spec + 7, "%f,%f,%f,%f,%f,%f", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]);
            for (int i = 3; i < 6; i++) a[i] *= D2R;
            memcpy(gKeys[0].v, a, sizeof(a));
        }
    } else if (!strncmp(spec, "file:", 5)) {
        gKeyCount = 0;
        readPoseFile(spec + 5, 1);
        if (!gKeyCount) gKeyCount = 1;
    }
}

// ---- configuration --------------------------------------------------------
static int gEyeW = 1680, gEyeH = 1760;
static float gIpd = 0.064f;
static XrFovf gFov = {-0.8377f, 0.8377f, 0.8377f, -0.8377f}, gFovR = {-0.8377f, 0.8377f, 0.8377f, -0.8377f};
static float gCant = 0;  // radians, outward
static int gPipeline = 2;
static double gDeadlineMs = -1;
static int gMaxFrames = 0;
static const char* gShotDir = ".";
static char gShotSpec[256] = "";
static const char* gShotReq;     // MOCK_XR_SHOT_REQ
static char gShotReqPath[400];   // (the asked shot's prefix, while it waits)
static int gShotReqWait = -1;    // (frames still to end before it is taken; -1: none asked)
static int gShotCarry;           // (MOCK_XR_SHOT: a frame without a projection layer, a dark one: the next frame's too)

static int shotWanted(int frame) {
    if (!gShotSpec[0]) return 0;
    if (!strcmp(gShotSpec, "all")) return 1;
    if (!strncmp(gShotSpec, "every:", 6)) {
        int k = atoi(gShotSpec + 6);
        return k > 0 && frame % k == 0;
    }
    char copy[256];
    strcpy(copy, gShotSpec);
    for (char* tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
        int a, b;
        if (sscanf(tok, "%d-%d", &a, &b) == 2) {
            if (frame >= a && frame <= b) return 1;
        } else if (atoi(tok) == frame) {
            return 1;
        }
    }
    return 0;
}

// ---- instance and handles -------------------------------------------------
static char gExtNames[64][XR_MAX_EXTENSION_NAME_SIZE];
static int gExtCount = 0;
static int gInstanceMade = 0, gSessionMade = 0, gSessionRunning = 0, gSessionState = 0;
static XrPath gPaths[512];
static char gPathStr[512][128];
static int gPathCount = 0;
static int gEventQueue[16], gEventCount = 0;
static int gQuitSent = 0, gSummaryDone = 0;

#define EV_PROFILE (-1)  // (the queue's entry for INTERACTION_PROFILE_CHANGED; the rest are session states)
static void pushState(int s) {
    if (gEventCount < 16) gEventQueue[gEventCount++] = s;
}

static XrResult XRAPI_CALL mEnumExt(const char* layer, uint32_t cap, uint32_t* count, XrExtensionProperties* props) {
    (void)layer;
    *count = (uint32_t)gExtCount;
    if (cap == 0) return XR_SUCCESS;
    if (cap < (uint32_t)gExtCount) return XR_ERROR_SIZE_INSUFFICIENT;
    for (int i = 0; i < gExtCount; i++) {
        memset(props[i].extensionName, 0, sizeof(props[i].extensionName));
        strcpy(props[i].extensionName, gExtNames[i]);
        props[i].extensionVersion = 1;
    }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mCreateInstance(const XrInstanceCreateInfo* ci, XrInstance* out) {
    char line[2048] = "";
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        if (strlen(line) + 80 < sizeof(line)) {
            strcat(line, " ");
            strcat(line, ci->enabledExtensionNames[i]);
        }
        int found = 0;
        for (int k = 0; k < gExtCount; k++) found |= !strcmp(gExtNames[k], ci->enabledExtensionNames[i]);
        if (!found) {
            xrmock_error("extension %s not offered by the runtime", ci->enabledExtensionNames[i]);
            return XR_ERROR_EXTENSION_NOT_PRESENT;
        }
    }
    trace("createInstance extensions:%s", line);
    gInstanceMade = 1;
    *out = (XrInstance)(uintptr_t)1;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mDestroyInstance(XrInstance i) { (void)i; return XR_SUCCESS; }
static XrResult XRAPI_CALL mResultToString(XrInstance i, XrResult r, char buf[XR_MAX_RESULT_STRING_SIZE]) {
    (void)i;
    snprintf(buf, XR_MAX_RESULT_STRING_SIZE, "XrResult_%d", (int)r);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mGetInstanceProps(XrInstance i, XrInstanceProperties* p) {
    (void)i;
    p->runtimeVersion = XR_MAKE_VERSION(0, 2, 0);
    strcpy(p->runtimeName, "xrmock");
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mGetSystem(XrInstance i, const XrSystemGetInfo* gi, XrSystemId* id) {
    (void)i;
    if (gi->formFactor != XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY) return XR_ERROR_FORM_FACTOR_UNSUPPORTED;
    *id = 1;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mGetSystemProps(XrInstance i, XrSystemId s, XrSystemProperties* p) {
    (void)i;
    (void)s;
    p->vendorId = 0x1234;
    strcpy(p->systemName, "xrmock headset");
    p->systemId = 1;
    p->graphicsProperties.maxSwapchainImageWidth = 4096;
    p->graphicsProperties.maxSwapchainImageHeight = 4096;
    p->graphicsProperties.maxLayerCount = 16;
    p->trackingProperties.orientationTracking = XR_TRUE;
    p->trackingProperties.positionTracking = XR_TRUE;
    for (XrBaseOutStructure* n = (XrBaseOutStructure*)p->next; n; n = n->next) {
        if (n->type == XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT) ((XrSystemEyeGazeInteractionPropertiesEXT*)n)->supportsEyeGazeInteraction = XR_TRUE;
    }
    return XR_SUCCESS;
}

// ---- spaces ---------------------------------------------------------------
typedef struct { int used, kind; Pose offset; int hand; } Space;  // kind: reference type, or -1 action (hand 2: the eye gaze)
static Space gSpaces[256];
static int gSpaceCount = 0;
static Pose gLocalOrigin, gLocalFloorOrigin;
static int gGazeOn = -1;  // MOCK_XR_GAZE (gazeRel)
static float gGaze[6];
static int actionIsGaze(XrAction a);
typedef struct { double t0, t1; int hand; XrVector3f at; } AimKey;  // MOCK_XR_AIM
static AimKey gAim[32];
static int gAimCount = -1;
static Q aimAt(int hand, XrVector3f from, double t) {
    if (gAimCount < 0) {
        gAimCount = 0;
        const char* e = getenv("MOCK_XR_AIM");
        for (const char* p = e; p && *p && gAimCount < 32; p = strchr(p, ';') ? strchr(p, ';') + 1 : NULL) {
            AimKey k;
            char h[8] = "";
            if (sscanf(p, "%lf-%lf:%7[a-z]:%f,%f,%f", &k.t0, &k.t1, h, &k.at.x, &k.at.y, &k.at.z) == 6) {
                k.hand = strcmp(h, "left") != 0;
                gAim[gAimCount++] = k;
            } else fprintf(stderr, "xrmock: MOCK_XR_AIM: cannot read '%s'\n", p);
        }
    }
    for (int i = 0; i < gAimCount; i++)
        if (gAim[i].hand == hand && t >= gAim[i].t0 && t < gAim[i].t1) {
            float dx = gAim[i].at.x - from.x, dy = gAim[i].at.y - from.y, dz = gAim[i].at.z - from.z;
            return qeuler(atan2f(-dx, -dz), atan2f(dy, sqrtf(dx * dx + dz * dz)), 0);
        }
    return (Q){0, 0, 0, 1};
}

static XrResult XRAPI_CALL mEnumRefSpaces(XrSession s, uint32_t cap, uint32_t* count, XrReferenceSpaceType* t) {
    (void)s;
    XrReferenceSpaceType all[4] = {XR_REFERENCE_SPACE_TYPE_VIEW, XR_REFERENCE_SPACE_TYPE_LOCAL, XR_REFERENCE_SPACE_TYPE_STAGE, XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR};
    uint32_t n = getenv("MOCK_XR_NO_LOCAL_FLOOR") ? 3 : 4;
    *count = n;
    if (cap == 0) return XR_SUCCESS;
    for (uint32_t i = 0; i < n && i < cap; i++) t[i] = all[i];
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mCreateRefSpace(XrSession s, const XrReferenceSpaceCreateInfo* ci, XrSpace* out) {
    (void)s;
    if (ci->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR && getenv("MOCK_XR_NO_LOCAL_FLOOR")) return XR_ERROR_REFERENCE_SPACE_UNSUPPORTED;
    if (ci->referenceSpaceType != XR_REFERENCE_SPACE_TYPE_VIEW && ci->referenceSpaceType != XR_REFERENCE_SPACE_TYPE_LOCAL &&
        ci->referenceSpaceType != XR_REFERENCE_SPACE_TYPE_STAGE && ci->referenceSpaceType != XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR)
        return XR_ERROR_REFERENCE_SPACE_UNSUPPORTED;
    if (gSpaceCount >= 256) return XR_ERROR_LIMIT_REACHED;
    gSpaces[gSpaceCount] = (Space){1, (int)ci->referenceSpaceType, fromXr(ci->poseInReferenceSpace), 0};
    trace("createReferenceSpace type=%d", (int)ci->referenceSpaceType);
    *out = (XrSpace)(uintptr_t)(100 + gSpaceCount++);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mCreateActionSpace(XrSession s, const XrActionSpaceCreateInfo* ci, XrSpace* out) {
    (void)s;
    if (gSpaceCount >= 256) return XR_ERROR_LIMIT_REACHED;
    int hand = 1;
    for (int k = 0; k < gPathCount; k++)
        if (gPaths[k] == ci->subactionPath && strstr(gPathStr[k], "left")) hand = 0;
    if (gGazeOn < 0) {
        const char* g = getenv("MOCK_XR_GAZE");
        memset(gGaze, 0, sizeof gGaze);
        if (g && !strncmp(g, "file", 4)) {  // (the gaze columns of the pose file, or of the file named)
            if (g[4] == ':') readPoseFile(g + 5, 0);
            gGazeOn = gGazeKeyCount ? 2 : 0;
            if (!gGazeKeyCount) fprintf(stderr, "xrmock: MOCK_XR_GAZE=%s: no gaze columns\n", g);
        } else {
            gGazeOn = g && sscanf(g, "%f,%f,%f,%f,%f,%f", &gGaze[0], &gGaze[1], &gGaze[2], &gGaze[3], &gGaze[4], &gGaze[5]) >= 2;
        }
    }
    if (gGazeOn && actionIsGaze(ci->action)) hand = 2;
    gSpaces[gSpaceCount] = (Space){1, -1, fromXr(ci->poseInActionSpace), hand};
    *out = (XrSpace)(uintptr_t)(100 + gSpaceCount++);
    return XR_SUCCESS;
}
static Space* spaceOf(XrSpace sp) {
    uintptr_t k = (uintptr_t)sp;
    if (k < 100 || k >= 100 + (uintptr_t)gSpaceCount || !gSpaces[k - 100].used) return NULL;
    return &gSpaces[k - 100];
}
static XrResult XRAPI_CALL mDestroySpace(XrSpace sp) {
    Space* s = spaceOf(sp);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    s->used = 0;
    return XR_SUCCESS;
}
// MOCK_XR_GAZE: the gaze's orientation relative to the head at t (NULL spec: none)
static Q gazeRel(double t) {
    float fy, fp;
    if (gGazeOn == 2 && gazeFileAt(t, &fy, &fp)) return qeuler(fy, fp, 0);
    float yaw = gGaze[0] + gGaze[2] * (float)sin(t * 2 * 3.14159265358979 * gGaze[4]);
    float pitch = gGaze[1] + gGaze[3] * (float)sin(t * 2 * 3.14159265358979 * 0.7 + 1.0);
    if (gGaze[5] > 0) {  // (fixation jitter: two hashed uniforms per 1/240 s step)
        uint32_t k = (uint32_t)(t * 240.0) * 2654435761u;
        k ^= k >> 15, k *= 2246822519u, k ^= k >> 13;
        yaw += gGaze[5] * ((float)(k & 0xffff) / 32767.5f - 1.0f), pitch += gGaze[5] * ((float)(k >> 16) / 32767.5f - 1.0f);
    }
    return qeuler(yaw * D2R, pitch * D2R, 0);
}
// Pose of a space in STAGE at time t (seconds from the session start).
static Pose spaceInStage(const Space* s, double t) {
    Pose base;
    switch (s->kind) {
    case XR_REFERENCE_SPACE_TYPE_VIEW: base = headPoseAt(t); break;
    case XR_REFERENCE_SPACE_TYPE_LOCAL: base = gLocalOrigin; break;
    case XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR: base = gLocalFloorOrigin; break;
    case -1: {
        if (s->hand == 2) {  // (the eye gaze, MOCK_XR_GAZE: from the head)
            Pose h = headPoseAt(t);
            base = (Pose){qmul(h.q, gazeRel(t)), h.p};
            break;
        }
        XrVector3f at = {s->hand ? 0.25f : -0.25f, 1.15f, -0.35f};
        base = (Pose){aimAt(s->hand, at, t), at};
        break;
    }
    default: base = (Pose){{0, 0, 0, 1}, {0, 0, 0}}; break;
    }
    return pcompose(base, s->offset);
}
static void initOrigins(void) {
    Pose h = headPoseAt(0);
    // LOCAL: at the head at the start, yaw only, gravity aligned; LOCAL_FLOOR: the same on the floor.
    float yaw = atan2f(2 * (h.q.w * h.q.y + h.q.x * h.q.z), 1 - 2 * (h.q.y * h.q.y + h.q.x * h.q.x));
    Q q = qeuler(yaw, 0, 0);
    gLocalOrigin = (Pose){q, h.p};
    gLocalFloorOrigin = (Pose){q, {h.p.x, 0, h.p.z}};
}
static XrTime relTime(XrTime t) { return t; }
static XrResult XRAPI_CALL mLocateSpace(XrSpace sp, XrSpace base, XrTime t, XrSpaceLocation* loc) {
    Space *a = spaceOf(sp), *b = spaceOf(base);
    if (!a || !b) return XR_ERROR_HANDLE_INVALID;
    double ts = (double)(relTime(t) - gT0) / 1e9;
    Pose rel = pcompose(pinv(spaceInStage(b, ts)), spaceInStage(a, ts));
    loc->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT |
                         XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
    loc->pose = toXr(rel);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mGetBounds(XrSession s, XrReferenceSpaceType t, XrExtent2Df* b) {
    (void)s;
    if (t != XR_REFERENCE_SPACE_TYPE_STAGE) { b->width = b->height = 0; return XR_SPACE_BOUNDS_UNAVAILABLE; }
    b->width = b->height = 2.0f;
    return XR_SUCCESS;
}

// ---- views ----------------------------------------------------------------
static XrResult XRAPI_CALL mEnumViewConfigs(XrInstance i, XrSystemId s, uint32_t cap, uint32_t* count, XrViewConfigurationType* t) {
    (void)i;
    (void)s;
    *count = 1;
    if (cap) t[0] = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mViewConfigProps(XrInstance i, XrSystemId s, XrViewConfigurationType t, XrViewConfigurationProperties* p) {
    (void)i;
    (void)s;
    if (t != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    p->viewConfigurationType = t;
    p->fovMutable = XR_FALSE;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mEnumViewConfigViews(XrInstance i, XrSystemId s, XrViewConfigurationType t, uint32_t cap, uint32_t* count, XrViewConfigurationView* v) {
    (void)i;
    (void)s;
    if (t != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    *count = 2;
    if (cap == 0) return XR_SUCCESS;
    for (uint32_t e = 0; e < 2 && e < cap; e++) {
        v[e].recommendedImageRectWidth = (uint32_t)gEyeW;
        v[e].recommendedImageRectHeight = (uint32_t)gEyeH;
        v[e].maxImageRectWidth = 4096;
        v[e].maxImageRectHeight = 4096;
        v[e].recommendedSwapchainSampleCount = 1;
        v[e].maxSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mEnumBlend(XrInstance i, XrSystemId s, XrViewConfigurationType t, uint32_t cap, uint32_t* count, XrEnvironmentBlendMode* m) {
    (void)i;
    (void)s;
    (void)t;
    *count = 1;
    if (cap) m[0] = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    return XR_SUCCESS;
}

// MOCK_XR_PREDICT=extrap[,ms]: a pose ahead of the call's time from the script's pose at the call and its velocity
// over the last ms before it (constant angular and linear velocity), not the script's pose at that time
static double gPredictH = 0;  // seconds; 0: the script (an oracle)
static Pose predictedHead(double t) {
    double now = (double)(nowNs() - gT0) / 1e9;
    if (gPredictH <= 0 || t <= now) return headPoseAt(t);
    Pose a = headPoseAt(now), b = headPoseAt(now - gPredictH);
    Q d = qmul(a.q, qconj(b.q));  // (the turn over the last h, in STAGE)
    if (d.w < 0) d = (Q){-d.x, -d.y, -d.z, -d.w};
    float sn = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z), ang = 2.0f * atan2f(sn, d.w);
    float f = (float)((t - now) / gPredictH), h = 0.5f * ang * f;
    Q e = sn > 1e-9f ? (Q){d.x / sn * sinf(h), d.y / sn * sinf(h), d.z / sn * sinf(h), cosf(h)} : (Q){0, 0, 0, 1};
    return (Pose){qmul(e, a.q), {a.p.x + (a.p.x - b.p.x) * f, a.p.y + (a.p.y - b.p.y) * f, a.p.z + (a.p.z - b.p.z) * f}};
}

#define LOCATES 32
static struct { XrTime time; XrPosef pose[2]; } gLocates[LOCATES];
static int gLocateNext = 0;
static float gFovFlip = 0;  // MOCK_XR_FOV_FLIP
static XrFovf fovAt(int e, XrTime t) {
    XrFovf f = e ? gFovR : gFov;
    if (gFovFlip == 0) return f;
    float d = (llround((double)(relTime(t) - gT0) / (double)gPeriod) & 1) ? gFovFlip : -gFovFlip;
    return (XrFovf){atanf(tanf(f.angleLeft) + d), atanf(tanf(f.angleRight) + d), atanf(tanf(f.angleUp) + d), atanf(tanf(f.angleDown) + d)};
}
static XrResult XRAPI_CALL mLocateViews(XrSession s, const XrViewLocateInfo* li, XrViewState* vs, uint32_t cap, uint32_t* count, XrView* v) {
    (void)s;
    if (li->viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    Space* base = spaceOf(li->space);
    if (!base) return XR_ERROR_HANDLE_INVALID;
    *count = 2;
    if (cap == 0) return XR_SUCCESS;
    if (cap < 2) return XR_ERROR_SIZE_INSUFFICIENT;
    vs->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    double t = (double)(relTime(li->displayTime) - gT0) / 1e9;
    Pose head = predictedHead(t);
    Pose inBase = pinv(spaceInStage(base, t));
    for (int e = 0; e < 2; e++) {
        float ca = e ? -gCant : gCant;  // (yaw about +y: positive turns left, outward for the left eye)
        Pose eye = pcompose(head, (Pose){{0, sinf(ca * 0.5f), 0, cosf(ca * 0.5f)}, {e ? gIpd * 0.5f : -gIpd * 0.5f, 0, 0}});
        v[e].pose = toXr(pcompose(inBase, eye));
        v[e].fov = fovAt(e, li->displayTime);
        gLocates[gLocateNext].pose[e] = v[e].pose;
    }
    gLocates[gLocateNext].time = li->displayTime;
    gLocateNext = (gLocateNext + 1) % LOCATES;
    return XR_SUCCESS;
}

// ---- swapchains -----------------------------------------------------------
#define MAXSC 512
typedef struct {
    int used, w, h, mips, count, arraySize;
    int64_t format;
    uint64_t usage;
    void* images;
    int acquired, next, waited;
    int lastReleased;       // image index, -1 none yet
    int everReleased;
    int releases;           // images released so far
    int probed[2];          // MOCK_XR_SHIFT: the release last probed, per array layer (one swapchain can hold both eyes)
    int flicked[2];         // MOCK_XR_FLICK: the release last seen in a layer, the same way
} Chain;
static Chain gChains[MAXSC];
static int gChainCount = 0;                             // made so far (a handle is never used twice)
static int gChainsLive = 0, gChainsPeak = 0, gChainsRefused = 0, gChainsMax = 16;

static XrResult XRAPI_CALL mEnumFormats(XrSession s, uint32_t cap, uint32_t* count, int64_t* f) {
    (void)s;
    const int64_t* list;
    int n = mockvk_formats(&list);
    *count = (uint32_t)n;
    if (cap == 0) return XR_SUCCESS;
    if (cap < (uint32_t)n) return XR_ERROR_SIZE_INSUFFICIENT;
    for (int i = 0; i < n; i++) f[i] = list[i];
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mCreateSwapchain(XrSession s, const XrSwapchainCreateInfo* ci, XrSwapchain* out) {
    (void)s;
    if (gChainCount >= MAXSC) {
        xrmock_error("createSwapchain: more than %d made in one session", MAXSC);
        return XR_ERROR_LIMIT_REACHED;
    }
    const int64_t* list;
    int n = mockvk_formats(&list), ok = 0;
    for (int i = 0; i < n; i++) ok |= list[i] == ci->format;
    if (!ok) return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    if (ci->faceCount != 1) return XR_ERROR_FEATURE_UNSUPPORTED;
    if (ci->sampleCount > 1) return XR_ERROR_FEATURE_UNSUPPORTED;
    if (ci->width == 0 || ci->height == 0 || ci->width > 4096 || ci->height > 4096) return XR_ERROR_SIZE_INSUFFICIENT;
    if (ci->arraySize > 1 && getenv("MOCK_XR_NO_ARRAYS")) {
        trace("createSwapchain %ux%u array=%u refused (MOCK_XR_NO_ARRAYS)", ci->width, ci->height, ci->arraySize);
        return XR_ERROR_FEATURE_UNSUPPORTED;
    }
    if (getenv("MOCK_XR_MAX_SWAPCHAINS")) gChainsMax = atoi(getenv("MOCK_XR_MAX_SWAPCHAINS"));
    if (gChainsMax > 0 && gChainsLive >= gChainsMax) {
        gChainsRefused++;
        trace("createSwapchain %ux%u array=%u refused: %d there already", ci->width, ci->height, ci->arraySize, gChainsLive);
        return XR_ERROR_LIMIT_REACHED;
    }
    Chain* c = &gChains[gChainCount];
    memset(c, 0, sizeof(*c));
    c->w = (int)ci->width;
    c->h = (int)ci->height;
    c->mips = (int)ci->mipCount;
    c->arraySize = ci->arraySize ? (int)ci->arraySize : 1;
    c->format = ci->format;
    c->usage = ci->usageFlags;
    c->count = 3;
    c->lastReleased = -1;
    XrResult err;
    c->images = mockvk_create_images(ci, c->count, &err);
    if (!c->images) return err;
    trace("createSwapchain sc%d %dx%d mips=%d array=%d format=0x%llx usage=0x%llx", gChainCount, c->w, c->h, c->mips, c->arraySize, (long long)c->format,
          (unsigned long long)ci->usageFlags);
    if (ci->mipCount > 1) xrmock_error("createSwapchain sc%d with %u mip levels: SteamVR on the Frame allocates level 0 only", gChainCount, ci->mipCount);
    c->used = 1;
    if (++gChainsLive > gChainsPeak) gChainsPeak = gChainsLive;
    if (gShift)  // (MOCK_XR_SHIFT: which swapchain is which; made after xrBeginSession: t >= 0)
        fprintf(gShift, "chain sc=%d w=%d h=%d t=%.4f\n", gChainCount, c->w, c->h, gT0 ? (double)(nowNs() - gT0) / 1e9 : -1.0);
    *out = (XrSwapchain)(uintptr_t)(1000 + gChainCount);
    gChainCount++;
    return XR_SUCCESS;
}
static Chain* chainOf(XrSwapchain sc) {
    uintptr_t k = (uintptr_t)sc;
    if (k < 1000 || k >= 1000 + (uintptr_t)gChainCount || !gChains[k - 1000].used) return NULL;
    return &gChains[k - 1000];
}
static int chainId(XrSwapchain sc) { return (int)((uintptr_t)sc - 1000); }
static XrResult XRAPI_CALL mDestroySwapchain(XrSwapchain sc) {
    Chain* c = chainOf(sc);
    if (!c) return XR_ERROR_HANDLE_INVALID;
    mockvk_destroy_images(c->images);
    c->images = NULL;
    c->used = 0;
    gChainsLive--;
    trace("destroySwapchain sc%d", chainId(sc));
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mEnumSwapImages(XrSwapchain sc, uint32_t cap, uint32_t* count, XrSwapchainImageBaseHeader* im) {
    Chain* c = chainOf(sc);
    if (!c) return XR_ERROR_HANDLE_INVALID;
    *count = (uint32_t)c->count;
    if (cap == 0) return XR_SUCCESS;
    if (cap < (uint32_t)c->count) return XR_ERROR_SIZE_INSUFFICIENT;
    return mockvk_fill_images(c->images, c->count, im);
}
static XrResult XRAPI_CALL mAcquire(XrSwapchain sc, const XrSwapchainImageAcquireInfo* ai, uint32_t* idx) {
    (void)ai;
    Chain* c = chainOf(sc);
    if (!c) return XR_ERROR_HANDLE_INVALID;
    if (c->acquired >= c->count) {
        xrmock_error("acquire sc%d with all images acquired", chainId(sc));
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    *idx = (uint32_t)c->next;
    c->next = (c->next + 1) % c->count;
    c->acquired++;
    trace("acquire sc%d idx=%u", chainId(sc), *idx);
    return XR_SUCCESS;
}
static int gReleases = 0, gBusyReleases = 0;
static double gBusyMaxMs = 0.0;
static int gWaitHist[5];
static XrResult XRAPI_CALL mWaitImage(XrSwapchain sc, const XrSwapchainImageWaitInfo* wi) {
    (void)wi;
    Chain* c = chainOf(sc);
    if (!c) return XR_ERROR_HANDLE_INVALID;
    if (c->waited >= c->acquired) {
        xrmock_error("wait sc%d without an image acquired", chainId(sc));
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    // One image of a swapchain waited for at a time (SteamVR returns XR_ERROR_CALL_ORDER_INVALID otherwise).
    if (c->waited > 0) {
        xrmock_error("wait sc%d with an image already waited for and not released", chainId(sc));
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    c->waited++;
    trace("wait sc%d", chainId(sc));
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mRelease(XrSwapchain sc, const XrSwapchainImageReleaseInfo* ri) {
    (void)ri;
    Chain* c = chainOf(sc);
    if (!c) return XR_ERROR_HANDLE_INVALID;
    if (c->acquired <= 0) {
        xrmock_error("release sc%d without acquire", chainId(sc));
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    if (c->waited <= 0) {
        xrmock_error("release sc%d of an image not waited for", chainId(sc));
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    static int busy = -1;
    static double limit;
    if (busy < 0) {
        busy = getenv("MOCK_XR_BUSY_MS") != NULL;
        limit = busy ? atof(getenv("MOCK_XR_BUSY_MS")) : 0.0;
    }
    if (busy) {
        double ms = mockvk_release_wait_ms();
        gReleases++;
        gWaitHist[ms < 0.5 ? 0 : ms < 1.0 ? 1 : ms < 2.0 ? 2 : ms < 4.0 ? 3 : 4]++;
        if (ms > limit) {
            gBusyReleases++;
            if (ms > gBusyMaxMs) gBusyMaxMs = ms;
            xrmock_error("release sc%d before the GPU finished (queue drained in %.1f ms)", chainId(sc), ms);
        }
    }
    // The image released is the one acquired first: images are acquired in rotation.
    c->lastReleased = ((c->next - c->acquired) % c->count + c->count) % c->count;
    c->everReleased = 1;
    c->releases++;
    c->acquired--;
    c->waited--;
    trace("release sc%d", chainId(sc));
    return XR_SUCCESS;
}

// ---- session --------------------------------------------------------------
static XrResult XRAPI_CALL mCreateSession(XrInstance i, const XrSessionCreateInfo* ci, XrSession* out) {
    (void)i;
    if (gSessionMade) return XR_ERROR_LIMIT_REACHED;
    int bound = 0;
    for (const XrBaseInStructure* n = (const XrBaseInStructure*)ci->next; n && !bound; n = n->next) {
        if (mockvk_owns_binding(n->type)) {
            char desc[256];
            mockvk_describe_binding(n, desc, sizeof(desc));
            trace("createSession %s", desc);
            bound = 1;
        }
    }
    if (!bound) {
        trace("createSession: no Vulkan graphics binding");
        return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    }
    gSessionMade = 1;
    *out = (XrSession)(uintptr_t)2;
    gSessionState = XR_SESSION_STATE_IDLE;
    pushState(XR_SESSION_STATE_IDLE);
    pushState(XR_SESSION_STATE_READY);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mDestroySession(XrSession s) {
    (void)s;
    trace("destroySession");
    gSessionMade = 0;
    return XR_SUCCESS;
}

// ---- timing ---------------------------------------------------------------
typedef struct {
    int id;
    int64_t waitCall, waitRet, predicted, begin;
    int skipped;
} FrameRec;
static FrameRec gWaitRec, gBeginRec;
static int gWaitPending = 0, gBeginPending = 0;
static int64_t gLastWaitRet = 0;
#define MAXSAMPLES 400000
static float *gIntervals, *gBeginEnd;
static int gNIntervals = 0, gNEnd = 0, gLate = 0, gSkippedRefreshes = 0, gEnded = 0;
static double gMargins[2] = {1e9, -1e9};
static int gSetCount = 0, gActionCount = 0, gSyncs = 0, gHaptics[2] = {0, 0}, gHapticStops = 0;
static int gPoseSets = 0, gPoseSameTime = 0, gPoseEarlier = 0, gPoseLater = 0, gPoseSplit = 0, gPoseUnknown = 0, gPoseAge[6];

static int cmpf(const void* a, const void* b) { float x = *(const float*)a, y = *(const float*)b; return x < y ? -1 : x > y; }

static void summary(void) {
    if (gSummaryDone) return;
    gSummaryDone = 1;
    fprintf(stderr, "xrmock: summary: %d errors, %d warnings; %d frames ended\n", gErrors, gWarns, gEnded);
    fprintf(stderr, "xrmock: swapchains: %d at most at a time, %d made, %d refused by the limit (%d)\n", gChainsPeak, gChainCount, gChainsRefused, gChainsMax);
    if (gShift) fflush(gShift);
    {
        char line[512];
        mockvk_compositor_stop(line, sizeof line);
        if (line[0]) fprintf(stderr, "xrmock: %s\n", line);
    }
    if (gNIntervals > 1) {
        qsort(gIntervals, (size_t)gNIntervals, sizeof(float), cmpf);
        double sum = 0;
        for (int i = 0; i < gNIntervals; i++) sum += gIntervals[i];
        double avg = sum / gNIntervals;
        fprintf(stderr, "xrmock: timing: xrWaitFrame interval avg %.3f ms (%.1f Hz, period %.3f) min %.3f p99 %.3f max %.3f over %d frames\n", avg, 1000.0 / avg,
                (double)gPeriod / 1e6, gIntervals[0], gIntervals[(int)((gNIntervals - 1) * 0.99)], gIntervals[gNIntervals - 1], gNIntervals);
    }
    if (gNEnd) {
        double sum = 0, mx = 0;
        for (int i = 0; i < gNEnd; i++) { sum += gBeginEnd[i]; if (gBeginEnd[i] > mx) mx = gBeginEnd[i]; }
        fprintf(stderr, "xrmock: timing: xrBeginFrame to xrEndFrame avg %.3f ms max %.3f; end margin before the display time min %.2f max %.2f ms; %d late of %d (%d refreshes lost)\n",
                sum / gNEnd, mx, gMargins[0], gMargins[1], gLate, gNEnd, gSkippedRefreshes);
    }
    fprintf(stderr, "xrmock: projection layers %d: both eyes from one locate for the display time submitted %d, an earlier one %d, a later one %d; different locates %d, not from a locate %d\n",
            gPoseSets, gPoseSameTime, gPoseEarlier, gPoseLater, gPoseSplit, gPoseUnknown);
    fprintf(stderr, "xrmock: projection layers by refreshes from the locate to the display time: later %d, 0: %d, 1: %d, 2: %d, 3: %d, more %d\n", gPoseAge[0], gPoseAge[1],
            gPoseAge[2], gPoseAge[3], gPoseAge[4], gPoseAge[5]);
    fprintf(stderr, "xrmock: input: %d action sets, %d actions, %d syncs, haptic pulses left %d right %d, %d stops\n", gSetCount, gActionCount, gSyncs, gHaptics[0], gHaptics[1], gHapticStops);
    if (gReleases)
        fprintf(stderr, "xrmock: releases checked for finished GPU work %d, %d before it finished (worst %.1f ms); queue drain <0.5 ms %d, 0.5-1 %d, 1-2 %d, 2-4 %d, >4 %d\n",
                gReleases, gBusyReleases, gBusyMaxMs, gWaitHist[0], gWaitHist[1], gWaitHist[2], gWaitHist[3], gWaitHist[4]);
}
__attribute__((destructor)) static void atExit(void) {
    if (gInstanceMade && !gSummaryDone) {
        fprintf(stderr, "xrmock: the app exited without xrEndSession\n");
        summary();
    }
}

static XrResult XRAPI_CALL mBeginSession(XrSession s, const XrSessionBeginInfo* bi) {
    (void)s;
    if (gSessionRunning) return XR_ERROR_SESSION_RUNNING;
    if (gSessionState != XR_SESSION_STATE_READY) {
        xrmock_error("xrBeginSession in state %d, not READY", gSessionState);
        return XR_ERROR_SESSION_NOT_READY;
    }
    if (bi->primaryViewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    gT0 = nowNs();
    initOrigins();
    if (gShift) fprintf(gShift, "begin monotonic_ns=%lld\n", (long long)gT0);  // (lines up the app's own CLOCK_MONOTONIC logs with t)
    if (getenv("MOCK_XR_COMPOSITOR")) {  // "lead_ms[,from_s]": the compositor model (xrmock_vk.c)
        double lead = 4.0, from = 0.0;
        sscanf(getenv("MOCK_XR_COMPOSITOR"), "%lf,%lf", &lead, &from);
        int pr = mockvk_compositor_start(gT0, gPeriod, lead, from, gEyeW, gEyeH, getenv("MOCK_XR_COMPOSITOR_LOG"));
        fprintf(stderr, "xrmock: compositor model %s (global priority %d), its job %.1f ms before each vsync\n", pr >= 0 ? "on" : "FAILED", pr, lead);
    }
    const char* secs = getenv("MOCK_XR_SECONDS");
    double sec = secs ? atof(secs) : 20.0;
    gEndAt = sec > 0 ? gT0 + (int64_t)(sec * 1e9) : 0;
    gSessionRunning = 1;
    pushState(XR_SESSION_STATE_SYNCHRONIZED);
    pushState(XR_SESSION_STATE_VISIBLE);
    pushState(XR_SESSION_STATE_FOCUSED);
    trace("beginSession");
    return XR_SUCCESS;
}
static void flickStop(void);
static XrResult XRAPI_CALL mEndSession(XrSession s) {
    (void)s;
    if (!gSessionRunning) return XR_ERROR_SESSION_NOT_RUNNING;
    if (gSessionState != XR_SESSION_STATE_STOPPING) xrmock_error("xrEndSession in state %d, not STOPPING", gSessionState);
    gSessionRunning = 0;
    flickStop();
    summary();
    pushState(XR_SESSION_STATE_IDLE);
    pushState(XR_SESSION_STATE_EXITING);
    trace("endSession");
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mRequestExit(XrSession s) {
    (void)s;
    if (!gSessionRunning) return XR_ERROR_SESSION_NOT_RUNNING;
    gQuitSent = 1;
    pushState(XR_SESSION_STATE_STOPPING);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mPollEvent(XrInstance i, XrEventDataBuffer* ev) {
    (void)i;
    if (gEventCount == 0) return XR_EVENT_UNAVAILABLE;
    int st = gEventQueue[0];
    memmove(gEventQueue, gEventQueue + 1, (size_t)(--gEventCount) * sizeof(int));
    if (st == EV_PROFILE) {
        XrEventDataInteractionProfileChanged* pe = (XrEventDataInteractionProfileChanged*)ev;
        pe->type = XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED;
        pe->next = NULL;
        pe->session = (XrSession)(uintptr_t)2;
        trace("event interactionProfileChanged");
        return XR_SUCCESS;
    }
    XrEventDataSessionStateChanged* e = (XrEventDataSessionStateChanged*)ev;
    e->type = XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED;
    e->next = NULL;
    e->session = (XrSession)(uintptr_t)2;
    e->state = (XrSessionState)st;
    e->time = nowNs();
    gSessionState = st;
    trace("event sessionState=%d", st);
    return XR_SUCCESS;
}

// ---- frame loop -----------------------------------------------------------
static int gWaits = 0;
// MOCK_XR_WAIT_STALL / MOCK_XR_QUEUE_STALL: how long (ms) to stall now, 0: not
typedef struct { int init, n; double ms, from, every, until; } Stall;
static double stallDue(Stall* s, const char* env) {
    static int64_t t0;  // (the session's start: gT0 moves with MOCK_XR_HZ's rates)
    if (!t0) t0 = gT0;
    if (!s->init) {
        const char* e = getenv(env);
        s->init = 1;
        if (e && sscanf(e, "%lf:%lf:%lf:%lf", &s->ms, &s->from, &s->every, &s->until) < 2) s->ms = 0;
    }
    double t = (double)(nowNs() - t0) / 1e9;
    if (s->ms <= 0 || t < s->from + s->n * s->every || (s->n && s->every <= 0) || (s->until > 0 && t > s->until)) return 0;
    s->n = s->every > 0 ? (int)((t - s->from) / s->every) + 1 : 1;
    trace("%s %.0f ms", env, s->ms);
    fprintf(stderr, "xrmock: %s: %.0f ms at %.3f s\n", env, s->ms, t);
    return s->ms;
}
static XrResult XRAPI_CALL mWaitFrame(XrSession s, const XrFrameWaitInfo* wi, XrFrameState* fs) {
    (void)s;
    (void)wi;
    if (!gSessionRunning) return XR_ERROR_SESSION_NOT_RUNNING;
    static Stall stall;
    double stall_ms = stallDue(&stall, "MOCK_XR_WAIT_STALL");
    if (stall_ms > 0) {
        struct timespec ts = {(time_t)(stall_ms / 1e3), (long)(fmod(stall_ms, 1e3) * 1e6)};
        nanosleep(&ts, NULL);
    }
    int64_t call = nowNs();
    {   // MOCK_XR_HZ's later rates: the refresh grid goes on from the next refresh at the new period
        static int nsch = -1, isch;
        static double sch_hz[8], sch_at[8];
        static int64_t sch_t0;  // (the session's start: gT0 moves with each rate)
        if (nsch < 0) {
            const char* e = getenv("MOCK_XR_HZ");
            nsch = 0, sch_t0 = gT0;
            for (const char* c = e ? strchr(e, ',') : NULL; c && nsch < 8; c = strchr(c + 1, ','))
                if (sscanf(c + 1, "%lf@%lf", &sch_hz[nsch], &sch_at[nsch]) == 2 && sch_hz[nsch] > 0) nsch++;
        }
        if (isch < nsch && call - sch_t0 >= (int64_t)(sch_at[isch] * 1e9)) {
            int64_t np = (int64_t)(1e9 / sch_hz[isch]), next = gT0 + (int64_t)gWaits * gPeriod;
            gT0 = next - (int64_t)gWaits * np, gPeriod = np;
            trace("refresh %.0f Hz", sch_hz[isch]);
            fprintf(stderr, "xrmock: display at %.0f Hz (MOCK_XR_HZ, %.1f s in)\n", sch_hz[isch], sch_at[isch]);
            isch++;
        }
    }
    static int skip = -1;
    if (skip < 0) skip = getenv("MOCK_XR_SKIP") ? atoi(getenv("MOCK_XR_SKIP")) != 0 : 1;
    int skipped = 0;
    if (skip && call > gT0 + (int64_t)gWaits * gPeriod + gPeriod / 2) {
        int to = (int)((call - gT0) / gPeriod) + 1;
        skipped = to - gWaits;
        gWaits = to;
    }
    int64_t wake = gT0 + (int64_t)gWaits * gPeriod;
    if (wake > call) {
        struct timespec ts = {(time_t)((wake - call) / 1000000000ll), (long)((wake - call) % 1000000000ll)};
        nanosleep(&ts, NULL);
    }
    int64_t ret = nowNs();
    fs->predictedDisplayTime = wake + (int64_t)gPipeline * gPeriod;
    fs->predictedDisplayPeriod = gPeriod;
    static int blipEvery = -1;
    static int64_t blipPeriod;
    if (blipEvery < 0) {
        const char* b = getenv("MOCK_XR_PERIOD_BLIP");
        int n = 0;
        double ms = 0;
        blipEvery = b && sscanf(b, "%d:%lf", &n, &ms) == 2 && n > 0 ? n : 0;
        blipPeriod = (int64_t)(ms * 1e6);
    }
    if (blipEvery && (gFrame + 1) % blipEvery == 0) fs->predictedDisplayPeriod = blipPeriod;
    fs->shouldRender = XR_TRUE;
    gWaits++;
    gFrame++;
    if (gWaitPending) warnf("xrWaitFrame called again before xrBeginFrame");
    gWaitRec = (FrameRec){gFrame, call, ret, fs->predictedDisplayTime, 0, skipped};
    gWaitPending = 1;
    if (gLastWaitRet && gNIntervals < MAXSAMPLES) gIntervals[gNIntervals++] = (float)((double)(ret - gLastWaitRet) / 1e6);
    gLastWaitRet = ret;
    gSkippedRefreshes += skipped;
    if (((gEndAt && ret > gEndAt) || (gMaxFrames && gFrame >= gMaxFrames)) && !gQuitSent) {
        gQuitSent = 1;
        pushState(XR_SESSION_STATE_STOPPING);
    }
    trace("waitFrame");
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mBeginFrame(XrSession s, const XrFrameBeginInfo* bi) {
    (void)s;
    (void)bi;
    if (!gSessionRunning) return XR_ERROR_SESSION_NOT_RUNNING;
    if (!gWaitPending) {
        xrmock_error("xrBeginFrame without xrWaitFrame");
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    XrResult r = XR_SUCCESS;
    if (gBeginPending) {
        warnf("xrBeginFrame before the previous xrEndFrame: that frame is discarded");
        r = XR_FRAME_DISCARDED;
    }
    gBeginRec = gWaitRec;
    gBeginRec.begin = nowNs();
    gBeginPending = 1;
    gWaitPending = 0;
    trace("beginFrame");
    return r;
}


// ---- MOCK_XR_SHIFT: what the eye images show against the poses they come with -------------------------------
// Per refresh ("disp" lines): the projection layer's eye 0 pose against the head's true eye 0 pose at the display
// time (what a compositor's reprojection has to correct: rotation in degrees, translation in mm), which release of
// each eye's swapchain the layer shows, and the locate time of its poses.  Per new eye image ("img" lines): the
// image's centre is copied without stalling the loop (mockvk_probe_submit), and its shift against a reference image
// (the eye's first image MOCK_XR_SHIFT_REF seconds into the session, 30 by default) is measured by correlating
// gradient profiles: dy from the rows (a nod about the eyes' axis), dx from the columns (a turn).  Converted to
// degrees with the eye's focal length, that is the head rotation the image content was rendered for; the layer's
// pose is what the image claims.  tools/xrmock/shift-report.py compares them.
static double gShiftRef = 30.0, gDumpFrom = 1e9, gDumpTo = -1;
static const char* gDumpDir;
static int gShiftProbe = 1;  // MOCK_XR_SHIFT_PROBE
#define SHIFT_SUB 2
#define SHIFT_TAGS 64
static struct { int frame, eye, sc, rel; XrTime display, located; XrPosef pose; XrFovf fov; int used, w, h; } gShiftMeta[SHIFT_TAGS];
static int gShiftTag;
static struct { int ok, w, h; float* rows; float* cols; XrPosef pose; } gShiftRefImg[2];
static float* gShiftBuf;
static void fwdOf(XrPosef p, float* pitch, float* yaw) {
    XrVector3f f = qrot(fromXr(p).q, (XrVector3f){0, 0, -1});
    *pitch = asinf(f.y < -1 ? -1 : f.y > 1 ? 1 : f.y) / D2R;
    *yaw = atan2f(-f.x, -f.z) / D2R;
}
static float qangle(Q a, Q b) {  // degrees between two orientations
    float d = fabsf(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return 2.0f * acosf(d > 1 ? 1 : d) / D2R;
}
// gradient profiles of a w x h luma image: rows (the mean of the middle half of the columns), cols (of the rows)
static void profiles(const float* im, int w, int h, float* rows, float* cols) {
    for (int y = 0; y < h; y++) {
        double a = 0;
        for (int x = w / 4; x < w * 3 / 4; x++) a += im[(size_t)y * w + x];
        rows[y] = (float)(a / (w / 2));
    }
    for (int x = 0; x < w; x++) {
        double a = 0;
        for (int y = h / 4; y < h * 3 / 4; y++) a += im[(size_t)y * w + x];
        cols[x] = (float)(a / (h / 2));
    }
    for (int y = 0; y + 1 < h; y++) rows[y] = rows[y + 1] - rows[y];
    rows[h - 1] = 0;
    for (int x = 0; x + 1 < w; x++) cols[x] = cols[x + 1] - cols[x];
    cols[w - 1] = 0;
}
// the shift s (in profile samples) maximising the normalised correlation of ref[i] with cur[i + s], i in the middle
// of the profile, |s| <= n / 4; sub-sample by a parabola.  *q: the peak's correlation.
static double bestShift(const float* ref, const float* cur, int n, double* q) {
    int lo = n / 4 + 2, hi = n - n / 4 - 2, S = n / 4 - 2, bi = 0;
    double best = -2, sc[2 * 512 + 3];
    if (S > 512) S = 512;
    for (int s = -S; s <= S; s++) {
        double a = 0, b = 0, c = 0;
        for (int i = lo; i < hi; i++) {
            double r = ref[i], u = cur[i + s];
            a += r * u, b += r * r, c += u * u;
        }
        double v = b > 0 && c > 0 ? a / sqrt(b * c) : 0;
        sc[s + S] = v;
        if (v > best) best = v, bi = s;
    }
    *q = best;
    double off = 0;
    if (bi > -S && bi < S) {
        double l = sc[bi - 1 + S], m = sc[bi + S], r = sc[bi + 1 + S], d = l - 2 * m + r;
        if (d < 0) off = 0.5 * (l - r) / d;
    }
    return bi + off;
}
static void shiftCollect(void) {
    int tag, w, h;
    while (gShiftBuf && mockvk_probe_collect(&tag, &w, &h, gShiftBuf, SHIFT_SUB)) {
        int k = tag % SHIFT_TAGS;
        if (!gShiftMeta[k].used) continue;
        gShiftMeta[k].used = 0;
        int e = gShiftMeta[k].eye;
        double t = (double)(gShiftMeta[k].display - gT0) / 1e9;
        if (gDumpDir && t >= gDumpFrom && t <= gDumpTo) {  // MOCK_XR_SHIFT_DUMP: the probed luma as a PGM
            char path[600];
            snprintf(path, sizeof(path), "%s/f%05d_e%d.pgm", gDumpDir, gShiftMeta[k].frame, e);
            FILE* f = fopen(path, "wb");
            unsigned char* px = f ? (unsigned char*)malloc((size_t)w * (size_t)h) : NULL;
            if (px) {  // (one write: a byte at a time held the loop up for milliseconds, every refresh drawing a new image)
                for (int i = 0; i < w * h; i++) px[i] = (unsigned char)(gShiftBuf[i] + 0.5f);
                fprintf(f, "P5\n%d %d\n255\n", w, h);
                fwrite(px, 1, (size_t)w * (size_t)h, f);
                free(px);
            }
            if (f) fclose(f);
            float lp0, ly0;
            fwdOf(gShiftMeta[k].pose, &lp0, &ly0);
            fprintf(gShift, "dump frame=%d eye=%d sc=%d rel=%d t=%.4f loc_ms=%.3f pitch=%.4f yaw=%.4f\n", gShiftMeta[k].frame, e, gShiftMeta[k].sc,
                    gShiftMeta[k].rel, t, (double)(gShiftMeta[k].located - gT0) / 1e6, lp0, ly0);
        }
        float* rows = (float*)malloc(sizeof(float) * (size_t)(w + h));
        float* cols = rows + h;
        profiles(gShiftBuf, w, h, rows, cols);
        if (!gShiftRefImg[e].ok) {
            if (t < gShiftRef) { free(rows); continue; }
            gShiftRefImg[e] = (typeof(gShiftRefImg[e])){1, w, h, rows, cols, gShiftMeta[k].pose};
            float rp, ry;
            fwdOf(gShiftMeta[k].pose, &rp, &ry);
            fprintf(gShift, "ref eye=%d frame=%d sc=%d rel=%d t=%.4f pitch=%.4f yaw=%.4f\n", e, gShiftMeta[k].frame, gShiftMeta[k].sc, gShiftMeta[k].rel, t, rp, ry);
            continue;
        }
        if (w != gShiftRefImg[e].w || h != gShiftRefImg[e].h) { free(rows); continue; }
        double qy, qx;
        double dy = bestShift(gShiftRefImg[e].rows, rows, h, &qy) * SHIFT_SUB, dx = bestShift(gShiftRefImg[e].cols, cols, w, &qx) * SHIFT_SUB;
        const XrFovf* f = &gShiftMeta[k].fov;
        double fy = (double)gShiftMeta[k].h / (tan(f->angleUp) - tan(f->angleDown)), fx = (double)gShiftMeta[k].w / (tan(f->angleRight) - tan(f->angleLeft));
        float lp, ly, rp, ry;
        fwdOf(gShiftMeta[k].pose, &lp, &ly);
        fwdOf(gShiftRefImg[e].pose, &rp, &ry);
        const XrPosef* lp_ = &gShiftMeta[k].pose;
        fprintf(gShift, "img frame=%d eye=%d sc=%d rel=%d t=%.4f loc_ms=%.3f layer_dpitch=%.4f layer_dyaw=%.4f img_dpitch=%.4f img_dyaw=%.4f qy=%.3f qx=%.3f "
                "lqx=%.6f lqy=%.6f lqz=%.6f lqw=%.6f lpx=%.5f lpy=%.5f lpz=%.5f fl=%.5f fr=%.5f fu=%.5f fd=%.5f w=%d h=%d\n",
                gShiftMeta[k].frame, e, gShiftMeta[k].sc, gShiftMeta[k].rel, t, (double)(gShiftMeta[k].located - gT0) / 1e6, lp - rp, ly - ry,
                atan(dy / fy) / D2R, -atan(dx / fx) / D2R, qy, qx, lp_->orientation.x, lp_->orientation.y, lp_->orientation.z, lp_->orientation.w,
                lp_->position.x, lp_->position.y, lp_->position.z, f->angleLeft, f->angleRight, f->angleUp, f->angleDown, gShiftMeta[k].w, gShiftMeta[k].h);
        free(rows);
    }
}
static void shiftLayer(int frame, const XrCompositionLayerProjection* p, XrTime displayTime, XrTime located);

static int samePose(const XrPosef* a, const XrPosef* b) { return !memcmp(a, b, sizeof(XrPosef)); }
static XrTime gLastLocated;  // (checkPoses: the locate time of the layer just checked, 0 if not from a locate)
static void checkPoses(const XrCompositionLayerProjection* p, XrTime displayTime) {
    gLastLocated = 0;
    if (p->viewCount != 2) {
        xrmock_error("projection layer with %u views", p->viewCount);
        return;
    }
    gPoseSets++;
    int left = -1, both = -1;
    for (int i = 0; i < LOCATES; i++) {
        if (!gLocates[i].time) continue;
        if (samePose(&gLocates[i].pose[0], &p->views[0].pose)) {
            left = i;
            if (samePose(&gLocates[i].pose[1], &p->views[1].pose)) both = i;
        }
    }
    if (both < 0) {
        if (left >= 0) {
            gPoseSplit++;
            xrmock_error("projection layer eyes from different locates");
        } else {
            gPoseUnknown++;
        }
        return;
    }
    XrTime t = gLocates[both].time;
    gLastLocated = t;
    if (t == displayTime) gPoseSameTime++;
    else if (t < displayTime) gPoseEarlier++;
    else gPoseLater++;
    long k = lround((double)(displayTime - t) / (double)gPeriod);
    gPoseAge[k < 0 ? 0 : k > 3 ? 5 : k + 1]++;
}

static void shiftLayer(int frame, const XrCompositionLayerProjection* p, XrTime displayTime, XrTime located) {
    if (!gShift || p->viewCount != 2) return;
    shiftCollect();
    double t = (double)(displayTime - gT0) / 1e9;
    Space* base = spaceOf(p->space);
    if (!base) return;
    Pose head = headPoseAt(t), inBase = pinv(spaceInStage(base, t));
    Pose eye0 = pcompose(inBase, pcompose(head, (Pose){{0, 0, 0, 1}, {-gIpd * 0.5f, 0, 0}}));
    Pose lay = fromXr(p->views[0].pose);
    float dx = lay.p.x - eye0.p.x, dy = lay.p.y - eye0.p.y, dz = lay.p.z - eye0.p.z;
    float lp, ly, tp, ty;
    fwdOf(p->views[0].pose, &lp, &ly);
    fwdOf(toXr(eye0), &tp, &ty);
    int rel[2] = {-1, -1}, scid[2] = {-1, -1};
    for (int v = 0; v < 2; v++) {
        Chain* c = chainOf(p->views[v].subImage.swapchain);
        if (!c) continue;
        rel[v] = c->releases, scid[v] = chainId(p->views[v].subImage.swapchain);
        int* probed = &c->probed[p->views[v].subImage.imageArrayIndex & 1];
        if (gShiftProbe && c->releases != *probed && c->lastReleased >= 0) {
            int k = gShiftTag % SHIFT_TAGS;
            // the centre two thirds of the eye
            int w = c->w * 2 / 3, h = c->h * 2 / 3;
            if (!gShiftBuf) gShiftBuf = (float*)malloc(sizeof(float) * (size_t)(w / SHIFT_SUB + 1) * (size_t)(h / SHIFT_SUB + 1));
            if (mockvk_probe_submit(c->images, c->lastReleased, p->views[v].subImage.imageArrayIndex, (c->w - w) / 2, (c->h - h) / 2, w, h, gShiftTag) >= 0) {
                gShiftMeta[k] = (typeof(gShiftMeta[k])){frame, v, chainId(p->views[v].subImage.swapchain), c->releases, displayTime, located, p->views[v].pose, p->views[v].fov, 1, c->w, c->h};
                gShiftTag++;
                *probed = c->releases;
            }
        }
    }
    // (the head's true eye 0 in the layer's space at the display time: tq / tp; the image a refresh shows is (sc0, rel0))
    fprintf(gShift, "disp frame=%d t=%.4f loc_ms=%.3f rel0=%d rel1=%d sc0=%d sc1=%d layer_pitch=%.4f layer_yaw=%.4f true_pitch=%.4f true_yaw=%.4f rot_err=%.4f pos_err_mm=%.3f "
            "tqx=%.6f tqy=%.6f tqz=%.6f tqw=%.6f tpx=%.5f tpy=%.5f tpz=%.5f\n",
            frame, t, located ? (double)(located - gT0) / 1e6 : -1.0, rel[0], rel[1], scid[0], scid[1], lp, ly, tp, ty, qangle(lay.q, eye0.q),
            1000.0f * sqrtf(dx * dx + dy * dy + dz * dz), eye0.q.x, eye0.q.y, eye0.q.z, eye0.q.w, eye0.p.x, eye0.p.y, eye0.p.z);
}

// ---- MOCK_XR_FLICK: runs of consecutive eye images, whole and reduced, with the poses they were submitted with ------
// Every new eye image a projection layer names (each set the app releases, once) inside the display-time window is
// reduced on the GPU (MOCK_XR_FLICK_SHIFT: by 2^n, 2 = a quarter of each side) and copied without stalling the loop
// (mockvk_flick_submit); its luma is written as e<eye>_<seq>.pgm by a writer thread. The index file (index.txt in the
// directory) has one "img" line per image: eye, its sequence number (the eye's new images counted from the session
// start, so a gap is a dropped copy), frame, display time, locate time, the layer view's pose (position, quaternion)
// and fov (radians); one "disp" line per refresh (which image of each eye it shows) and a "drop" line for each image
// that could not be copied (no free slot). tools/flicker.py reads it.
static const char* gFlickDir;
static double gFlickFrom = 0, gFlickTo = 1e9;
static int gFlickShift = 2, gFlickEyes = 3, gFlickSeq[2], gFlickTag, gFlickDrops, gFlickImgs, gFlickBg = -1;
static FILE* gFlickIdx;
#define FLICK_TAGS 64
static struct { int used, eye, seq, frame; XrTime display, located; XrPosef pose; XrFovf fov; } gFlickMeta[FLICK_TAGS];
// the writer thread: files are written off the frame loop (a page-cache write can still block now and then)
typedef struct { char path[600]; uint8_t* data; int w, h; } FlickJob;
#define FLICK_QUEUE 256
static FlickJob gFlickQ[FLICK_QUEUE];
static int gFlickQHead, gFlickQTail, gFlickQStop, gFlickThreadOn;
static pthread_mutex_t gFlickMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gFlickCv = PTHREAD_COND_INITIALIZER;
static pthread_t gFlickThread;
static void* flickWriter(void* arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&gFlickMu);
        while (gFlickQHead == gFlickQTail && !gFlickQStop) pthread_cond_wait(&gFlickCv, &gFlickMu);
        if (gFlickQHead == gFlickQTail) {
            pthread_mutex_unlock(&gFlickMu);
            return NULL;
        }
        FlickJob j = gFlickQ[gFlickQHead % FLICK_QUEUE];
        gFlickQHead++;
        pthread_mutex_unlock(&gFlickMu);
        FILE* f = fopen(j.path, "wb");
        if (f) {
            fprintf(f, "P5\n%d %d\n255\n", j.w, j.h);
            fwrite(j.data, 1, (size_t)j.w * (size_t)j.h, f);
            fclose(f);
        }
        free(j.data);
    }
}
static void flickQueue(const char* path, uint8_t* data, int w, int h) {
    pthread_mutex_lock(&gFlickMu);
    if (gFlickQTail - gFlickQHead >= FLICK_QUEUE) {  // (the disk is behind: drop rather than hold up the loop)
        pthread_mutex_unlock(&gFlickMu);
        free(data);
        gFlickDrops++;
        return;
    }
    FlickJob* j = &gFlickQ[gFlickQTail % FLICK_QUEUE];
    snprintf(j->path, sizeof(j->path), "%s", path);
    j->data = data, j->w = w, j->h = h;
    gFlickQTail++;
    pthread_cond_signal(&gFlickCv);
    pthread_mutex_unlock(&gFlickMu);
}
static void flickStop(void) {
    if (!gFlickThreadOn) return;
    pthread_mutex_lock(&gFlickMu);
    gFlickQStop = 1;
    gFlickDir = NULL;  // (no new run after the session's end)
    pthread_cond_signal(&gFlickCv);
    pthread_mutex_unlock(&gFlickMu);
    pthread_join(gFlickThread, NULL);
    gFlickThreadOn = 0;
    fprintf(stderr, "xrmock: MOCK_XR_FLICK: %d images, %d dropped\n", gFlickImgs, gFlickDrops);
    if (gFlickIdx) {
        fprintf(gFlickIdx, "end images=%d drops=%d\n", gFlickImgs, gFlickDrops);
        fclose(gFlickIdx), gFlickIdx = NULL;
    }
}
static void flickCollect(void) {
    int tag, w, h;
    static uint8_t* buf;
    static size_t cap;
    for (;;) {
        size_t need = (size_t)4096 * 4096 / 4;
        if (cap < need) buf = (uint8_t*)realloc(buf, need), cap = need;
        if (!mockvk_flick_collect(&tag, &w, &h, buf, gFlickBg)) break;
        int k = tag % FLICK_TAGS;
        if (!gFlickMeta[k].used) continue;
        gFlickMeta[k].used = 0;
        char path[600];
        snprintf(path, sizeof(path), "%s/e%d_%06d.pgm", gFlickDir, gFlickMeta[k].eye, gFlickMeta[k].seq);
        uint8_t* data = (uint8_t*)malloc((size_t)w * (size_t)h);
        memcpy(data, buf, (size_t)w * (size_t)h);
        flickQueue(path, data, w, h);
        const XrPosef* p = &gFlickMeta[k].pose;
        const XrFovf* f = &gFlickMeta[k].fov;
        gFlickImgs++;
        fprintf(gFlickIdx, "img eye=%d seq=%d frame=%d t=%.5f loc=%.5f w=%d h=%d pos=%.5f,%.5f,%.5f quat=%.6f,%.6f,%.6f,%.6f fov=%.6f,%.6f,%.6f,%.6f\n",
                gFlickMeta[k].eye, gFlickMeta[k].seq, gFlickMeta[k].frame, (double)(gFlickMeta[k].display - gT0) / 1e9,
                gFlickMeta[k].located ? (double)(gFlickMeta[k].located - gT0) / 1e9 : -1.0, w, h, p->position.x, p->position.y, p->position.z,
                p->orientation.x, p->orientation.y, p->orientation.z, p->orientation.w, f->angleLeft, f->angleRight, f->angleUp, f->angleDown);
    }
}
static void flickLayer(int frame, const XrCompositionLayerProjection* p, XrTime displayTime, XrTime located) {
    if (!gFlickDir || p->viewCount != 2) return;
    if (!gFlickThreadOn) {
        char path[600];
        snprintf(path, sizeof(path), "%s/index.txt", gFlickDir);
        gFlickIdx = fopen(path, "w");
        if (!gFlickIdx) {
            fprintf(stderr, "xrmock: cannot write %s\n", path);
            gFlickDir = NULL;
            return;
        }
        setvbuf(gFlickIdx, NULL, _IOLBF, 0);  // (whole lines: an app may end with _exit, or be killed)
        fprintf(gFlickIdx, "begin monotonic_ns=%lld shift=%d window=%.3f,%.3f\n", (long long)gT0, gFlickShift, gFlickFrom, gFlickTo);
        pthread_create(&gFlickThread, NULL, flickWriter, NULL);
        gFlickThreadOn = 1;
        atexit(flickStop);
    }
    flickCollect();
    double t = (double)(displayTime - gT0) / 1e9;
    int in = t >= gFlickFrom && t <= gFlickTo;
    for (int v = 0; v < 2; v++) {
        Chain* c = chainOf(p->views[v].subImage.swapchain);
        int* flicked = c ? &c->flicked[p->views[v].subImage.imageArrayIndex & 1] : NULL;
        if (!c || c->releases == *flicked || c->lastReleased < 0) continue;
        *flicked = c->releases;
        int seq = ++gFlickSeq[v];
        if (!in || !(gFlickEyes >> v & 1)) continue;
        int k = gFlickTag % FLICK_TAGS;
        if (gFlickMeta[k].used || mockvk_flick_submit(c->images, c->lastReleased, p->views[v].subImage.imageArrayIndex, gFlickShift, gFlickTag) < 0) {
            gFlickDrops++;
            fprintf(gFlickIdx, "drop eye=%d seq=%d frame=%d t=%.5f\n", v, seq, frame, t);
            continue;
        }
        gFlickMeta[k] = (typeof(gFlickMeta[k])){1, v, seq, frame, displayTime, located, p->views[v].pose, p->views[v].fov};
        gFlickTag++;
    }
    if (in) fprintf(gFlickIdx, "disp frame=%d t=%.5f seq0=%d seq1=%d\n", frame, t, gFlickSeq[0], gFlickSeq[1]);
}

// Checks a sub-image against its swapchain; returns the chain or NULL.
static Chain* checkSub(const XrSwapchainSubImage* si, const char* what) {
    Chain* c = chainOf(si->swapchain);
    if (!c) {
        xrmock_error("%s: swapchain handle invalid", what);
        return NULL;
    }
    int id = chainId(si->swapchain);
    if (c->acquired > 0) xrmock_error("%s: sc%d still has an acquired image (not released before xrEndFrame)", what, id);
    if (!c->everReleased) xrmock_error("%s: sc%d never had an image released", what, id);
    const XrRect2Di* r = &si->imageRect;
    if (r->offset.x < 0 || r->offset.y < 0 || r->extent.width <= 0 || r->extent.height <= 0 || r->offset.x + r->extent.width > c->w || r->offset.y + r->extent.height > c->h)
        xrmock_error("%s: image rect %d,%d %dx%d outside sc%d (%dx%d)", what, r->offset.x, r->offset.y, r->extent.width, r->extent.height, id, c->w, c->h);
    if ((int)si->imageArrayIndex >= c->arraySize) xrmock_error("%s: array index %u of sc%d with %d layers", what, si->imageArrayIndex, id, c->arraySize);
    return c;
}
static void shot(int frame, Chain* c, const XrSwapchainSubImage* si, const char* name) {
    if (!c || c->lastReleased < 0) return;
    char path[512], stats[160] = "";
    snprintf(path, sizeof(path), "%s/f%04d_%s.png", gShotDir, frame, name);
    int rc = mockvk_dump_png(c->images, c->lastReleased, si->imageArrayIndex, si->imageRect.offset.x, si->imageRect.offset.y, si->imageRect.extent.width,
                             si->imageRect.extent.height, path, stats, sizeof(stats));
    trace("shot %s sc%d idx=%d %s %s", name, chainId(si->swapchain), c->lastReleased, rc ? "FAILED" : "ok", stats);
    if (rc) warnf("could not dump %s", path);
}
static int sane(const XrPosef* p) {
    float n = p->orientation.x * p->orientation.x + p->orientation.y * p->orientation.y + p->orientation.z * p->orientation.z + p->orientation.w * p->orientation.w;
    return fabsf(n - 1.0f) < 0.01f;
}
static int fovOk(const XrFovf* f) {
    return f->angleLeft < f->angleRight && f->angleDown < f->angleUp && f->angleLeft > -1.5707f && f->angleRight < 1.5707f && f->angleDown > -1.5707f && f->angleUp < 1.5707f;
}

// MOCK_XR_SHOT_VIEW: the left eye's view of the layers (a check of where quad layers land: menus, lasers)
static float srgbToLin(uint8_t v) {
    float s = v / 255.0f;
    return s <= 0.04045f ? s / 12.92f : powf((s + 0.055f) / 1.055f, 2.4f);
}
static void compositeView(int frame, const XrFrameEndInfo* ei) {
    const XrCompositionLayerProjection* proj = NULL;
    for (uint32_t i = 0; i < ei->layerCount && !proj; i++)
        if (ei->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) proj = (const XrCompositionLayerProjection*)ei->layers[i];
    if (!proj || !proj->viewCount || !spaceOf(proj->space)) return;
    const XrCompositionLayerProjectionView* pv = &proj->views[0];
    Chain* pc = chainOf(pv->subImage.swapchain);
    if (!pc || pc->lastReleased < 0) return;
    int W = pv->subImage.imageRect.extent.width, H = pv->subImage.imageRect.extent.height, OW = W / 2, OH = H / 2;
    uint8_t* eye = mockvk_read_rgba(pc->images, pc->lastReleased, pv->subImage.imageArrayIndex, W, H);
    if (!eye) return;
    double ts = (double)(ei->displayTime - gT0) / 1e9;
    Pose cam = pcompose(spaceInStage(spaceOf(proj->space), ts), fromXr(pv->pose));
    float* acc = malloc(sizeof(float) * 3 * (size_t)OW * OH);
    for (int y = 0; y < OH; y++)
        for (int x = 0; x < OW; x++)
            for (int c = 0; c < 3; c++) acc[3 * (y * OW + x) + c] = srgbToLin(eye[4 * ((2 * y) * W + 2 * x) + c]);
    free(eye);
    float tl = tanf(pv->fov.angleLeft), tr = tanf(pv->fov.angleRight), tu = tanf(pv->fov.angleUp), td = tanf(pv->fov.angleDown);
    for (uint32_t i = 0; i < ei->layerCount; i++) {
        if (ei->layers[i]->type != XR_TYPE_COMPOSITION_LAYER_QUAD) continue;
        const XrCompositionLayerQuad* q = (const XrCompositionLayerQuad*)ei->layers[i];
        if (q->eyeVisibility == XR_EYE_VISIBILITY_RIGHT) continue;
        Chain* c = chainOf(q->subImage.swapchain);
        if (!c || c->lastReleased < 0 || !spaceOf(q->space)) continue;
        int iw = q->subImage.imageRect.extent.width, ih = q->subImage.imageRect.extent.height;
        int ix = q->subImage.imageRect.offset.x, iy = q->subImage.imageRect.offset.y, stride = ix + iw;  // (read from 0,0)
        uint8_t* img = mockvk_read_rgba(c->images, c->lastReleased, q->subImage.imageArrayIndex, stride, iy + ih);
        if (!img) continue;
        Pose qp = pcompose(spaceInStage(spaceOf(q->space), ts), fromXr(q->pose));
        Q qi = qconj(qp.q);
        XrVector3f o0 = {cam.p.x - qp.p.x, cam.p.y - qp.p.y, cam.p.z - qp.p.z};
        XrVector3f o = qrot(qi, o0);
        int blend = (q->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) != 0;
        for (int y = 0; y < OH; y++)
            for (int x = 0; x < OW; x++) {
                XrVector3f dc = {tl + (tr - tl) * (x + 0.5f) / OW, tu + (td - tu) * (y + 0.5f) / OH, -1};
                XrVector3f d = qrot(qi, qrot(cam.q, dc));
                if (fabsf(d.z) < 1e-7f) continue;
                float t = -o.z / d.z;
                if (t <= 0) continue;
                float u = (o.x + d.x * t) / q->size.width + 0.5f, v = 0.5f - (o.y + d.y * t) / q->size.height;
                if (u < 0 || u >= 1 || v < 0 || v >= 1) continue;
                const uint8_t* s = img + 4 * ((iy + (int)(v * ih)) * stride + ix + (int)(u * iw));
                float a = blend ? s[3] / 255.0f : 1;
                float* p = acc + 3 * (y * OW + x);
                for (int k = 0; k < 3; k++) p[k] = srgbToLin(s[k]) + p[k] * (1 - a);
            }
        free(img);
    }
    uint8_t* out = malloc(4 * (size_t)OW * OH);
    for (size_t k = 0; k < (size_t)OW * OH; k++) {
        for (int c = 0; c < 3; c++) {
            float l = acc[3 * k + c];
            l = l < 0 ? 0 : l > 1 ? 1 : l;
            float sv = l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1 / 2.4f) - 0.055f;
            out[4 * k + c] = (uint8_t)(sv * 255 + 0.5f);
        }
        out[4 * k + 3] = 255;
    }
    char path[512];
    snprintf(path, sizeof path, "%s/f%04d_view.png", gShotDir, frame);
    int rc = png_write_rgba(path, out, OW, OH);
    trace("shot view %s", rc ? "FAILED" : "ok");
    free(acc), free(out);
}

static XrResult XRAPI_CALL mEndFrame(XrSession s, const XrFrameEndInfo* ei) {
    (void)s;
    if (!gSessionRunning) return XR_ERROR_SESSION_NOT_RUNNING;
    if (!gBeginPending) {
        xrmock_error("xrEndFrame without xrBeginFrame");
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    static Stall stall;
    double stall_ms = stallDue(&stall, "MOCK_XR_QUEUE_STALL");
    if (stall_ms > 0 && mockvk_queue_stall(stall_ms) != 0) xrmock_error("MOCK_XR_QUEUE_STALL: no stall (no queue or timeline semaphores)");
    int64_t end = nowNs();
    int frame = gBeginRec.id, want = shotWanted(frame), wantEyes = want || gShotCarry;
    char req[400] = "";  // (MOCK_XR_SHOT_REQ: this frame's projection images to that prefix)
    if (gShotReq && gShotReqWait < 0) {
        FILE* f = fopen(gShotReq, "r");
        if (f) {
            if (fgets(gShotReqPath, sizeof(gShotReqPath), f)) gShotReqPath[strcspn(gShotReqPath, "\r\n")] = 0, gShotReqWait = getenv("MOCK_XR_SHOT_REQ_DELAY") ? atoi(getenv("MOCK_XR_SHOT_REQ_DELAY")) : 4;
            fclose(f);
            remove(gShotReq);
        }
    }
    if (gShotReqWait >= 0 && gShotReqWait-- == 0) snprintf(req, sizeof(req), "%s", gShotReqPath);
    if (ei->displayTime != gBeginRec.predicted) warnf("xrEndFrame displayTime differs from the predicted time of its xrWaitFrame (%+.3f ms)", (double)(ei->displayTime - gBeginRec.predicted) / 1e6);
    if (ei->environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE) xrmock_error("xrEndFrame blend mode %d not offered", (int)ei->environmentBlendMode);
    char buf[1024] = "";
    XrResult result = XR_SUCCESS;
    int nproj = 0, nquad = 0, nblack = 0;
    for (uint32_t i = 0; i < ei->layerCount; i++) {
        const XrCompositionLayerBaseHeader* l = ei->layers[i];
        char t[256], nm[64];
        // (a projection layer whose views are 16 px or less is Black Frame Insertion's black image, LARECOMP_XR_BFI_DARK:
        // counted as black, not as a picture, and left out of the shift / flicker probes and the shots)
        int black = l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && ((const XrCompositionLayerProjection*)l)->viewCount &&
                     ((const XrCompositionLayerProjection*)l)->views[0].subImage.imageRect.extent.width <= 16;
        nproj += l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && !black, nquad += l->type == XR_TYPE_COMPOSITION_LAYER_QUAD;
        nblack += black;
        if (black) { strcat(buf, " black"); continue; }
        if (!spaceOf(l->space)) {
            xrmock_error("layer %u: space handle invalid", i);
            result = XR_ERROR_HANDLE_INVALID;
            continue;
        }
        if (l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            const XrCompositionLayerProjection* p = (const XrCompositionLayerProjection*)l;
            checkPoses(p, ei->displayTime);
            shiftLayer(frame, p, ei->displayTime, gLastLocated);
            flickLayer(frame, p, ei->displayTime, gLastLocated);
            snprintf(t, sizeof(t), " proj[flags=%llx", (unsigned long long)p->layerFlags);
            strcat(buf, t);
            for (uint32_t v = 0; v < p->viewCount; v++) {
                const XrCompositionLayerProjectionView* pv = &p->views[v];
                if (!sane(&pv->pose)) xrmock_error("layer %u view %u: orientation not normalised", i, v);
                if (!fovOk(&pv->fov)) xrmock_error("layer %u view %u: fov out of range", i, v);
                snprintf(nm, sizeof(nm), "layer %u view %u", i, v);
                Chain* c = checkSub(&pv->subImage, nm);
                int depth = 0;
                for (const XrBaseInStructure* n = (const XrBaseInStructure*)pv->next; n; n = n->next) {
                    if (n->type == XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR) {
                        const XrCompositionLayerDepthInfoKHR* d = (const XrCompositionLayerDepthInfoKHR*)n;
                        if (d->minDepth > d->maxDepth || d->nearZ == d->farZ) xrmock_error("layer %u view %u: bad depth info", i, v);
                        Chain* dc = checkSub(&d->subImage, nm);
                        depth = dc ? 1 : 0;
                    }
                }
                snprintf(t, sizeof(t), " sc%d:%dx%d%s", c ? chainId(pv->subImage.swapchain) : -1, pv->subImage.imageRect.extent.width, pv->subImage.imageRect.extent.height,
                         depth ? "+depth" : "");
                strcat(buf, t);
                if (wantEyes) {
                    snprintf(nm, sizeof(nm), "proj%u_eye%u", i, v);
                    shot(frame, c, &pv->subImage, nm);
                }
                if (req[0] && c && c->lastReleased >= 0) {
                    char path[512], stats[160] = "";
                    snprintf(path, sizeof(path), "%s_eye%u.png", req, v);
                    int rc = mockvk_dump_png(c->images, c->lastReleased, pv->subImage.imageArrayIndex, pv->subImage.imageRect.offset.x,
                                             pv->subImage.imageRect.offset.y, pv->subImage.imageRect.extent.width, pv->subImage.imageRect.extent.height,
                                             path, stats, sizeof(stats));
                    trace("shot (asked) %s %s %s", path, rc ? "FAILED" : "ok", stats);
                }
            }
            strcat(buf, "]");
        } else if (l->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            const XrCompositionLayerQuad* q = (const XrCompositionLayerQuad*)l;
            if (!sane(&q->pose)) xrmock_error("layer %u quad: orientation not normalised", i);
            if (!(q->size.width > 0 && q->size.height > 0)) xrmock_error("layer %u quad: size %gx%g", i, q->size.width, q->size.height);
            snprintf(nm, sizeof(nm), "layer %u quad", i);
            Chain* c = checkSub(&q->subImage, nm);
            snprintf(t, sizeof(t), " quad[sc%d:%dx%d eye=%d]", c ? chainId(q->subImage.swapchain) : -1, q->subImage.imageRect.extent.width, q->subImage.imageRect.extent.height,
                     (int)q->eyeVisibility);
            strcat(buf, t);
            if (wantEyes) {
                snprintf(nm, sizeof(nm), "quad%u", i);
                shot(frame, c, &q->subImage, nm);
            }
        } else {
            snprintf(t, sizeof(t), " layer%d", (int)l->type);
            strcat(buf, t);
        }
    }
    if (want && getenv("MOCK_XR_SHOT_VIEW")) compositeView(frame, ei);
    gShotCarry = wantEyes && !nproj;
    if (req[0] && !nproj) gShotReqWait = 0;  // (a frame without a projection layer, a dark one: the next frame's then)
    // (MOCK_XR_SHIFT) every ended frame, with or without a projection layer ("disp" only comes with one): its layers
    if (gShift) fprintf(gShift, "end frame=%d t=%.4f proj=%d quads=%d black=%d\n", frame, (double)(ei->displayTime - gT0) / 1e9, nproj, nquad, nblack);
    double margin = (double)(gBeginRec.predicted - end) / 1e6;
    double deadline = gDeadlineMs >= 0 ? gDeadlineMs : (double)gPeriod / 2e6;
    int late = margin < deadline;
    if (late) gLate++;
    if (margin < gMargins[0]) gMargins[0] = margin;
    if (margin > gMargins[1]) gMargins[1] = margin;
    if (gNEnd < MAXSAMPLES) gBeginEnd[gNEnd++] = (float)((double)(end - gBeginRec.begin) / 1e6);
    gEnded++;
    if (gTiming)
        fprintf(gTiming, "%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%u,%d,%d\n", frame, msSince(gBeginRec.waitCall), msSince(gBeginRec.waitRet),
                (double)(gBeginRec.waitRet - gBeginRec.waitCall) / 1e6, msSince(gBeginRec.predicted), (double)gPeriod / 1e6, msSince(gBeginRec.begin), msSince(end),
                (double)(end - gBeginRec.begin) / 1e6, margin, ei->layerCount, gBeginRec.skipped, late);
    gBeginPending = 0;
    trace("endFrame layers=%u%s", ei->layerCount, buf);
    return result;
}

// ---- paths, actions, input (inert) ----------------------------------------
static XrResult XRAPI_CALL mStringToPath(XrInstance i, const char* s, XrPath* p) {
    (void)i;
    for (int k = 0; k < gPathCount; k++)
        if (!strcmp(gPathStr[k], s)) { *p = gPaths[k]; return XR_SUCCESS; }
    if (gPathCount >= 512) return XR_ERROR_LIMIT_REACHED;
    strncpy(gPathStr[gPathCount], s, 127);
    gPaths[gPathCount] = (XrPath)(5000 + gPathCount);
    *p = gPaths[gPathCount++];
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mPathToString(XrInstance i, XrPath p, uint32_t cap, uint32_t* len, char* buf) {
    (void)i;
    for (int k = 0; k < gPathCount; k++)
        if (gPaths[k] == p) {
            *len = (uint32_t)strlen(gPathStr[k]) + 1;
            if (cap == 0) return XR_SUCCESS;
            if (cap < *len) return XR_ERROR_SIZE_INSUFFICIENT;
            memcpy(buf, gPathStr[k], *len);
            return XR_SUCCESS;
        }
    return XR_ERROR_PATH_INVALID;
}
// Actions: created, bound and attached with the OpenXR rules (nothing changes after the attach, a bound path has to be
// an input of the profile), synced, and scripted: MOCK_XR_INPUT="t0-t1:path[=v[,v]];..." holds that input path from t0
// to t1 seconds after xrBeginSession (a button: no value or 1; a float: =0.8; a thumbstick: =x,y). An action reports
// the scripted input on any path it is bound to, as of the last xrSyncActions. Haptic pulses go to the trace.
typedef struct { char name[64]; XrActionType type; int set; XrPath bind[24]; int prof[24]; int nbind; XrBool32 b; float f, x, y; } MAction;
typedef struct { char name[64]; int attached; } MSet;
typedef struct { double t0, t1; char path[128]; float v[2]; int nv; } MScript;
static MAction gAct[96];
static MSet gSets[8];
static int gAttachedAll = 0;
static MScript gScript[64];
static int gScriptCount = 0, gScriptLoaded = 0;
static const char* const kFrameInputs[] = {
    "a/click", "b/click", "x/click", "y/click", "menu/click", "view/click", "dpad_up/click", "dpad_down/click", "dpad_left/click", "dpad_right/click",
    "thumbstick", "thumbstick/click", "trigger/value", "squeeze/value", "grip/value", "bumper/click", "aim/pose", "grip/pose", "haptic"};

// /interaction_profiles/oculus/touch_controller (xr.xml): per hand, the right system button left out (the runtime's)
static const char* const kTouchLeft[] = {"x/click", "x/touch", "y/click", "y/touch", "menu/click"};
static const char* const kTouchRight[] = {"a/click", "a/touch", "b/click", "b/touch"};
static const char* const kTouchBoth[] = {"squeeze/value", "trigger/value", "trigger/touch", "thumbstick", "thumbstick/x", "thumbstick/y",
                                          "thumbstick/click", "thumbstick/touch", "thumbrest/touch", "grip/pose", "aim/pose", "haptic"};
static int inList(const char* in, const char* const* l, unsigned n) {
    for (unsigned c = 0; c < n; c++) if (!strcmp(in, l[c])) return 1;
    return 0;
}
#define IN_LIST(in, l) inList(in, l, sizeof l / sizeof *l)
// the profiles suggested (an index per binding), the one in use (-1: none yet), a switch at gProfileAt seconds
static char gProfName[8][96];
static int gProfCount = 0, gProfActive = -1, gProfNext = -1;
static double gProfAt = -1;
static int profileIndex(const char* name) {
    for (int k = 0; k < gProfCount; k++) if (!strcmp(gProfName[k], name)) return k;
    if (gProfCount >= 8) return -1;
    snprintf(gProfName[gProfCount], sizeof gProfName[0], "%s", name);
    return gProfCount++;
}
static int profileByShortName(const char* n) {  // frame / touch -> a suggested profile's index (-1: not suggested)
    const char* full = !strncmp(n, "touch", 5) ? "/interaction_profiles/oculus/touch_controller" : "/interaction_profiles/valve/frame_controller";
    for (int k = 0; k < gProfCount; k++) if (!strcmp(gProfName[k], full)) return k;
    return -1;
}

static const char* pathStr(XrPath p) {
    for (int k = 0; k < gPathCount; k++)
        if (gPaths[k] == p) return gPathStr[k];
    return NULL;
}
static void loadScript(void) {
    if (gScriptLoaded) return;
    gScriptLoaded = 1;
    const char* e = getenv("MOCK_XR_INPUT");
    if (!e) return;
    char* copy = strdup(e);
    char* save = NULL;
    for (char* tok = strtok_r(copy, ";", &save); tok && gScriptCount < 64; tok = strtok_r(NULL, ";", &save)) {
        MScript* m = &gScript[gScriptCount];
        char path[128] = "";
        char vals[64] = "";
        double t0, t1;
        char* eq = strchr(tok, '=');
        if (eq) { snprintf(vals, sizeof vals, "%s", eq + 1); *eq = 0; }
        if (sscanf(tok, "%lf-%lf:%127s", &t0, &t1, path) != 3) { fprintf(stderr, "xrmock: MOCK_XR_INPUT: cannot read '%s'\n", tok); continue; }
        m->t0 = t0, m->t1 = t1, m->nv = 0;
        snprintf(m->path, sizeof m->path, "%s", path);
        if (vals[0]) m->nv = sscanf(vals, "%f,%f", &m->v[0], &m->v[1]);
        else m->v[0] = 1, m->nv = 1;
        gScriptCount++;
    }
    free(copy);
}
static XrResult XRAPI_CALL mCreateActionSet(XrInstance i, const XrActionSetCreateInfo* ci, XrActionSet* o) {
    (void)i;
    if (!ci->actionSetName[0]) return XR_ERROR_NAME_INVALID;
    for (int k = 0; k < gSetCount; k++) if (!strcmp(gSets[k].name, ci->actionSetName)) return XR_ERROR_NAME_DUPLICATED;
    if (gSetCount >= 8) return XR_ERROR_LIMIT_REACHED;
    snprintf(gSets[gSetCount].name, sizeof gSets[0].name, "%s", ci->actionSetName);
    *o = (XrActionSet)(uintptr_t)(3 + gSetCount);
    trace("createActionSet %s", ci->actionSetName);
    gSetCount++;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mCreateAction(XrActionSet s, const XrActionCreateInfo* ci, XrAction* o) {
    int set = (int)(uintptr_t)s - 3;
    if (set < 0 || set >= gSetCount) return XR_ERROR_HANDLE_INVALID;
    if (gSets[set].attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    if (gActionCount >= 96) return XR_ERROR_LIMIT_REACHED;
    for (int k = 0; k < gActionCount; k++)
        if (gAct[k].set == set && !strcmp(gAct[k].name, ci->actionName)) return XR_ERROR_NAME_DUPLICATED;
    MAction* a = &gAct[gActionCount];
    memset(a, 0, sizeof *a);
    snprintf(a->name, sizeof a->name, "%s", ci->actionName);
    a->type = ci->actionType, a->set = set;
    *o = (XrAction)(uintptr_t)(200 + gActionCount++);
    return XR_SUCCESS;
}
static MAction* actionOf(XrAction h) {
    int k = (int)((uintptr_t)h - 200);
    return k >= 0 && k < gActionCount ? &gAct[k] : NULL;
}
static int actionIsGaze(XrAction h) {  // (bound to /user/eyes_ext/...: the eye gaze)
    MAction* a = actionOf(h);
    for (int k = 0; a && k < a->nbind; k++) {
        const char* ps = pathStr(a->bind[k]);
        if (ps && !strncmp(ps, "/user/eyes_ext/", 15)) return 1;
    }
    return 0;
}
static XrResult XRAPI_CALL mSuggest(XrInstance i, const XrInteractionProfileSuggestedBinding* b) {
    (void)i;
    const char* prof = pathStr(b->interactionProfile);
    if (!prof) return XR_ERROR_PATH_INVALID;
    int checked = !strcmp(prof, "/interaction_profiles/valve/frame_controller");
    int touch = !strcmp(prof, "/interaction_profiles/oculus/touch_controller");
    int pi = profileIndex(prof);
    for (uint32_t k = 0; k < b->countSuggestedBindings; k++) {
        const char* ps = pathStr(b->suggestedBindings[k].binding);
        MAction* a = actionOf(b->suggestedBindings[k].action);
        if (!a || !ps) { xrmock_error("suggestBindings %s: unknown action or path", prof); return XR_ERROR_HANDLE_INVALID; }
        if (gSets[a->set].attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
        if (checked) {  // (the Frame profile: only the inputs SteamVR's profile has)
            int ok = 0;
            const char* in = !strncmp(ps, "/user/hand/left/input/", 22) ? ps + 22 : !strncmp(ps, "/user/hand/right/input/", 23) ? ps + 23 : NULL;
            if (!in && (!strcmp(ps, "/user/hand/left/output/haptic") || !strcmp(ps, "/user/hand/right/output/haptic"))) in = "haptic";
            if (in) for (unsigned c = 0; c < sizeof kFrameInputs / sizeof *kFrameInputs; c++) if (!strcmp(in, kFrameInputs[c])) ok = 1;
            if (!ok) { xrmock_error("suggestBindings %s: %s is not an input of the profile", prof, ps); return XR_ERROR_PATH_UNSUPPORTED; }
        }
        if (touch) {  // (the Touch profile: each hand's own inputs, xr.xml)
            int left = !strncmp(ps, "/user/hand/left/", 16), right = !strncmp(ps, "/user/hand/right/", 17);
            const char* in = left ? ps + 16 : right ? ps + 17 : "";
            if (!strncmp(in, "input/", 6)) in += 6;
            else if (!strcmp(in, "output/haptic")) in = "haptic";
            else in = "";
            int ok = (left || right) && (IN_LIST(in, kTouchBoth) || (left && IN_LIST(in, kTouchLeft)) || (right && IN_LIST(in, kTouchRight)));
            if (!ok) { xrmock_error("suggestBindings %s: %s is not an input of the profile", prof, ps); return XR_ERROR_PATH_UNSUPPORTED; }
        }
        if (a->nbind < 24) a->prof[a->nbind] = pi, a->bind[a->nbind++] = b->suggestedBindings[k].binding;
    }
    trace("suggestBindings %s n=%u", prof, b->countSuggestedBindings);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mAttach(XrSession s, const XrSessionActionSetsAttachInfo* a) {
    (void)s;
    if (gAttachedAll) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    for (uint32_t k = 0; k < a->countActionSets; k++) {
        int set = (int)(uintptr_t)a->actionSets[k] - 3;
        if (set < 0 || set >= gSetCount) return XR_ERROR_HANDLE_INVALID;
        gSets[set].attached = 1;
    }
    gAttachedAll = 1;
    {   // the profile in use: MOCK_XR_PROFILE, else the Frame's when suggested, else Touch, else the first suggested
        const char* e = getenv("MOCK_XR_PROFILE");
        int f = profileByShortName("frame"), t = profileByShortName("touch");
        gProfActive = e ? profileByShortName(e) : f >= 0 ? f : t >= 0 ? t : gProfCount ? 0 : -1;
        if (e && gProfActive < 0) xrmock_error("MOCK_XR_PROFILE=%s: the app suggested no bindings for it", e);
        const char* sw = e ? strchr(e, ',') : NULL;
        double at;
        char nm[16];
        if (sw && sscanf(sw + 1, "%lf:%15s", &at, nm) == 2) gProfAt = at, gProfNext = profileByShortName(nm);
        trace("profile in use %s", gProfActive >= 0 ? gProfName[gProfActive] : "none");
    }
    trace("attachActionSets sets=%u actions=%d", a->countActionSets, gActionCount);
    return XR_SUCCESS;
}
static int scriptState(const MAction* a, double t, float* v, int* nv) {  // a scripted input on one of its paths held at t
    for (int k = 0; k < gScriptCount; k++) {
        const MScript* m = &gScript[k];
        if (t < m->t0 || t >= m->t1) continue;
        for (int j = 0; j < a->nbind; j++) {
            const char* ps = pathStr(a->bind[j]);
            if (a->prof[j] >= 0 && a->prof[j] != gProfActive) continue;  // (another profile's binding: those controllers aren't there)
            if (ps && !strcmp(ps, m->path)) { v[0] = m->v[0], v[1] = m->nv > 1 ? m->v[1] : 0, *nv = m->nv; return 1; }
        }
    }
    return 0;
}
static XrResult XRAPI_CALL mSync(XrSession s, const XrActionsSyncInfo* in) {
    (void)s;
    if (!gAttachedAll) { xrmock_error("xrSyncActions before xrAttachSessionActionSets"); return XR_ERROR_ACTIONSET_NOT_ATTACHED; }
    if (gSessionState != XR_SESSION_STATE_FOCUSED) return XR_SESSION_NOT_FOCUSED;
    loadScript();
    double t = (double)(nowNs() - gT0) / 1e9;
    {   // the profile named once focused, and its switch
        static int named;
        if (!named) named = 1, pushState(EV_PROFILE);
        if (gProfAt >= 0 && t >= gProfAt) {
            gProfAt = -1, gProfActive = gProfNext, pushState(EV_PROFILE);
            trace("profile in use %s", gProfActive >= 0 ? gProfName[gProfActive] : "none");
        }
    }
    for (uint32_t k = 0; k < in->countActiveActionSets; k++) {
        int set = (int)(uintptr_t)in->activeActionSets[k].actionSet - 3;
        if (set < 0 || set >= gSetCount || !gSets[set].attached) { xrmock_error("xrSyncActions: action set not attached"); return XR_ERROR_ACTIONSET_NOT_ATTACHED; }
        for (int i = 0; i < gActionCount; i++) {
            MAction* a = &gAct[i];
            if (a->set != set) continue;
            float v[2] = {0, 0};
            int nv = 0, on = scriptState(a, t, v, &nv);
            XrBool32 b = on && v[0] > 0.5f;
            float f = on ? v[0] : 0, x = on ? v[0] : 0, y = on && nv > 1 ? v[1] : 0;
            if (a->type == XR_ACTION_TYPE_VECTOR2F_INPUT && on && nv < 2) x = v[0], y = 0;
            if ((b != a->b || f != a->f || x != a->x || y != a->y) && (a->type == XR_ACTION_TYPE_BOOLEAN_INPUT || a->type == XR_ACTION_TYPE_FLOAT_INPUT || a->type == XR_ACTION_TYPE_VECTOR2F_INPUT))
                trace("input %s = %.2f %.2f,%.2f", a->name, a->type == XR_ACTION_TYPE_BOOLEAN_INPUT ? (float)b : f, x, y);
            a->b = b, a->f = f, a->x = x, a->y = y;
        }
    }
    gSyncs++;
    return XR_SUCCESS;
}
static MAction* stateAction(const XrActionStateGetInfo* g, XrActionType want) {
    MAction* a = actionOf(g->action);
    if (!a) return NULL;
    if (!gSets[a->set].attached) { xrmock_error("xrGetActionState for an action of a set that is not attached"); return NULL; }
    if (a->type != want) { xrmock_error("xrGetActionState of %s with the wrong type", a->name); return NULL; }
    if (!gSyncs) warnf("xrGetActionState before the first xrSyncActions");
    return a;
}
static XrResult XRAPI_CALL mGetBool(XrSession s, const XrActionStateGetInfo* g, XrActionStateBoolean* o) {
    (void)s;
    MAction* a = stateAction(g, XR_ACTION_TYPE_BOOLEAN_INPUT);
    if (!a) return XR_ERROR_ACTION_TYPE_MISMATCH;
    o->isActive = a->nbind > 0 && gSyncs > 0;
    o->currentState = o->isActive ? a->b : XR_FALSE;
    o->changedSinceLastSync = XR_FALSE, o->lastChangeTime = 0;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mGetFloat(XrSession s, const XrActionStateGetInfo* g, XrActionStateFloat* o) {
    (void)s;
    MAction* a = stateAction(g, XR_ACTION_TYPE_FLOAT_INPUT);
    if (!a) return XR_ERROR_ACTION_TYPE_MISMATCH;
    o->isActive = a->nbind > 0 && gSyncs > 0;
    o->currentState = o->isActive ? a->f : 0;
    o->changedSinceLastSync = XR_FALSE, o->lastChangeTime = 0;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mGetVec2(XrSession s, const XrActionStateGetInfo* g, XrActionStateVector2f* o) {
    (void)s;
    MAction* a = stateAction(g, XR_ACTION_TYPE_VECTOR2F_INPUT);
    if (!a) return XR_ERROR_ACTION_TYPE_MISMATCH;
    o->isActive = a->nbind > 0 && gSyncs > 0;
    o->currentState.x = o->isActive ? a->x : 0, o->currentState.y = o->isActive ? a->y : 0;
    o->changedSinceLastSync = XR_FALSE, o->lastChangeTime = 0;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mGetPose(XrSession s, const XrActionStateGetInfo* g, XrActionStatePose* o) { (void)s; (void)g; o->isActive = XR_TRUE; return XR_SUCCESS; }
static int handOf(XrPath p) {
    const char* ps = pathStr(p);
    return ps && strstr(ps, "left") ? 0 : ps && strstr(ps, "right") ? 1 : -1;
}
static XrResult XRAPI_CALL mHaptic(XrSession s, const XrHapticActionInfo* h, const XrHapticBaseHeader* b) {
    (void)s;
    MAction* a = actionOf(h->action);
    if (!a || a->type != XR_ACTION_TYPE_VIBRATION_OUTPUT) { xrmock_error("xrApplyHapticFeedback with an action that is not a vibration output"); return XR_ERROR_ACTION_TYPE_MISMATCH; }
    if (!gAttachedAll) { xrmock_error("xrApplyHapticFeedback before the action sets are attached"); return XR_ERROR_ACTIONSET_NOT_ATTACHED; }
    if (b->type != XR_TYPE_HAPTIC_VIBRATION) return XR_ERROR_VALIDATION_FAILURE;
    const XrHapticVibration* v = (const XrHapticVibration*)b;
    int hand = handOf(h->subactionPath);
    if (v->amplitude < 0 || v->amplitude > 1) xrmock_error("haptic amplitude %.2f outside 0..1", v->amplitude);
    if (hand >= 0) gHaptics[hand]++;
    trace("haptic hand=%s amplitude=%.2f duration_ms=%.0f frequency=%.0f", hand == 0 ? "left" : hand == 1 ? "right" : "?", v->amplitude, (double)v->duration / 1e6, v->frequency);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mHapticStop(XrSession s, const XrHapticActionInfo* h) {
    (void)s;
    int hand = handOf(h->subactionPath);
    gHapticStops++;
    trace("hapticStop hand=%s", hand == 0 ? "left" : hand == 1 ? "right" : "?");
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mDestroyActionSet(XrActionSet s) { (void)s; return XR_SUCCESS; }
static XrResult XRAPI_CALL mGetProfile(XrSession s, XrPath p, XrInteractionProfileState* o) {
    (void)s;
    const char* hand = pathStr(p);
    if (!hand || (strcmp(hand, "/user/hand/left") && strcmp(hand, "/user/hand/right"))) { o->interactionProfile = XR_NULL_PATH; return XR_SUCCESS; }
    if (gProfActive < 0) { o->interactionProfile = XR_NULL_PATH; return XR_SUCCESS; }
    return mStringToPath(XR_NULL_HANDLE, gProfName[gProfActive], &o->interactionProfile);
}

// ---- refresh rate, perf, time conversion ----------------------------------
static XrResult XRAPI_CALL mReqRefresh(XrSession s, float hz) { (void)s; trace("requestRefreshRate %.0f", hz); return XR_SUCCESS; }
static XrResult XRAPI_CALL mEnumRefresh(XrSession s, uint32_t cap, uint32_t* count, float* r) {
    (void)s;
    float now = (float)(1e9 / (double)gPeriod);  // (72 / 90 / 120, and the rate it runs at when that is another)
    int extra = fabsf(now - 72) > 0.5f && fabsf(now - 90) > 0.5f && fabsf(now - 120) > 0.5f;
    *count = 3 + extra;
    if (cap) { r[0] = 72; r[1] = 90; r[2] = 120; if (extra && cap > 3) r[3] = roundf(now); }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL mGetRefresh(XrSession s, float* hz) { (void)s; *hz = (float)(1e9 / (double)gPeriod); return XR_SUCCESS; }
static XrResult XRAPI_CALL mPerfLevel(XrSession s, XrPerfSettingsDomainEXT d, XrPerfSettingsLevelEXT l) { (void)s; (void)d; (void)l; return XR_SUCCESS; }
static XrResult XRAPI_CALL mTimespecToTime(XrInstance i, const struct timespec* ts, XrTime* t) { (void)i; *t = (int64_t)ts->tv_sec * 1000000000ll + ts->tv_nsec; return XR_SUCCESS; }
static XrResult XRAPI_CALL mTimeToTimespec(XrInstance i, XrTime t, struct timespec* ts) { (void)i; ts->tv_sec = (time_t)(t / 1000000000ll); ts->tv_nsec = (long)(t % 1000000000ll); return XR_SUCCESS; }

typedef struct { const char* name; PFN_xrVoidFunction fn; } Entry;
#define E(n, f) {n, (PFN_xrVoidFunction)f}
static const Entry kTable[] = {
    E("xrEnumerateInstanceExtensionProperties", mEnumExt), E("xrCreateInstance", mCreateInstance), E("xrDestroyInstance", mDestroyInstance),
    E("xrGetInstanceProperties", mGetInstanceProps), E("xrResultToString", mResultToString), E("xrGetSystem", mGetSystem), E("xrGetSystemProperties", mGetSystemProps),
    E("xrCreateSession", mCreateSession), E("xrDestroySession", mDestroySession), E("xrEnumerateReferenceSpaces", mEnumRefSpaces),
    E("xrCreateReferenceSpace", mCreateRefSpace), E("xrCreateActionSpace", mCreateActionSpace), E("xrDestroySpace", mDestroySpace), E("xrLocateSpace", mLocateSpace),
    E("xrGetReferenceSpaceBoundsRect", mGetBounds), E("xrEnumerateViewConfigurations", mEnumViewConfigs), E("xrGetViewConfigurationProperties", mViewConfigProps),
    E("xrEnumerateViewConfigurationViews", mEnumViewConfigViews), E("xrEnumerateEnvironmentBlendModes", mEnumBlend), E("xrEnumerateSwapchainFormats", mEnumFormats),
    E("xrCreateSwapchain", mCreateSwapchain), E("xrDestroySwapchain", mDestroySwapchain), E("xrEnumerateSwapchainImages", mEnumSwapImages),
    E("xrAcquireSwapchainImage", mAcquire), E("xrWaitSwapchainImage", mWaitImage), E("xrReleaseSwapchainImage", mRelease), E("xrBeginSession", mBeginSession),
    E("xrEndSession", mEndSession), E("xrRequestExitSession", mRequestExit), E("xrPollEvent", mPollEvent), E("xrWaitFrame", mWaitFrame), E("xrBeginFrame", mBeginFrame),
    E("xrEndFrame", mEndFrame), E("xrLocateViews", mLocateViews), E("xrStringToPath", mStringToPath), E("xrPathToString", mPathToString),
    E("xrCreateActionSet", mCreateActionSet), E("xrCreateAction", mCreateAction), E("xrSuggestInteractionProfileBindings", mSuggest),
    E("xrAttachSessionActionSets", mAttach), E("xrSyncActions", mSync), E("xrGetActionStateBoolean", mGetBool), E("xrGetActionStateFloat", mGetFloat),
    E("xrGetActionStateVector2f", mGetVec2), E("xrGetActionStatePose", mGetPose), E("xrApplyHapticFeedback", mHaptic), E("xrStopHapticFeedback", mHapticStop),
    E("xrGetCurrentInteractionProfile", mGetProfile), E("xrDestroyActionSet", mDestroyActionSet), E("xrRequestDisplayRefreshRateFB", mReqRefresh), E("xrEnumerateDisplayRefreshRatesFB", mEnumRefresh),
    E("xrGetDisplayRefreshRateFB", mGetRefresh), E("xrPerfSettingsSetPerformanceLevelEXT", mPerfLevel), E("xrConvertTimespecTimeToTimeKHR", mTimespecToTime),
    E("xrConvertTimeToTimespecTimeKHR", mTimeToTimespec),
};

static void init(void) {
    static int done;
    if (done) return;
    done = 1;
    const char* v;
    if ((v = getenv("MOCK_XR_TRACE"))) gTrace = fopen(v, "w");
    if ((v = getenv("MOCK_XR_SHIFT"))) gShift = fopen(v, "w");
    if ((v = getenv("MOCK_XR_SHIFT_REF"))) gShiftRef = atof(v);
    if ((v = getenv("MOCK_XR_SHIFT_PROBE"))) gShiftProbe = atoi(v) != 0;
    if ((v = getenv("MOCK_XR_SHIFT_DUMP"))) gDumpDir = v;
    if ((v = getenv("MOCK_XR_FLICK")) && *v) gFlickDir = v;
    if ((v = getenv("MOCK_XR_FLICK_AT"))) sscanf(v, "%lf,%lf", &gFlickFrom, &gFlickTo);
    if ((v = getenv("MOCK_XR_FLICK_SHIFT"))) gFlickShift = atoi(v) < 1 ? 1 : atoi(v) > 4 ? 4 : atoi(v);
    if ((v = getenv("MOCK_XR_FLICK_BG"))) gFlickBg = atoi(v) < 0 ? -1 : atoi(v) > 255 ? 255 : atoi(v);
    if ((v = getenv("MOCK_XR_FLICK_EYES"))) gFlickEyes = !strcmp(v, "0") ? 1 : !strcmp(v, "1") ? 2 : 3;
    if ((v = getenv("MOCK_XR_SHIFT_DUMP_AT"))) sscanf(v, "%lf,%lf", &gDumpFrom, &gDumpTo);
    if ((v = getenv("MOCK_XR_PREDICT")) && !strncmp(v, "extrap", 6)) gPredictH = v[6] == ',' && atof(v + 7) > 0 ? atof(v + 7) / 1e3 : 0.010;
    if ((v = getenv("MOCK_XR_TIMING"))) {
        gTiming = fopen(v, "w");
        if (gTiming)
            fprintf(gTiming, "# frame,wait_call_ms,wait_return_ms,wait_block_ms,predicted_display_ms,period_ms,begin_ms,end_ms,begin_to_end_ms,end_margin_ms,layers,refreshes_lost,late"
                             " (times in ms from xrBeginSession; end_margin = predicted display time minus the xrEndFrame call)\n");
    }
    if ((v = getenv("MOCK_XR_HZ")) && atof(v) > 0) gPeriod = (int64_t)(1e9 / atof(v));
    if ((v = getenv("MOCK_XR_PIPELINE")) && atoi(v) > 0) gPipeline = atoi(v);
    if ((v = getenv("MOCK_XR_DEADLINE_MS"))) gDeadlineMs = atof(v);
    if ((v = getenv("MOCK_XR_FRAMES"))) gMaxFrames = atoi(v);
    if ((v = getenv("MOCK_XR_EYE_SIZE"))) sscanf(v, "%dx%d", &gEyeW, &gEyeH);
    if ((v = getenv("MOCK_XR_IPD"))) gIpd = (float)atof(v);
    if ((v = getenv("MOCK_XR_FOV"))) {
        float l, r, u, d;
        if (sscanf(v, "%f,%f,%f,%f", &l, &r, &u, &d) == 4) gFov = gFovR = (XrFovf){l * D2R, r * D2R, u * D2R, d * D2R};
    }
    if ((v = getenv("MOCK_XR_FOV_RIGHT"))) {
        float l, r, u, d;
        if (!strcmp(v, "mirror")) gFovR = (XrFovf){-gFov.angleRight, -gFov.angleLeft, gFov.angleUp, gFov.angleDown};
        else if (sscanf(v, "%f,%f,%f,%f", &l, &r, &u, &d) == 4) gFovR = (XrFovf){l * D2R, r * D2R, u * D2R, d * D2R};
    }
    if ((v = getenv("MOCK_XR_FOV_FLIP"))) gFovFlip = (float)atof(v);
    if ((v = getenv("MOCK_XR_CANT"))) gCant = (float)atof(v) * D2R;
    if ((v = getenv("MOCK_XR_SHOT"))) snprintf(gShotSpec, sizeof(gShotSpec), "%s", v);
    if ((v = getenv("MOCK_XR_SHOT_DIR"))) gShotDir = v;
    if ((v = getenv("MOCK_XR_SHOT_REQ")) && *v) gShotReq = v;
    if ((v = getenv("MOCK_XR_VK_MAX"))) {
        unsigned a = 1, b = 3;
        if (sscanf(v, "%u.%u", &a, &b) == 2) mockvk_set_max_api(a, b);
    }
    loadPose(getenv("MOCK_XR_POSE"));
    gIntervals = (float*)malloc(sizeof(float) * MAXSAMPLES);
    gBeginEnd = (float*)malloc(sizeof(float) * MAXSAMPLES);
    const char* list = getenv("MOCK_XR_EXTENSIONS");
    if (list) {
        char* copy = strdup(list);
        for (char* tok = strtok(copy, ","); tok && gExtCount < 64; tok = strtok(NULL, ",")) strcpy(gExtNames[gExtCount++], tok);
        free(copy);
    } else {
        // What SteamVR offers on the Frame, to the best of our knowledge (widen with MOCK_XR_EXTENSIONS).
        const char* exts[] = {"XR_KHR_vulkan_enable2", "XR_KHR_convert_timespec_time", "XR_FB_display_refresh_rate", "XR_EXT_performance_settings",
                              "XR_VALVE_frame_controller_interaction", "XR_KHR_composition_layer_depth", "XR_EXT_eye_gaze_interaction"};
        for (unsigned i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) strcpy(gExtNames[gExtCount++], exts[i]);
    }
}

static XRAPI_ATTR XrResult XRAPI_CALL mockGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* fn) {
    (void)instance;
    init();
    for (unsigned i = 0; i < sizeof(kTable) / sizeof(kTable[0]); i++) {
        if (!strcmp(kTable[i].name, name)) {
            *fn = kTable[i].fn;
            return XR_SUCCESS;
        }
    }
    PFN_xrVoidFunction f = mockvk_get_proc(name);
    if (f) {
        *fn = f;
        return XR_SUCCESS;
    }
    *fn = NULL;
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

__attribute__((visibility("default"))) XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo* li, XrNegotiateRuntimeRequest* rr) {
    (void)li;
    init();
    rr->runtimeInterfaceVersion = 1;
    rr->runtimeApiVersion = XR_CURRENT_API_VERSION;
    rr->getInstanceProcAddr = mockGetInstanceProcAddr;
    return XR_SUCCESS;
}
