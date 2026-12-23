// The scene's last three full-screen passes in one (exec.c post_draw, docs/af/PASSES.md "The last passes in one"), as plain
// functions (tools/test_post_fold.c): the tonemap's shader with the other two's work put in front of its texture read, and
// where an in-between finds the frame's ambient occlusion and glow for its own view.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The merged shader's textures: t0 the scene (in the tonemap's own slot), t1 and t2 the two AO maps, t3 the glow. Its rows in the
// scale table (buffer 18), after the textures' (1 .. 4): the glow's strength, then for each eye the three rows of post_fold_rows.
#define POST_TEX 4
#define POST_ROW 5
#define POST_ROWS 7

// src (the tonemap's fragment GLSL for a multiview pass) with its one read of t0 replaced; NULL: not the shader this knows
static inline char *post_fold_source(const char *src) {
    static const char read[] = "textureLod(t0, vec3(uvs(", lay[] = ", rscale[1]), float(gl_ViewIndex)), 0.0f)", head[] = "void main() {";
    static const char decl[] =
        "layout(set = 1, binding = 33) uniform sampler2DArray t1;\n"
        "layout(set = 1, binding = 34) uniform sampler2DArray t2;\n"
        "layout(set = 1, binding = 35) uniform sampler2DArray t3;\n"
        "vec4 post_fold(vec2 p) {\n"
        "  float v = float(gl_ViewIndex);\n"
        "  int i = 6 + 3 * gl_ViewIndex;\n"
        "  vec3 h = vec3(p, 1.0f), q = vec3(dot(rscale[i].xyz, h), dot(rscale[i + 1].xyz, h), dot(rscale[i + 2].xyz, h));\n"
        "  vec2 a = clamp(q.xy / q.z, 0.0f, 1.0f);\n"
        "  vec3 c = textureLod(t0, vec3(uvs(p, rscale[1]), v), 0.0f).rgb;\n"
        "  c *= textureLod(t1, vec3(uvs(a, rscale[2]), v), 0.0f).r * textureLod(t2, vec3(uvs(a, rscale[3]), v), 0.0f).r;\n"
        "  return vec4(c + textureLod(t3, vec3(uvs(a, rscale[4]), v), 0.0f).rgb * rscale[5].rgb, 1.0f);\n"
        "}\n";
    const char *m = strstr(src, head), *a = strstr(src, read), *b = a ? strstr(a, lay) : NULL;
    if (!m || !b || a < m || memchr(a, '\n', (size_t)(b - a)) || strstr(b, "(t0,") || !strstr(src, "uniform sampler2DArray t0;") ||
        !strstr(src, "uniform RScale") || strstr(src, "uniform sampler2DArray t1;"))
        return NULL;
    size_t n = strlen(src) + sizeof decl + 32;
    char *out = malloc(n);
    if (!out) return NULL;
    const char *p = a + sizeof read - 1;  // (the position, up to b)
    snprintf(out, n, "%.*s%s%.*spost_fold(%.*s)%s", (int)(m - src), src, decl, (int)(a - m), m, (int)(b - p), p, b + sizeof lay - 1);
    return out;
}

// A place p in the image drawn for the view Vt, Pt (0 .. 1, the game's image: v up with a lower-left origin) -> the same
// direction's in the image drawn for Vs, Ps: (row0 . (p, 1), row1 . (p, 1)) / row2 . (p, 1). Row-major, V a rigid motion; only
// its rotation counts (the head's own movement in a refresh is a fraction of an AO pixel at the table's distance).
static inline void post_fold_rows(const float Vs[16], const float Ps[16], const float Vt[16], const float Pt[16], bool lower_left, float row[3][4]) {
    double sy = lower_left ? 1 : -1;
    // the target's: (u, v, 1) -> its ray (x, y, -1)
    double T[3][3] = {{2.0 / Pt[0], 0, (Pt[2] - 1.0) / Pt[0]}, {0, sy * 2.0 / Pt[5], (Pt[6] - sy) / Pt[5]}, {0, 0, -1}}, M[3][3], A[3][3];
    for (int r = 0; r < 3; r++)  // Rs Rt^T: target eye -> source eye
        for (int c = 0; c < 3; c++) M[r][c] = (double)Vs[r * 4] * Vt[c * 4] + (double)Vs[r * 4 + 1] * Vt[c * 4 + 1] + (double)Vs[r * 4 + 2] * Vt[c * 4 + 2];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) A[r][c] = M[r][0] * T[0][c] + M[r][1] * T[1][c] + M[r][2] * T[2][c];
    for (int c = 0; c < 3; c++) {  // the source's: ray -> (u, v) times its -z
        double w = -A[2][c];
        row[0][c] = (float)(0.5 * (Ps[0] * A[0][c] - Ps[2] * w + w));
        row[1][c] = (float)(0.5 * (sy * (Ps[5] * A[1][c] - Ps[6] * w) + w));
        row[2][c] = (float)w;
    }
    row[0][3] = row[1][3] = row[2][3] = 0;
}
static inline void post_fold_same(float row[3][4]) {  // the same view: p -> p
    memset(row, 0, 12 * sizeof(float));
    row[0][0] = row[1][1] = row[2][2] = 1;
}
