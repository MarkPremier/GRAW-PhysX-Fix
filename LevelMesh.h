/* LevelMesh.h -- v69: plain geometry for using GRAW's own level triangles as the debris
 * ground. No PhysX or Windows calls, so tools/levelmesh-test can run it on a recording.
 *
 *  - LmPhase:    the 5 m tile grid the level pieces sit on (positions mod 5 m).
 *  - LmGrid*:    a bucket grid over a triangle list (x, y), for ray queries.
 *  - LmRaySeg:   first triangle a segment hits.
 *  - LmMerge:    coplanar neighbouring triangles merged into convex polygons (about half
 *                as many pieces to cook).
 *  - LmRegister: the offset (world = local + offset) that puts ray hits onto the triangles.
 *  - LmRegisterWide (v86): the same over a wide window, with how unique the answer is.
 *
 * Triangles are 9 floats (a, b, c), metres, Z up. */
#pragma once
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LM_TILE 5.0f

static float LmWrap5(float x) { return x - LM_TILE * floorf(x / LM_TILE + 0.5f); }   /* -> [-2.5, 2.5) */
static float LmMod5(float x)  { return x - LM_TILE * floorf(x / LM_TILE); }          /* -> [0, 5) */

/* The residue (mod 5 m) most of the values share, within tol; returns how many share it. */
static int LmPhase(const float* v, int n, float tol, float* out) {
    int best = -1, bestN = 0;
    for (int i = 0; i < n; i++) {
        int c = 0;
        for (int j = 0; j < n; j++) if (fabsf(LmWrap5(v[j] - v[i])) < tol) c++;
        if (c > bestN) { bestN = c; best = i; }
    }
    if (best < 0) return 0;
    double s = 0.0; int c = 0;
    for (int j = 0; j < n; j++) { float d = LmWrap5(v[j] - v[best]); if (fabsf(d) < tol) { s += d; c++; } }
    *out = LmMod5(v[best] + (float)(s / c));
    return bestN;
}

/* ── bucket grid ─────────────────────────────────────────────────────── */
typedef struct {
    float lo[2], cell;
    int   w, h;
    int*  start;          /* w*h + 1 */
    int*  idx;            /* triangle indices, bucket by bucket */
} LmGrid;

static void LmGridFree(LmGrid* g) { free(g->start); free(g->idx); memset(g, 0, sizeof(*g)); }

static int LmGridRange(const LmGrid* g, float x0, float y0, float x1, float y1, int* i0, int* j0, int* i1, int* j1) {
    *i0 = (int)floorf((x0 - g->lo[0]) / g->cell); *i1 = (int)floorf((x1 - g->lo[0]) / g->cell);
    *j0 = (int)floorf((y0 - g->lo[1]) / g->cell); *j1 = (int)floorf((y1 - g->lo[1]) / g->cell);
    if (*i0 < 0) *i0 = 0; if (*j0 < 0) *j0 = 0;
    if (*i1 >= g->w) *i1 = g->w - 1; if (*j1 >= g->h) *j1 = g->h - 1;
    return *i0 <= *i1 && *j0 <= *j1;
}

