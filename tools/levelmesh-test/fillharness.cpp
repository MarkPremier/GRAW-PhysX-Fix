// v86 offline check of the card's hole fill: LmRegisterWide + FillPrep28 + FillTri28, the shim's own
// code (fill_build.bat cuts the block from "#define F28_FILL_WIN" up to CardFillPick28 out of
// PhysXLoader.cpp into fillcode.h), on a PhysXBake-N.bin and the recording's level triangles
// (fill_export.py). The game's ground rays are simulated as the higher of the level (at the given
// true offset) and the bake. Prints the fit, how much is filled, and the 3-50 mm steps between
// neighbouring flat triangles 2 cm apart (fill/fill, fill/bake border, bake/bake): the seams a
// sliding fleck could catch on.
// usage: fillharness file.bin truthX truthY seedX seedY [1 = no corner snap/weld] [steps.txt]
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include "../../LevelMesh.h"
#define F28_MESH_MAX_TRIS 6000
struct Burst28 { int mFillSnap28, mFillWeld28; };
#include "fillcode.h"

static float* rd(FILE* f, int* n) { unsigned u; fread(&u, 4, 1, f); float* t = (float*)malloc(u * 36 + 36); fread(t, 36, u, f); *n = (int)u; return t; }
static int cellsXY(float* xy) {
    int n = 0;
    for (float x = -14; x <= 14.01f; x += 0.5f) for (float y = -14; y <= 14.01f; y += 0.5f) {
        float d = fmaxf(fabsf(x), fabsf(y)), r = sqrtf(x * x + y * y);
        if (r > 14) continue;
        bool k1 = fmodf(fabsf(x), 1.f) == 0 && fmodf(fabsf(y), 1.f) == 0, k2 = fmodf(fabsf(x), 2.f) == 0 && fmodf(fabsf(y), 2.f) == 0;
        if (d <= 3 || (d <= 7 && k1) || k2) { xy[n * 2] = x; xy[n * 2 + 1] = y; n++; }
    }
    return n;
}
// first surface (any triangle) under (x, y) from top to bot on grid g; returns tri index or -1
static int Top(const LmGrid* g, const float* tri, float x, float y, float top, float bot, float* z) {
    const float p0[3] = { x, y, top }, p1[3] = { x, y, bot }; float t;
    int i = LmRaySeg(g, tri, p0, p1, 0.0f, &t);
    if (i >= 0) *z = top + (bot - top) * t;
    return i;
}
int main(int argc, char** argv) {
    FILE* f = fopen(argv[1], "rb"); float e[3]; fread(e, 4, 3, f);
    int nb, nl; float* bake = rd(f, &nb); float* lvl = rd(f, &nl); fclose(f);
    const float tx = (float)atof(argv[2]), ty = (float)atof(argv[3]), sx = (float)atof(argv[4]), sy = (float)atof(argv[5]);
    const int noSeams = argc > 6 && atoi(argv[6]) == 1;
    const float R = 15.0f, top = e[2] + 6.0f, bot = e[2] - 13.0f, zlo = bot, zhi = top + 1.0f;
    // bake within reach
    float* sel = (float*)malloc(F28_MESH_MAX_TRIS * 36); int n = 0;
    for (int t = 0; t < nb; t++) {
        const float* a = bake + t * 9; float cx = (a[0] + a[3] + a[6]) / 3 - e[0], cy = (a[1] + a[4] + a[7]) / 3 - e[1];
        if (cx * cx + cy * cy > (R + 5) * (R + 5)) continue;
        memcpy(sel + n * 9, a, 36); n++;
    }
    const int nSoup = n;
    LmGrid sg; LmGridBuild(&sg, sel, nSoup, e[0] - R - 3, e[1] - R - 3, e[0] + R + 3, e[1] + R + 3, 1.0f);
    float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
    for (int i = 0; i < nl * 3; i++) for (int c = 0; c < 2; c++) { lo[c] = fminf(lo[c], lvl[i * 3 + c]); hi[c] = fmaxf(hi[c], lvl[i * 3 + c]); }
    LmGrid lg; LmGridBuild(&lg, lvl, nl, lo[0] - .01f, lo[1] - .01f, hi[0] + .01f, hi[1] + .01f, 2.0f);
    // synthetic game ground rays: the higher of the level (at the true offset) and the bake, normal up
    static float xy[4000], smp[3000 * 3]; int nc = cellsXY(xy), ns = 0, holes = 0;
    for (int i = 0; i < nc; i++) {
        float x = e[0] + xy[i * 2], y = e[1] + xy[i * 2 + 1], zb = -1e30f, zl = -1e30f, z;
        int ib = Top(&sg, sel, x, y, top, bot, &z); if (ib >= 0) zb = z; else holes++;
        int il = Top(&lg, lvl, x - tx, y - ty, top, bot, &z); if (il >= 0) zl = z;
        float nn[3]; float zz = zb > zl ? zb : zl; if (zz < -1e29f) continue;
        LmNormal(zb > zl ? sel + ib * 9 : lvl + il * 9, nn);
        if (fabsf(nn[2]) < 0.5f) continue;
        smp[ns * 3] = x; smp[ns * 3 + 1] = y; smp[ns * 3 + 2] = zz; ns++;
    }
    clock_t c0 = clock(); LmFit fit; int ok = LmRegisterWide(lvl, nl, &lg, smp, ns, top, sx, sy, 9.0f, &fit);
    printf("  register %.1f ms\n", (clock() - c0) * 1000.0 / CLOCKS_PER_SEC);
    int margin = 6 > fit.inl / 25 ? 6 : fit.inl / 25;
    int good = ok && fit.inl >= 40 && fit.inl * 10 >= ns * 3, pinned = fit.inl - fit.inl03 >= margin, unique = fit.inl - fit.rival >= margin;
    printf("%s: %d cells, %d without bake, %d ground rays; fit (%.3f, %.3f) [truth (%.2f, %.2f)] inl %d cov %d 0.3off %d rival %d at (%.2f, %.2f) err %.1f mm -> %s\n",
           argv[1], nc, holes, ns, fit.ox, fit.oy, tx, ty, fit.inl, fit.cov, fit.inl03, fit.rival, fit.rox, fit.roy, fit.cost * 1000,
           good && pinned && unique ? "USED" : !good ? "too few" : !pinned ? "flat" : "ambiguous");
    const float ox = fit.ox, oy = fit.oy;
    // fill
    int conf = 0, on = 0; Burst28 b = {};
    float* cand = (float*)malloc((size_t)nl * 36); int nc2 = 0;
    for (int t = 0; t < nl; t++) {
        float* o = cand + nc2 * 9; const float* a = lvl + t * 9;
        for (int k = 0; k < 3; k++) { o[k * 3] = a[k * 3] + ox; o[k * 3 + 1] = a[k * 3 + 1] + oy; o[k * 3 + 2] = a[k * 3 + 2]; }
        float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, z0 = 1e30f, z1 = -1e30f;
        for (int k = 0; k < 3; k++) { x0 = fminf(x0, o[k*3]); x1 = fmaxf(x1, o[k*3]); y0 = fminf(y0, o[k*3+1]); y1 = fmaxf(y1, o[k*3+1]); z0 = fminf(z0, o[k*3+2]); z1 = fmaxf(z1, o[k*3+2]); }
        if (z1 < zlo || z0 > zhi) continue;
        float ddx = e[0] < x0 ? x0 - e[0] : e[0] > x1 ? e[0] - x1 : 0, ddy = e[1] < y0 ? y0 - e[1] : e[1] > y1 ? e[1] - y1 : 0;
        if (ddx * ddx + ddy * ddy > R * R) continue;
        float nn[3]; LmNormal(o, nn); if (nn[2] < F28_FILL_NZ) continue;
        nc2++;
    }
    if (!noSeams) FillPrep28(&b, &sg, sel, cand, nc2);
    clock_t c1 = clock();
    for (int t = 0; t < nc2; t++) FillTri28(&sg, sel, cand + t * 9, 0, sel, F28_MESH_MAX_TRIS, &n, &conf, &on);
    printf("  fill %.1f ms\n", (clock() - c1) * 1000.0 / CLOCKS_PER_SEC);
    printf("  fill: %d triangles added, %d parts on the bake, %d dropped (other height); %d corners snapped, %d welded\n", n - nSoup, on, conf, b.mFillSnap28, b.mFillWeld28);
    LmGrid cg; LmGridBuild(&cg, sel, n, e[0] - R - 3, e[1] - R - 3, e[0] + R + 3, e[1] + R + 3, 0.5f);
    // coverage: game ground rays with a surface within 2 cm
    int covB = 0, covC = 0;
    for (int i = 0; i < ns; i++) { float z; const float* q = smp + i * 3;
        if (Top(&sg, sel, q[0], q[1], q[2] + 0.02f, q[2] - 0.02f, &z) >= 0) covB++;
        if (Top(&cg, sel, q[0], q[1], q[2] + 0.02f, q[2] - 0.02f, &z) >= 0) covC++; }
    printf("  game ground rays with ground within 2 cm: bake %d, bake+fill %d (of %d)\n", covB, covC, ns);
    // small steps (3-50 mm up or down) between neighbours 2 cm apart, by who owns each side; only ground faces
    FILE* dump = argc > 7 ? fopen(argv[7], "w") : NULL;
    int st[3] = { 0, 0, 0 }, pairs[3] = { 0, 0, 0 }; double worst[3] = { 0, 0, 0 };
    for (int dir = 0; dir < 2; dir++)
    for (float u = -12; u <= 12; u += 0.25f) {
        float pz = 0; int pi = -1;
        for (float v = -12; v <= 12; v += 0.02f) {
            float x = e[0] + (dir ? v : u), y = e[1] + (dir ? u : v), z;
            if (x * 0 + (x - e[0]) * (x - e[0]) + (y - e[1]) * (y - e[1]) > 144) { pi = -1; continue; }
            int i = Top(&cg, sel, x, y, top, bot, &z);
            if (i >= 0) { float nn[3]; LmNormal(sel + i * 9, nn); if (nn[2] < 0.5f) i = -1; }
            float pn[3] = { 0, 0, 0 }, cn[3] = { 0, 0, 0 };
            if (i >= 0) LmNormal(sel + i * 9, cn);
            if (pi >= 0) LmNormal(sel + pi * 9, pn);
            if (i >= 0 && pi >= 0 && i != pi && cn[2] > 0.95f && pn[2] > 0.95f) {
                int cls = (i < nSoup) + (pi < nSoup);   // 0 fill/fill, 1 border, 2 bake/bake
                float d = fabsf(z - pz); pairs[cls]++;
                if (d > 0.003f && d < 0.05f) { st[cls]++; if (d > worst[cls]) worst[cls] = d;
                    if (dump) fprintf(dump, "%d %d %.3f %.3f %.4f %d %d\n", cls, dir, x - ox, y - oy, z - pz, i, pi); }
            }
            pi = i; pz = z;
        }
    }
    printf("  2 cm neighbour pairs on two different flat triangles with a 3-50 mm step: fill/fill %d of %d (worst %.1f mm), fill/bake border %d of %d (worst %.1f mm), bake/bake %d of %d (worst %.1f mm)\n",
           st[0], pairs[0], worst[0] * 1000, st[1], pairs[1], worst[1] * 1000, st[2], pairs[2], worst[2] * 1000);
    if (dump) fclose(dump);
    return 0;
}
