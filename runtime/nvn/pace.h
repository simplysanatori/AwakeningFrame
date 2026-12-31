// Frame pacing shared by both backends (pace.c): the game's 30 fps mode when frames don't fit 60.
#pragma once
#include <stdbool.h>
#include <stdint.h>

void pace_frame(void);  // once per presented frame, on the presenting thread
// a pair's end counter (the 16 bytes after its start) is at least 20 ms after it while frames don't fit 60
uint64_t pace_end_counter(const uint64_t *start_entry, const uint64_t *entry, uint64_t value);
bool pace_is_slow(void);
// moving averages of about 20 frames, ms: the frame's GPU time (under 0: not known) and what it costs the CPU at 60 fps; and
// the time a game frame has (33.3 while the display's rate or the player's setting keeps the game at 30)
double pace_gpu_frame_ms(void);
double pace_cpu_frame_ms(void);
double pace_frame_ms(void);
uint64_t pace_frames_over(void);  // (stats) frames over 60 fps's budget since the last call
// any thread: a one-off stall (a load, a save commit, ...; why: for the log): the next second's frames don't count
// toward holding 30 (pace.c)
void pace_hitch(const char *why);
// any thread: a user setting that changes the GPU's load ("resolution", "upscaler", "anti-aliasing"; not Dynamic's own
// steps): the 30 fps hold and its backoff start over, and 60 gets a fresh try (pace.c)
void pace_settings_changed(const char *what);
// any thread: Dynamic resolution looks for 60 from its hold at 30 (output_scale.c): a hold of the game's 30 fps mode ends
// now, as after headroom, but the backoff is kept and a hold that follows doesn't double it (Dynamic waits its own
// way between tries) (pace.c)
void pace_try_60(void);
// any thread: the VR mode's lock (runtime/xr): 30 holds the game in its 30 fps mode for good (90 Hz displays), 0 / 60
// leaves the choice to the pacer
void pace_xr_lock(int fps);
// any thread: the VR mode's 60 fps game frame is ms long (two refreshes at 100 Hz and up; 16.67 in the 60 fps test at
// 90 Hz, LARECOMP_XR_FPS=60: one or two refreshes a frame); 0 otherwise (the 30 fps lock). The way back from a 30 fps
// hold then takes the GPU fitting that frame (pace.c PACE_VR_GPU)
void pace_xr_frame_ms(double ms);
// (each call of the two in the VR mode is taken as a change of the display's rate or of the VR tab's choice: the hold,
// its backoff and the frames counted start over, 60 gets a fresh try; call them on a change only)
// any thread: the game at 30 while the VR mode's in-between frames want it (inbetween.c, LARECOMP_XR_INBETWEEN_HOLD30)
void pace_xr_ib_hold(bool on);
// any thread: whether the game runs in its 30 fps mode now, by any of these holds or the FPS target (the pacer's own alone:
// pace_is_slow)
bool pace_held_30(void);
// whether the pacer chooses 60 or 30 in the VR mode (pace_xr_frame_ms set), false while the game is locked at 30
bool pace_xr_free(void);