/* Buckets of `cell` m over [lox, hix) x [loy, hiy); triangles are clipped to it. 0 = out of memory. */
static int LmGridBuild(LmGrid* g, const float* tri, int n, float lox, float loy, float hix, float hiy, float cell,
                       int maxRefs = INT_MAX / (int)sizeof(int)) {
    memset(g, 0, sizeof(*g));
    g->lo[0] = lox; g->lo[1] = loy; g->cell = cell;
    g->w = (int)ceilf((hix - lox) / cell); g->h = (int)ceilf((hiy - loy) / cell);
    if (g->w < 1) g->w = 1; if (g->h < 1) g->h = 1;
    if (g->w > 2048) g->w = 2048; if (g->h > 2048) g->h = 2048;
    const int nb = g->w * g->h;
    g->start = (int*)calloc(nb + 1, sizeof(int));
    int* cur = (int*)malloc(nb * sizeof(int));
    if (!g->start || !cur) { free(cur); LmGridFree(g); return 0; }
    int remaining = maxRefs;
    for (int pass = 0; pass < 2; pass++) {
        for (int t = 0; t < n; t++) {
            const float* a = tri + t * 9;
            float x0 = a[0], x1 = a[0], y0 = a[1], y1 = a[1];
            for (int k = 1; k < 3; k++) {
                if (a[k * 3] < x0) x0 = a[k * 3]; if (a[k * 3] > x1) x1 = a[k * 3];
                if (a[k * 3 + 1] < y0) y0 = a[k * 3 + 1]; if (a[k * 3 + 1] > y1) y1 = a[k * 3 + 1];
            }
            int i0, j0, i1, j1;
            if (!LmGridRange(g, x0, y0, x1, y1, &i0, &j0, &i1, &j1)) continue;
            if (pass == 0) {
                remaining -= (i1 - i0 + 1) * (j1 - j0 + 1);
                if (remaining < 0) { free(cur); LmGridFree(g); return 0; }
            }
            for (int j = j0; j <= j1; j++) for (int i = i0; i <= i1; i++) {
                const int b = j * g->w + i;
                if (pass == 0) g->start[b + 1]++; else g->idx[cur[b]++] = t;
            }
        }
        if (pass == 0) {
            for (int b = 0; b < nb; b++) g->start[b + 1] += g->start[b];
            g->idx = (int*)malloc((g->start[nb] ? g->start[nb] : 1) * sizeof(int));
            if (!g->idx) { free(cur); LmGridFree(g); return 0; }
            memcpy(cur, g->start, nb * sizeof(int));
        }
    }
    free(cur);
    return 1;
}

/* First triangle the segment p0 -> p1 hits (either side), at a fraction above tmin.
 * Returns its index (-1: none); *tOut = the fraction. */
static int LmRaySeg(const LmGrid* g, const float* tri, const float p0[3], const float p1[3], float tmin, float* tOut) {
    const float d[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
    int i0, j0, i1, j1, best = -1;
    float bt = 2.0f;
    if (!LmGridRange(g, p0[0] < p1[0] ? p0[0] : p1[0], p0[1] < p1[1] ? p0[1] : p1[1],
                     p0[0] > p1[0] ? p0[0] : p1[0], p0[1] > p1[1] ? p0[1] : p1[1], &i0, &j0, &i1, &j1)) { *tOut = bt; return -1; }
    for (int j = j0; j <= j1; j++) for (int i = i0; i <= i1; i++) {
        const int b = j * g->w + i;
        for (int k = g->start[b]; k < g->start[b + 1]; k++) {
            const float* a = tri + g->idx[k] * 9;
            const float e1[3] = { a[3] - a[0], a[4] - a[1], a[5] - a[2] };
            const float e2[3] = { a[6] - a[0], a[7] - a[1], a[8] - a[2] };
            const float h[3] = { d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0] };
            const float det = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
            if (fabsf(det) < 1e-12f) continue;
            const float f = 1.0f / det;
            const float s[3] = { p0[0] - a[0], p0[1] - a[1], p0[2] - a[2] };
            const float u = f * (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]);
            if (u < -1e-5f || u > 1.0f + 1e-5f) continue;
            const float q[3] = { s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0] };
            const float v = f * (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]);
            if (v < -1e-5f || u + v > 1.0f + 1e-5f) continue;
            const float t = f * (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]);
            if (t > tmin && t <= 1.0f && t < bt) { bt = t; best = g->idx[k]; }
        }
    }
    *tOut = bt;
    return best;
}

static void LmNormal(const float* a, float n[3]) {
    const float e1[3] = { a[3] - a[0], a[4] - a[1], a[5] - a[2] }, e2[3] = { a[6] - a[0], a[7] - a[1], a[8] - a[2] };
    n[0] = e1[1] * e2[2] - e1[2] * e2[1]; n[1] = e1[2] * e2[0] - e1[0] * e2[2]; n[2] = e1[0] * e2[1] - e1[1] * e2[0];
    const float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (l > 0.0f) { n[0] /= l; n[1] /= l; n[2] /= l; }
}

/* ── coplanar merge ──────────────────────────────────────────────────── */
#define LM_MAXV 24
typedef struct { int v[LM_MAXV]; int nv; float n[3]; int alive; } LmPoly;
typedef struct { float* vert; int nVert; LmPoly* poly; int nPoly; } LmMerged;

static void LmMergedFree(LmMerged* m) { free(m->vert); free(m->poly); memset(m, 0, sizeof(*m)); }

static unsigned LmHash3(int a, int b, int c) { return (unsigned)a * 73856093u ^ (unsigned)b * 19349663u ^ (unsigned)c * 83492791u; }

