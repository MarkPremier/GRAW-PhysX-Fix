/* lmtest: runs LevelMesh.h (the v69 shim's level-triangle code) on a scene exported
 * from a recording by export.py, and prints what the shim would get:
 *   - the offset LmRegister finds from a deliberately wrong starting estimate;
 *   - how LmRaySeg's heights compare with the exported ray hits;
 *   - triangles -> merged convex polygons near each blast, and the prism thickness.
 *
 *   lmtest scene.bin OFFX OFFY [ERRX ERRY]
 * OFFX/OFFY: the true offset; ERR: added to it as the starting estimate (default 0.28 -0.12,
 * the v68 shim's error on set #1 in the 2026-12-04 recording; try 1.5 2.0 too).
 * Build: build.bat (32-bit, like the shim). */
#include <stdio.h>
#include <windows.h>
#include "../../LevelMesh.h"

static double Ms(LARGE_INTEGER a, LARGE_INTEGER b) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart; }

int main(int argc, char** argv) {
    if (argc < 4) { printf("usage: lmtest scene.bin OFFX OFFY [ERRX ERRY]\n"); return 1; }
    FILE* f = fopen(argv[1], "rb");
    if (!f) { printf("cannot open %s\n", argv[1]); return 1; }
    const float offx = (float)atof(argv[2]), offy = (float)atof(argv[3]);
    const float ex = argc > 5 ? (float)atof(argv[4]) : 0.28f, ey = argc > 5 ? (float)atof(argv[5]) : -0.12f;
    unsigned nt = 0; fread(&nt, 4, 1, f);
    float* tri = (float*)malloc(nt * 36); fread(tri, 36, nt, f);
    float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
    for (unsigned i = 0; i < nt * 3; i++) for (int c = 0; c < 2; c++) {
        if (tri[i * 3 + c] < lo[c]) lo[c] = tri[i * 3 + c]; if (tri[i * 3 + c] > hi[c]) hi[c] = tri[i * 3 + c];
    }
    LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
    LmGrid g; LmGridBuild(&g, tri, nt, lo[0] - 0.01f, lo[1] - 0.01f, hi[0] + 0.01f, hi[1] + 0.01f, 2.0f);
    QueryPerformanceCounter(&t1);
    printf("%u triangles, local (%.1f %.1f)-(%.1f %.1f), grid %dx%d (%d entries) in %.2f ms\n", nt, lo[0], lo[1], hi[0], hi[1], g.w, g.h, g.start[g.w * g.h], Ms(t0, t1));
    unsigned ne = 0; fread(&ne, 4, 1, f);
    for (unsigned e = 0; e < ne; e++) {
        float pos[4]; unsigned ns = 0;
        fread(pos, 4, 4, f); fread(&ns, 4, 1, f);
        float* smp = (float*)malloc(ns * 12 + 12); fread(smp, 12, ns, f);
        printf("\nemitter (%.2f %.2f %.2f), %u ray hits\n", pos[0], pos[1], pos[2], ns);
        /* heights from LmRaySeg at the true offset vs the exported hits */
        int miss = 0, bad = 0; double sum = 0; float mx = 0;
        for (unsigned k = 0; k < ns; k++) {
            float p0[3] = { smp[k * 3] - offx, smp[k * 3 + 1] - offy, pos[3] }, p1[3] = { p0[0], p0[1], pos[3] - 20.0f }, t;
            if (LmRaySeg(&g, tri, p0, p1, 0.0f, &t) < 0) { miss++; continue; }
            float d = fabsf(pos[3] - 20.0f * t - smp[k * 3 + 2]); sum += d; if (d > mx) mx = d; if (d > 0.02f) bad++;
        }
        printf("  LmRaySeg vs hits: %u-%d compared, mean |dz| %.4f m, max %.3f, %d over 2 cm, %d missed\n", ns, miss, ns - miss ? sum / (ns - miss) : 0.0, mx, bad, miss);
        /* registration from a wrong estimate */
        float ox, oy, cost, dist;
        QueryPerformanceCounter(&t0);
        int ok = LmRegister(tri, nt, &g, smp, ns, pos[3], offx + ex, offy + ey, 2.6f, &ox, &oy, &cost, &dist);
        QueryPerformanceCounter(&t1);
        printf("  LmRegister from (%.2f %.2f): %s (%.3f %.3f), error (%.3f %.3f), fit %.1f mm, 0.3 m off +%.1f mm, %.1f ms\n",
               offx + ex, offy + ey, ok ? "found" : "FAILED", ox, oy, ox - offx, oy - offy, cost * 1000, dist * 1000, Ms(t0, t1));
        /* triangles near the blast -> polygons */
        const float bx = pos[0] - offx, by = pos[1] - offy, R = 15.0f;
        float* sel = (float*)malloc(nt * 36); int n = 0;
        for (unsigned i = 0; i < nt; i++) {
            const float* a = tri + i * 9;
            float zl = a[2], zh = a[2], cx = (a[0] + a[3] + a[6]) / 3, cy = (a[1] + a[4] + a[7]) / 3;
            for (int k = 1; k < 3; k++) { if (a[k * 3 + 2] < zl) zl = a[k * 3 + 2]; if (a[k * 3 + 2] > zh) zh = a[k * 3 + 2]; }
            if (hypotf(cx - bx, cy - by) > R || zh < pos[2] - 12 || zl > pos[3] + 1) continue;
            memcpy(sel + n * 9, a, 36); n++;
        }
        LmMerged m;
        QueryPerformanceCounter(&t0);
        LmMerge(sel, n, &m);
        QueryPerformanceCounter(&t1);
        int hist[LM_MAXV + 1] = { 0 };
        for (int i = 0; i < m.nPoly; i++) hist[m.poly[i].nv]++;
        printf("  %d triangles -> %d convex polygons in %.2f ms (3:%d 4:%d 5-8:%d 9+:%d corners)\n", n, m.nPoly, Ms(t0, t1),
               hist[3], hist[4], hist[5] + hist[6] + hist[7] + hist[8], m.nPoly - hist[3] - hist[4] - hist[5] - hist[6] - hist[7] - hist[8]);
        /* prism thickness: centroid ray along -n against the selection */
        LmGrid sg; LmGridBuild(&sg, sel, n, bx - R - 3, by - R - 3, bx + R + 3, by + R + 3, 0.5f);
        int th[4] = { 0 };
        QueryPerformanceCounter(&t0);
        for (int i = 0; i < m.nPoly; i++) {
            const LmPoly* P = &m.poly[i];
            float c[3] = { 0, 0, 0 };
            for (int k = 0; k < P->nv; k++) for (int q = 0; q < 3; q++) c[q] += m.vert[P->v[k] * 3 + q] / P->nv;
            float p0[3] = { c[0] - P->n[0] * 0.002f, c[1] - P->n[1] * 0.002f, c[2] - P->n[2] * 0.002f };
            float p1[3] = { c[0] - P->n[0] * 0.31f, c[1] - P->n[1] * 0.31f, c[2] - P->n[2] * 0.31f }, t;
            float T = LmRaySeg(&sg, sel, p0, p1, 0.0f, &t) >= 0 ? 0.308f * t : 0.3f;
            th[T >= 0.3f ? 3 : T >= 0.15f ? 2 : T >= 0.05f ? 1 : 0]++;
        }
        QueryPerformanceCounter(&t1);
        printf("  prism thickness: <5 cm %d, 5-15 cm %d, 15-30 cm %d, full 30 cm %d (%.2f ms)\n", th[0], th[1], th[2], th[3], Ms(t0, t1));
        LmGridFree(&sg); LmMergedFree(&m); free(sel); free(smp);
    }
    LmGridFree(&g); free(tri); fclose(f);
    return 0;
}
