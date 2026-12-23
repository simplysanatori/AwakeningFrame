// The VR in-betweens' times (LARECOMP_XR_INBETWEEN_MOTION=1; runtime/nvn/interp.c "moving things at each refresh's own
// time"): in-between k of a frame shown for n refreshes shows the world k / (n - 1) of the way from the frame's own images'
// time to the frame, so its last one the frame itself: at 90 Hz with the game at 60 the only one.
//   LARECOMP_XR_INBETWEEN_MOTION_SHOT=<frame>[,<frame>...]:<dir> (a test) the eye outputs of that frame's first
//   in-between, drawn as it is without this (plain) and at 1, 0.5 and 0, all for the same views: <dir>/stereo_<n>_eye<e>.png,
//   n = frame * 10 + 9 (the frame's own images), 0 (plain), 1 (t 1), 2 (0.5), 3 (0), 4 (the own images' time)
#include <stdio.h>
#include <stdlib.h>

#include "../../rt.h"
#include "../interp.h"
#include "stereo.h"
#include "vk.h"

int stereo_inbetween(bool (*eye_target)(int, VkImage *, VkImageView *, VkFormat *, VkExtent2D *), uint64_t *seq, uint32_t filled[2][2]);
void vk_stereo_dump(const char *dir, uint64_t frame);

void ib_motion(int k, int n, uint64_t frame, bool (*eye_target)(int, VkImage *, VkImageView *, VkFormat *, VkExtent2D *));
void ib_motion(int k, int n, uint64_t frame, bool (*eye_target)(int, VkImage *, VkImageView *, VkFormat *, VkExtent2D *)) {
    if (!interp_motion()) return;
    static const char *at, *dir;
    static float own = 1;
    static uint64_t own_frame;
    if (!at) {
        at = getenv("LARECOMP_XR_INBETWEEN_MOTION_SHOT"), at = at ? at : "";
        for (const char *p = at; *p && !dir; p++) if (*p == ':') dir = p + 1;
    }
    if (own_frame != frame) own_frame = frame, own = interp_motion_last_t();
    for (const char *p = at; dir && k == 1 && p < dir;) {
        char *e;
        uint64_t f = strtoull(p, &e, 10);
        if (e == p) break;
        p = e + 1;
        if (f != frame) continue;
        vk_stereo_dump(dir, frame * 10 + 9);
        const float ts[5] = {1, 1, 0.5f, 0, own};
        for (int i = 0; i < 5; i++) {
            uint64_t seq;
            uint32_t filled[2][2] = {{0}};
            bool ok = interp_motion_replay(i == 1 ? 0.999999f : ts[i]);
            stereo_inbetween(eye_target, &seq, filled);
            vk_stereo_dump(dir, frame * 10 + (uint64_t)i);
            LOG("[motion] frame %llu: in-between at t %.3f %s\n", (unsigned long long)frame, ts[i], ok ? "drawn" : "drawn as it is (a cut)");
        }
    }
    interp_motion_replay(n > 1 ? own + (1 - own) * (float)k / (float)(n - 1) : 1);
}