/* Is the loop (vertex ids) convex around normal n? */
static int LmConvex(const float* V, const int* loop, int nv, const float n[3]) {
    for (int s = 0; s < nv; s++) {
        const float* p0 = V + loop[(s + nv - 1) % nv] * 3, *p1 = V + loop[s] * 3, *p2 = V + loop[(s + 1) % nv] * 3;
        const float e1[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] }, e2[3] = { p2[0] - p1[0], p2[1] - p1[1], p2[2] - p1[2] };
        const float c = (e1[1] * e2[2] - e1[2] * e2[1]) * n[0] + (e1[2] * e2[0] - e1[0] * e2[2]) * n[1] + (e1[0] * e2[1] - e1[1] * e2[0]) * n[2];
        const float l = sqrtf((e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2]) * (e2[0] * e2[0] + e2[1] * e2[1] + e2[2] * e2[2]));
        if (l < 1e-10f || c < -1e-4f * l) return 0;
    }
    return 1;
}

/* Triangles -> convex polygons: neighbours sharing an edge, in the same plane (within
 * 3 mm, 0.6 deg) and facing the same way, merge while the result stays convex. Vertices
 * are welded at 1 mm. 0 = out of memory. */
static int LmMerge(const float* tri, int n, LmMerged* out) {
    memset(out, 0, sizeof(*out));
    int vcap = 1; while (vcap < n * 12 + 16) vcap <<= 1;          /* hash tables, 4x the entries */
    out->vert = (float*)malloc(n * 9 * sizeof(float) + 12);
    out->poly = (LmPoly*)malloc((n + 1) * sizeof(LmPoly));
    int* vk = (int*)malloc(n * 9 * sizeof(int) + 12);             /* quantised keys per vertex */
    int* vtab = (int*)calloc(vcap, sizeof(int));                  /* vertex id + 1 */
    int* etab = (int*)malloc(vcap * 3 * sizeof(int));             /* a, b, owner (a = -1: empty) */
    if (!out->vert || !out->poly || !vk || !vtab || !etab) { free(vk); free(vtab); free(etab); LmMergedFree(out); return 0; }
    for (int i = 0; i < vcap; i++) etab[i * 3] = -1;
    const unsigned mask = (unsigned)vcap - 1;
    int nv = 0, np = 0;
    for (int t = 0; t < n; t++) {
        LmPoly* P = &out->poly[np];
        P->nv = 3; P->alive = 1;
        for (int k = 0; k < 3; k++) {
            const float* p = tri + t * 9 + k * 3;
            const int q[3] = { (int)floorf(p[0] * 1000.0f + 0.5f), (int)floorf(p[1] * 1000.0f + 0.5f), (int)floorf(p[2] * 1000.0f + 0.5f) };
            unsigned hsh = LmHash3(q[0], q[1], q[2]) & mask;
            int id = -1;
            while (vtab[hsh]) {
                const int c = vtab[hsh] - 1;
                if (vk[c * 3] == q[0] && vk[c * 3 + 1] == q[1] && vk[c * 3 + 2] == q[2]) { id = c; break; }
                hsh = (hsh + 1) & mask;
            }
            if (id < 0) {
                id = nv++; vtab[hsh] = id + 1;
                vk[id * 3] = q[0]; vk[id * 3 + 1] = q[1]; vk[id * 3 + 2] = q[2];
                out->vert[id * 3] = p[0]; out->vert[id * 3 + 1] = p[1]; out->vert[id * 3 + 2] = p[2];
            }
            P->v[k] = id;
        }
        if (P->v[0] == P->v[1] || P->v[1] == P->v[2] || P->v[0] == P->v[2]) continue;   /* degenerate */
        LmNormal(tri + t * 9, P->n);
        if (P->n[0] == 0.0f && P->n[1] == 0.0f && P->n[2] == 0.0f) continue;
        np++;
    }
    out->nVert = nv;
    const float* V = out->vert;
    /* directed edge -> owning polygon */
#define LM_EDGE_SET(A, B, O) do { unsigned h_ = LmHash3((A), (B), 7) & mask; \
        while (etab[h_ * 3] >= 0 && !(etab[h_ * 3] == (A) && etab[h_ * 3 + 1] == (B))) h_ = (h_ + 1) & mask; \
        etab[h_ * 3] = (A); etab[h_ * 3 + 1] = (B); etab[h_ * 3 + 2] = (O); } while (0)
    for (int i = 0; i < np; i++) for (int k = 0; k < 3; k++) LM_EDGE_SET(out->poly[i].v[k], out->poly[i].v[(k + 1) % 3], i);
    for (int pass = 0, changed = 1; changed && pass < 8; pass++) {
        changed = 0;
        for (int i = 0; i < np; i++) {
            LmPoly* P = &out->poly[i];
            if (!P->alive) continue;
            for (int k = 0; k < P->nv; k++) {
                const int a = P->v[k], b = P->v[(k + 1) % P->nv];
                unsigned h = LmHash3(b, a, 7) & mask; int j = -1;
                while (etab[h * 3] >= 0) { if (etab[h * 3] == b && etab[h * 3 + 1] == a) { j = etab[h * 3 + 2]; break; } h = (h + 1) & mask; }
                if (j < 0 || j == i || !out->poly[j].alive) continue;
                LmPoly* Q = &out->poly[j];
                if (P->n[0] * Q->n[0] + P->n[1] * Q->n[1] + P->n[2] * Q->n[2] < 0.99995f) continue;
                int m = -1;
                for (int s = 0; s < Q->nv; s++) if (Q->v[s] == b && Q->v[(s + 1) % Q->nv] == a) { m = s; break; }
                if (m < 0) continue;
                int coplanar = 1;
                for (int s = 0; s < Q->nv && coplanar; s++) {
                    const float* p = V + Q->v[s] * 3, *o = V + a * 3;
                    if (fabsf((p[0] - o[0]) * P->n[0] + (p[1] - o[1]) * P->n[1] + (p[2] - o[2]) * P->n[2]) > 0.003f) coplanar = 0;
                }
                if (!coplanar || P->nv + Q->nv - 2 > LM_MAXV) continue;
                int loop[LM_MAXV], ln = 0;                       /* P up to a, Q from after b to before a, then P from b */
                for (int s = 0; s <= k; s++) loop[ln++] = P->v[s];
                for (int s = (m + 2) % Q->nv; s != m; s = (s + 1) % Q->nv) loop[ln++] = Q->v[s];
                for (int s = k + 1; s < P->nv; s++) loop[ln++] = P->v[s];
                if (!LmConvex(V, loop, ln, P->n)) continue;
                memcpy(P->v, loop, ln * sizeof(int)); P->nv = ln;
                Q->alive = 0;
                for (int s = 0; s < ln; s++) LM_EDGE_SET(loop[s], loop[(s + 1) % ln], i);
                changed = 1;
                k = -1;                                          /* try its new edges too */
            }
        }
    }
