// How many swapchains there may be, and which are made first (xr_vk.c). SteamVR on the Steam Frame gave a session 16 at a
// time: the 17th xrCreateSwapchain returned XR_ERROR_LIMIT_REACHED (2026-12-22), and one destroyed made room for another.
// In that session the third pair (xr_pair_third) took the last places before the in-between images were asked for, and
// what was refused once was never asked for again.
// Header-only so tools/test_xr_chains.c can run through the combinations without a session.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define XR_CHAINS_MAX 16
#define XR_CHAINS_RESHOWN 2  // re-shown refreshes a set can have at 90 Hz, whichever the game's rate (30 FPS: 2, 60: 1)
#define XR_CHAINS_AGAIN_NS 10000000000ull  // after a refusal, how long until the runtime is asked again; twice that after each more

typedef struct {
    int live;            // swapchains there now
    int limit;           // how many there were when the runtime said there can't be more (0: it has not)
    int refused;         // refusals in a row
    uint64_t again_ns;   // (refused) no sooner than this, unless some were destroyed since
} XrChainRoom;

// Whether to ask for n more now
static inline bool xr_chains_ask(const XrChainRoom *r, int n, uint64_t now) {
    return !r->refused || now >= r->again_ns || (r->limit && r->live + n <= r->limit);
}
// A request was refused; full: with XR_ERROR_LIMIT_REACHED, with `live` there at that moment
static inline void xr_chains_refused(XrChainRoom *r, bool full, int live, uint64_t now) {
    if (full) r->limit = live;
    r->again_ns = now + (XR_CHAINS_AGAIN_NS << (r->refused < 4 ? r->refused : 4));
    r->refused++;
}
// A whole request was met
static inline void xr_chains_met(XrChainRoom *r) {
    if (r->live > r->limit) r->limit = 0;
    r->refused = 0;
}

// The re-shown refreshes of a game frame shown for `refreshes`, at most `max`; own_hidden: its first is one too (xr_set_grid 2)
static inline int xr_chains_reshown(int refreshes, bool own_hidden, int max) {
    int k = refreshes - 1 + own_hidden;
    return k < 0 ? 0 : k > max ? max : k;
}

// Whether a third pair (HUD, eyes, and its images for `reshown` re-shown refreshes) leaves the first two pairs room for
// all of theirs at 90 Hz, also after a switch between 60 and 30 FPS there. Those images matter more: without them a
// refresh shows the same picture again, without the third pair a set only waits for its present a refresh longer.
// eyes: swapchains for both eyes, 1 (its two layers) or 2; have: images the first two pairs have already (1 a refresh
// and pair, up to refresh XR_CHAINS_RESHOWN)
static inline bool xr_chains_third(const XrChainRoom *r, int eyes, int reshown, int have) {
    int limit = r->limit && r->limit < XR_CHAINS_MAX ? r->limit : XR_CHAINS_MAX;
    int most = reshown > XR_CHAINS_RESHOWN ? reshown : XR_CHAINS_RESHOWN;
    return r->live + (2 * most - have) * eyes + 1 + eyes + reshown * eyes <= limit;
}
