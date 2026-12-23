// The GPU's clock and the [gpuclk] line (gpu_clock.h)
#include "gpu_clock.h"
#include "vr_fit.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../platform.h"
#include "../rt.h"

static double g_mhz, g_max;
static uint64_t g_cost_ns, g_reads;  // what the reads took

#if defined(__linux__) && !defined(__ANDROID__)
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

static int fd_cur = -1, fd_max = -1;
static const char *root(void) {  // (LARECOMP_GPU_CLOCK_DIR: a test's folder in place of the system's)
    const char *e = getenv("LARECOMP_GPU_CLOCK_DIR");
    return e && *e ? e : "/sys/class/devfreq";
}

static double read_mhz(int fd) {
    char b[32];
    ssize_t n = pread(fd, b, sizeof b - 1, 0);
    if (n <= 0) return 0;
    b[n] = 0;
    return atof(b) / 1e6;
}

static int open_in(const char *dir, const char *name) {
    char p[512];
    snprintf(p, sizeof p, "%s/%s/%s", root(), dir, name);
    return open(p, O_RDONLY | O_CLOEXEC);
}

static void text_of(const char *dir, const char *name, char *out, size_t n) {
    int fd = open_in(dir, name);
    ssize_t r = fd >= 0 ? read(fd, out, n - 1) : 0;
    if (fd >= 0) close(fd);
    out[r > 0 ? r : 0] = 0;
    out[strcspn(out, "\n")] = 0;
}

static void find(void) {
    DIR *d = opendir(root());
    if (!d) return;
    for (struct dirent *e; fd_cur < 0 && (e = readdir(d));) {
        if (!strstr(e->d_name, "gpu")) continue;
        fd_cur = open_in(e->d_name, "cur_freq");
        if (fd_cur < 0) continue;
        fd_max = open_in(e->d_name, "max_freq");
        if (!(read_mhz(fd_cur) > 0) || fd_max < 0 || !(read_mhz(fd_max) > 0)) {
            close(fd_cur), fd_cur = -1;
            if (fd_max >= 0) close(fd_max), fd_max = -1;
            continue;
        }
        char gov[64], poll[32], all[256];
        text_of(e->d_name, "governor", gov, sizeof gov);
        text_of(e->d_name, "polling_interval", poll, sizeof poll);
        text_of(e->d_name, "available_frequencies", all, sizeof all);
        LOG("[gpuclk] %s: %.0f MHz, at most %.0f; governor %s, polled every %s ms; %s\n", e->d_name, read_mhz(fd_cur), read_mhz(fd_max),
            gov, poll[0] ? poll : "?", all);
    }
    closedir(d);
}

void gpu_clock_frame(void) {
    static bool looked;
    static uint64_t t_max;
    if (!looked) looked = true, find();
    if (fd_cur < 0) return;
    uint64_t t0 = plat_now_ns();
    double c = read_mhz(fd_cur), m = t0 - t_max > 500000000ull ? read_mhz(fd_max) : 0;
    if (c > 0) g_mhz = c;  // (a read that fails: the last one's)
    if (m > 0) g_max = m, t_max = t0;
    g_cost_ns += plat_now_ns() - t0, g_reads++;
}
#else
void gpu_clock_frame(void) {}
#endif

double gpu_clock_mhz(void) { return g_mhz; }
double gpu_clock_max_mhz(void) { return g_max; }
double gpu_clock_scale(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_GPU_CLOCK") || atoi(getenv("LARECOMP_GPU_CLOCK")) != 0;
    return on ? vr_clock_scale(gpu_clock_mhz(), gpu_clock_max_mhz()) : 1;
}

static int g_drew, g_unused;
void gpu_clock_drew(bool used) { g_drew++, g_unused += !used; }

// v sorted: what a tenth of them are under, the middle, what a tenth are over
static void tenths(float *v, int n, double out[3]) {
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j] < v[j - 1]; j--) { float x = v[j]; v[j] = v[j - 1], v[j - 1] = x; }
    out[0] = n ? v[n / 10] : 0, out[1] = n ? v[n / 2] : 0, out[2] = n ? v[n - 1 - n / 10] : 0;
}

void gpu_clock_note(double eye_w, double game_ms, const float *ib_each, int ib_n, uint64_t fell, unsigned area_frames) {
    static int every = -1;
    static int n, n_max;
    static uint64_t t0, fell0;
    static double lo, hi, sum, game, ib, top;
    // The frames' times and one in-between's, each of them: a good deal over the least where the frame is the same is other work of the
    // GPU's in between (SteamVR's compositor), which the timestamps can't tell from their own. A frame's are with the one before it:
    // with an in-between every second frame they are read as short and long in turn (vr_fit.h)
    static float each[512], frames[512], last;
    static int ne, nf;
    if (every < 0) {
        const char *e = getenv("LARECOMP_GPU_CLOCK_LOG");
        every = e && atoi(e) > 0 ? atoi(e) : 0;
    }
    if (!every && !(gpu_clock_mhz() > 0)) return;
    double c = gpu_clock_mhz();
    uint64_t now = plat_now_ns();
    if (!n) lo = hi = c, sum = game = ib = top = 0, n_max = 0;
    if (!t0) t0 = now;
    double ib_ms = 0;
    for (int i = 0; i < ib_n; i++) {
        ib_ms += ib_each[i];
        if (ne < 512) each[ne++] = ib_each[i];
    }
    if (nf < 512) frames[nf++] = ((float)game_ms + last) / 2;
    last = (float)game_ms;
    lo = c < lo ? c : lo, hi = c > hi ? c : hi, sum += c, game += game_ms, ib += ib_ms, top += (game_ms + ib_ms) * gpu_clock_scale(), n++;
    n_max += c >= g_max;
    if (every ? n < every : now - t0 < 5000000000ull) return;
    char one[240] = "";
    if (ne || g_drew) {
        double f[3], b[3];
        tenths(frames, nf, f), tenths(each, ne, b);
        snprintf(one, sizeof one, "a frame / one in-between: a tenth under %.2f / %.2f (x%.2f), the middle %.2f / %.2f (x%.2f), a tenth over %.2f / %.2f; %d drawn, %d for nothing; ",
                 f[0], b[0], f[0] > 0 ? b[0] / f[0] : 0.0, f[1], b[1], f[1] > 0 ? b[1] / f[1] : 0.0, f[2], b[2], g_drew, g_unused);
    }
    LOG("[gpuclk] %.0f MHz (%.0f to %.0f, at most %.0f: %d of %d frames there); eyes %.0f px, game frame GPU %.2f + in-betweens %.2f ms, at the top clock %.2f; "
        "%s%llu not finished for their refresh; %u frames in this area; %.1f fps; a read %.1f us\n", sum / n, lo, hi, g_max, n_max, n, eye_w,
        game / n, ib / n, top / n, one, (unsigned long long)(fell - fell0), area_frames, n / ((now - t0) / 1e9), g_reads ? g_cost_ns / 1e3 / g_reads : 0.0);
    n = nf = ne = g_drew = g_unused = 0, t0 = now, fell0 = fell, g_cost_ns = g_reads = 0;
}