#undef LM_EDGE_SET
    int w = 0;
    for (int i = 0; i < np; i++) if (out->poly[i].alive) out->poly[w++] = out->poly[i];
    out->nPoly = w;
    free(vk); free(vtab); free(etab);
    return 1;
}

/* ── registration ───────────────────────────────────────────────────── */
/* Mean of min(|dz|, 0.15) over the samples, the raster H shifted by (ox, oy). */
static float LmRegCost(const float* H, int w, int h, float rx, float ry, float cell,
                       const float* smp, int ns, float ox, float oy) {
    double s = 0.0;
    for (int k = 0; k < ns; k++) {
        const int i = (int)floorf((smp[k * 3] - ox - rx) / cell), j = (int)floorf((smp[k * 3 + 1] - oy - ry) / cell);
        float d = 0.15f;
        if (i >= 0 && j >= 0 && i < w && j < h) {
            const float z = H[j * w + i];
            if (z > -1e29f) { d = fabsf(smp[k * 3 + 2] - z); if (d > 0.15f) d = 0.15f; }
        }
        s += d;
    }
    return (float)(s / ns);
}

/* The offset (world = local + offset), within halfW of (cx, cy), that puts the samples --
 * world points where downward rays from zTop first met something -- onto the first
 * triangle surface below zTop. tri/g/nTri: local triangles and their grid. *cost: mean
 * height error (m, capped at 0.15 per sample); *distinct: how much worse 0.3 m off is
 * (small = flat ground, the offset isn't pinned). 0 = no samples / out of memory. */
/* The highest walkable surface below zTop per `cell` (local), over every offset within
 * halfW of (cx, cy) the samples can take; -1e30 = none. NULL = too big / out of memory. */
