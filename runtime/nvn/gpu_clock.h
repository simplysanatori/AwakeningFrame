// The GPU's clock, where the system tells it (Linux devfreq: /sys/class/devfreq/*gpu*, the Steam Frame's Adreno), for
// the VR mode's GPU times (runtime/nvn/gpu_clock.c). Nothing there (a PC, macOS, Android): 0 MHz.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Reads the clock once (render thread, once a game frame; the most it may run at now, twice a second)
void gpu_clock_frame(void);
double gpu_clock_mhz(void);      // at the last read; 0: not known
double gpu_clock_max_mhz(void);  // the most it may run at now (less than the hardware's while the system holds it for heat); 0: not known
// A GPU time measured now, times this: about what it is at the top clock, which the GPU goes to under load. 1 where the
// clock isn't known, and with LARECOMP_GPU_CLOCK=0
double gpu_clock_scale(void);
// The [gpuclk] line, every 5 s or every LARECOMP_GPU_CLOCK_LOG=<n> game frames; none where the clock isn't known, unless the variable
// is set. Once a game frame, from the rule in inbetween.c, as it counts them: the frame's GPU time as measured, before gpu_clock_scale, and
// its in-betweens' read since the last (ib_n of them), ms each; eye_w: the width the eyes are drawn at; fell: xr_ib_fell, the in-betweens not
// finished for their refresh so far; area_frames: game frames since the area began
void gpu_clock_note(double eye_w, double game_ms, const float *ib_ms, int ib_n, uint64_t fell, unsigned area_frames);
void gpu_clock_drew(bool used);  // (the same line's) an in-between drawn; used: it went to a set
