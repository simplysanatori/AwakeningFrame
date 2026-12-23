// The last three passes in one (runtime/nvn/vulkan/post_fold.h): where an in-between's pixel lies in the frame's image, against
// the two views' own projections, and the tonemap's shader with the merged read in it.
// Build + run: clang -std=gnu11 -O1 -Iruntime tools/test_post_fold.c -lm -o build/test-post-fold && build/test-post-fold
#include "nvn/vulkan/post_fold.h"

static int failed;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}
// a view turned by yaw, pitch, roll (degrees) and an off-centre projection, as stereo.c makes them (clip w = -z)
static void view(double yaw, double pitch, double roll, float V[16]) {
    double y = yaw * M_PI / 180, p = pitch * M_PI / 180, r = roll * M_PI / 180;
    double Y[3][3] = {{cos(y), 0, sin(y)}, {0, 1, 0}, {-sin(y), 0, cos(y)}}, P[3][3] = {{1, 0, 0}, {0, cos(p), -sin(p)}, {0, sin(p), cos(p)}},
           R[3][3] = {{cos(r), -sin(r), 0}, {sin(r), cos(r), 0}, {0, 0, 1}}, A[3][3], B[3][3];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) A[i][j] = P[i][0] * Y[0][j] + P[i][1] * Y[1][j] + P[i][2] * Y[2][j];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) B[i][j] = R[i][0] * A[0][j] + R[i][1] * A[1][j] + R[i][2] * A[2][j];
    memset(V, 0, 16 * sizeof *V);
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) V[i * 4 + j] = (float)B[i][j];
    V[15] = 1;
}
static void proj(double l, double r, double u, double d, float P[16]) {  // (tangents: left and down negative)
    memset(P, 0, 16 * sizeof *P);
    P[0] = (float)(2 / (r - l)), P[2] = (float)((r + l) / (r - l)), P[5] = (float)(2 / (u - d)), P[6] = (float)((u + d) / (u - d)), P[14] = -1;
}
static bool place(const float V[16], const float P[16], const double w[3], bool lower_left, double uv[2]) {  // where a direction is seen
    double e[3];
    for (int i = 0; i < 3; i++) e[i] = V[i * 4] * w[0] + V[i * 4 + 1] * w[1] + V[i * 4 + 2] * w[2];
    if (e[2] >= -1e-3) return false;
    double x = (P[0] * e[0] + P[2] * e[2]) / -e[2], y = (P[5] * e[1] + P[6] * e[2]) / -e[2];
    uv[0] = (x + 1) / 2, uv[1] = lower_left ? (y + 1) / 2 : (1 - y) / 2;
    return true;
}

int main(void) {
    float Vs[16], Ps[16], Vt[16], Pt[16], row[3][4];
    double worst = 0, moved = 0;
    int n = 0;
    for (int ll = 0; ll < 2; ll++)
        for (int k = 0; k < 40; k++) {
            view(-20 + k, -45 + k % 7, k % 5 - 2, Vs), view(-20 + k + (k % 3 - 1) * 1.7, -45 + k % 7 + (k % 4 - 1.5) * 0.8, k % 5 - 2 + 0.3, Vt);
            proj(-1.2, 0.9 + 0.01 * k, 1.0, -1.1, Ps), proj(-1.2, 0.9 + 0.01 * k, 1.05, -1.1, Pt);
            post_fold_rows(Vs, Ps, Vt, Pt, ll, row);
            for (int i = 0; i < 200; i++) {
                double w[3] = {sin(i * 12.9898) * 3, sin(i * 78.233) * 3 - 2, sin(i * 37.719) * 3 - 2}, t[2], s[2];
                if (!place(Vt, Pt, w, ll, t) || !place(Vs, Ps, w, ll, s) || t[0] < 0 || t[0] > 1 || t[1] < 0 || t[1] > 1) continue;
                double z = row[2][0] * t[0] + row[2][1] * t[1] + row[2][2], u = (row[0][0] * t[0] + row[0][1] * t[1] + row[0][2]) / z,
                       v = (row[1][0] * t[0] + row[1][1] * t[1] + row[1][2]) / z;
                worst = fmax(worst, hypot(u - s[0], v - s[1])), moved = fmax(moved, hypot(t[0] - s[0], t[1] - s[1])), n++;
            }
        }
    printf("     %d directions: at most %.6f of the image off, where the views are up to %.3f apart\n", n, worst, moved);
    check(n > 500 && worst < 1e-4 && moved > 0.01, "a pixel's direction is found where the frame's view saw it, with either origin");
    post_fold_rows(Vs, Ps, Vs, Ps, true, row);
    check(fabsf(row[0][0] / row[2][2] - 1) < 1e-5f && fabsf(row[1][1] / row[2][2] - 1) < 1e-5f && fabsf(row[0][2] / row[2][2]) < 1e-5f && fabsf(row[2][0]) < 1e-5f,
          "the same view: every pixel where it is");

    static const char tonemap[] =
        "#version 460\nlayout(std140, set = 1, binding = 18) uniform RScale { vec4 rscale[65]; };\n"
        "layout(set = 1, binding = 32) uniform sampler2DArray t0;\nivec3 tsize0(int l) { return ivec3(textureSize(t0, l).xy, 1); }\n"
        "layout(location = 0) out vec4 c0;\nvoid main() {\n"
        "    { vec4 t = textureLod(t0, vec3(uvs((vec2(a, b) + vec2(0) / vec2(tsize0(int(0.0f)).xy)), rscale[1]), float(gl_ViewIndex)), 0.0f);\n"
        "      c0 = t;\n    }\n}\n";
    char *f = post_fold_source(tonemap);
    check(f && strstr(f, "{ vec4 t = post_fold((vec2(a, b) + vec2(0) / vec2(tsize0(int(0.0f)).xy)));\n      c0 = t;\n    }\n}\n"), "the tonemap's one read is the merged one");
    check(f && strstr(f, "vec4 post_fold(vec2 p)") < strstr(f, "void main()") && strstr(f, "binding = 35"), "declared before it is used");
    check(f && !post_fold_source(f) && !post_fold_source("void main() {}"), "any other shader is left alone");
    free(f);
    printf(failed ? "%d FAILED\n" : "all passed\n", failed);
    return failed != 0;
}