static float* LmRegRaster(const float* tri, int nTri, const LmGrid* g, const float* smp, int ns, float zTop,
                          float cx, float cy, float halfW, float cell, float* rxOut, float* ryOut, int* wOut, int* hOut) {
    float sx0 = smp[0], sx1 = smp[0], sy0 = smp[1], sy1 = smp[1];
    for (int k = 1; k < ns; k++) {
        if (smp[k * 3] < sx0) sx0 = smp[k * 3]; if (smp[k * 3] > sx1) sx1 = smp[k * 3];
        if (smp[k * 3 + 1] < sy0) sy0 = smp[k * 3 + 1]; if (smp[k * 3 + 1] > sy1) sy1 = smp[k * 3 + 1];
    }
    const float rx = sx0 - cx - halfW - 0.5f, ry = sy0 - cy - halfW - 0.5f;
    const int w = (int)((sx1 - sx0 + 2 * halfW + 1.0f) / cell) + 1, h = (int)((sy1 - sy0 + 2 * halfW + 1.0f) / cell) + 1;
    if (w > 1600 || h > 1600) return NULL;
    float* H = (float*)malloc((size_t)w * h * sizeof(float));
    unsigned char* seen = (unsigned char*)calloc(nTri + 1, 1);
    if (!H || !seen) { free(H); free(seen); return NULL; }
    for (int i = 0; i < w * h; i++) H[i] = -1e30f;
    int i0, j0, i1, j1;
    if (LmGridRange(g, rx, ry, rx + w * cell, ry + h * cell, &i0, &j0, &i1, &j1))
    for (int bj = j0; bj <= j1; bj++) for (int bi = i0; bi <= i1; bi++) {
        const int b = bj * g->w + bi;
        for (int q = g->start[b]; q < g->start[b + 1]; q++) {
            const int t = g->idx[q];
            if (seen[t]) continue;
            seen[t] = 1;
            const float* a = tri + t * 9;
            float n[3]; LmNormal(a, n);
            if (fabsf(n[2]) < 0.05f) continue;                         /* walls: no footprint */
            float zmin = a[2]; if (a[5] < zmin) zmin = a[5]; if (a[8] < zmin) zmin = a[8];
            if (zmin > zTop) continue;
            float x0 = a[0], x1 = a[0], y0 = a[1], y1 = a[1];
            for (int k = 1; k < 3; k++) {
                if (a[k * 3] < x0) x0 = a[k * 3]; if (a[k * 3] > x1) x1 = a[k * 3];
                if (a[k * 3 + 1] < y0) y0 = a[k * 3 + 1]; if (a[k * 3 + 1] > y1) y1 = a[k * 3 + 1];
            }
            int ci0 = (int)floorf((x0 - rx) / cell), ci1 = (int)floorf((x1 - rx) / cell);
            int cj0 = (int)floorf((y0 - ry) / cell), cj1 = (int)floorf((y1 - ry) / cell);
            if (ci0 < 0) ci0 = 0; if (cj0 < 0) cj0 = 0; if (ci1 >= w) ci1 = w - 1; if (cj1 >= h) cj1 = h - 1;
            const float d1x = a[3] - a[0], d1y = a[4] - a[1], d2x = a[6] - a[0], d2y = a[7] - a[1];
            const float den = d1x * d2y - d1y * d2x;
            if (fabsf(den) < 1e-12f) continue;
            for (int cj = cj0; cj <= cj1; cj++) for (int ci = ci0; ci <= ci1; ci++) {
                const float px = rx + (ci + 0.5f) * cell - a[0], py = ry + (cj + 0.5f) * cell - a[1];
                const float u = (px * d2y - py * d2x) / den, v = (d1x * py - d1y * px) / den;
                if (u < -1e-5f || v < -1e-5f || u + v > 1.0f + 1e-5f) continue;
                const float z = a[2] + u * (a[5] - a[2]) + v * (a[8] - a[2]);
                if (z <= zTop + 0.001f && z > H[cj * w + ci]) H[cj * w + ci] = z;
            }
        }
    }
    free(seen);
    *rxOut = rx; *ryOut = ry; *wOut = w; *hOut = h;
    return H;
}

static int LmRegister(const float* tri, int nTri, const LmGrid* g, const float* smp, int ns, float zTop,
                      float cx, float cy, float halfW, float* ox, float* oy, float* cost, float* distinct) {
    if (ns < 1) return 0;
    const float cell = 0.05f;
    float rx, ry; int w, h;
    float* H = LmRegRaster(tri, nTri, g, smp, ns, zTop, cx, cy, halfW, cell, &rx, &ry, &w, &h);
    if (!H) return 0;
    float best = 1e30f, bx = cx, by = cy;
    const int nc = (int)(halfW / 0.1f);
    for (int a = -nc; a <= nc; a++) for (int b = -nc; b <= nc; b++) {
        const float c = LmRegCost(H, w, h, rx, ry, cell, smp, ns, cx + a * 0.1f, cy + b * 0.1f);
        if (c < best) { best = c; bx = cx + a * 0.1f; by = cy + b * 0.1f; }
    }
    const float bx0 = bx, by0 = by;
    for (int a = -10; a <= 10; a++) for (int b = -10; b <= 10; b++) {
        const float c = LmRegCost(H, w, h, rx, ry, cell, smp, ns, bx0 + a * 0.01f, by0 + b * 0.01f);
        if (c < best) { best = c; bx = bx0 + a * 0.01f; by = by0 + b * 0.01f; }
    }
    float off = 1e30f;
    const float sh[4][2] = { { 0.3f, 0 }, { -0.3f, 0 }, { 0, 0.3f }, { 0, -0.3f } };
    for (int k = 0; k < 4; k++) {
        const float c = LmRegCost(H, w, h, rx, ry, cell, smp, ns, bx + sh[k][0], by + sh[k][1]);
        if (c < off) off = c;
    }
    free(H);
    *ox = bx; *oy = by; *cost = best; *distinct = off - best;
    return 1;
}

/* v86: how many samples lie on the triangles at offset (ox, oy), exactly: a ray from zTop
 * down to 0.5 m under the sample meets its first surface within tol of the sample.
 * *cov: how many meet any surface at all. */
static int LmRegInliers(const float* tri, const LmGrid* g, const float* smp, int ns, float zTop,
                        float ox, float oy, float tol, int* cov) {
    int in = 0, c = 0;
    for (int k = 0; k < ns; k++) {
        const float* q = smp + k * 3;
        const float p0[3] = { q[0] - ox, q[1] - oy, zTop }, p1[3] = { q[0] - ox, q[1] - oy, q[2] - 0.5f };
        float t;
        if (LmRaySeg(g, tri, p0, p1, 0.0f, &t) < 0) continue;
        c++;
        if (fabsf(p0[2] + (p1[2] - p0[2]) * t - q[2]) <= tol) in++;
    }
    if (cov) *cov = c;
    return in;
}

typedef struct {
    float ox, oy, cost;     /* the offset (world = local + offset) and its mean capped error */
    int   inl, cov;         /* samples on the triangles within 1 cm (exact rays); with any surface */
    int   inl03;            /* the most of them 0.3 m off in x or y (flat ground: about inl) */
    int   rival;            /* the most at any other minimum at least 0.6 m away (a repeat) */
    float rox, roy;         /* where that rival is */
    int   nMin;             /* minima compared */
} LmFit;

/* v86: LmRegister over a wide window (the card path has only the chunk set's seed, which
 * can be 7 m from the level triangles' offset). A 0.2 m search (on ~200 samples) over +-halfW, its best
 * LM_WIDE_K separate minima refined to 1 cm, then judged by exact rays: the winner has the
 * most samples on the triangles; inl03 and rival say whether that is pinned and unique. */
#define LM_WIDE_K 6
static int LmRegisterWide(const float* tri, int nTri, const LmGrid* g, const float* smp, int ns, float zTop,
                          float cx, float cy, float halfW, LmFit* out) {
    memset(out, 0, sizeof(*out));
    if (ns < 1) return 0;
    const float cell = 0.05f, step = 0.2f;
    float rx, ry; int w, h;
    float* H = LmRegRaster(tri, nTri, g, smp, ns, zTop, cx, cy, halfW, cell, &rx, &ry, &w, &h);
    if (!H) return 0;
    /* the coarse pass on at most ~200 of the samples (every k-th), the rest on all */
    const int k = ns > 200 ? (ns + 199) / 200 : 1;
    float* sub = (float*)malloc((size_t)(ns / k + 1) * 12);
    if (!sub) { free(H); return 0; }
    int nsub = 0;
    for (int i = 0; i < ns; i += k) { memcpy(sub + nsub * 3, smp + i * 3, 12); nsub++; }
    const int nc = (int)(halfW / step), side = 2 * nc + 1;
    float* C = (float*)malloc((size_t)side * side * sizeof(float));
    if (!C) { free(H); free(sub); return 0; }
    for (int a = -nc; a <= nc; a++) for (int b = -nc; b <= nc; b++)
        C[(b + nc) * side + a + nc] = LmRegCost(H, w, h, rx, ry, cell, sub, nsub, cx + a * step, cy + b * step);
    free(sub);
    /* the best separate minima: lowest first, none within 0.6 m of a better one */
    float mx[LM_WIDE_K], my[LM_WIDE_K], mc[LM_WIDE_K]; int nm = 0;
    for (int pick = 0; pick < LM_WIDE_K; pick++) {
        int bi = -1; float bc = 1e30f;
        for (int i = 0; i < side * side; i++) {
            if (C[i] >= bc) continue;
            const float x = cx + (i % side - nc) * step, y = cy + (i / side - nc) * step;
            int close = 0;
            for (int m = 0; m < nm && !close; m++) close = fabsf(x - mx[m]) < 0.6f && fabsf(y - my[m]) < 0.6f;
            if (!close) { bc = C[i]; bi = i; }
        }
        if (bi < 0) break;
        mx[nm] = cx + (bi % side - nc) * step; my[nm] = cy + (bi / side - nc) * step; mc[nm] = bc; nm++;
    }
    free(C);
    /* refine each (0.05 m, then 0.01 m), then count exact inliers */
    int inl[LM_WIDE_K], cov[LM_WIDE_K], best = -1;
    for (int m = 0; m < nm; m++) {
        static const float st[2] = { 0.05f, 0.01f };
        static const int   rg[2] = { 4, 5 };
        mc[m] = LmRegCost(H, w, h, rx, ry, cell, smp, ns, mx[m], my[m]);
        for (int r = 0; r < 2; r++) {
            const float x0 = mx[m], y0 = my[m];
            for (int a = -rg[r]; a <= rg[r]; a++) for (int b = -rg[r]; b <= rg[r]; b++) {
                const float c = LmRegCost(H, w, h, rx, ry, cell, smp, ns, x0 + a * st[r], y0 + b * st[r]);
                if (c < mc[m]) { mc[m] = c; mx[m] = x0 + a * st[r]; my[m] = y0 + b * st[r]; }
            }
        }
        inl[m] = LmRegInliers(tri, g, smp, ns, zTop, mx[m], my[m], 0.01f, &cov[m]);
        if (best < 0 || inl[m] > inl[best] || (inl[m] == inl[best] && mc[m] < mc[best])) best = m;
    }
    free(H);
    if (best < 0) return 0;
    out->ox = mx[best]; out->oy = my[best]; out->cost = mc[best]; out->inl = inl[best]; out->cov = cov[best]; out->nMin = nm;
    {   /* the raster is 5 cm: last, the exact rays 2 and 4 cm around the winner */
        const float x0 = out->ox, y0 = out->oy;
        for (int a = -2; a <= 2; a++) for (int b = -2; b <= 2; b++) {
            if (!a && !b) continue;
            int c2;
            const int c = LmRegInliers(tri, g, smp, ns, zTop, x0 + a * 0.02f, y0 + b * 0.02f, 0.01f, &c2);
            if (c > out->inl) { out->inl = c; out->cov = c2; out->ox = x0 + a * 0.02f; out->oy = y0 + b * 0.02f; }
        }
    }
    out->rival = 0; out->rox = out->roy = 0.0f;
    for (int m = 0; m < nm; m++) {
        if (m == best || (fabsf(mx[m] - mx[best]) < 0.6f && fabsf(my[m] - my[best]) < 0.6f)) continue;
        if (inl[m] > out->rival) { out->rival = inl[m]; out->rox = mx[m]; out->roy = my[m]; }
    }
    static const float sh[4][2] = { { 0.3f, 0 }, { -0.3f, 0 }, { 0, 0.3f }, { 0, -0.3f } };
    for (int k = 0; k < 4; k++) {
        const int c = LmRegInliers(tri, g, smp, ns, zTop, out->ox + sh[k][0], out->oy + sh[k][1], 0.01f, NULL);
        if (c > out->inl03) out->inl03 = c;
    }
    return 1;
}
