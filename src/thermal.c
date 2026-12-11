/*
 * thermal.c — finite-volume solver, box-QP baseline and transient beta
 * interval analysis.  See thermal.h for the mathematical specification.
 */
#include "thermal.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* small utilities                                                     */
/* ------------------------------------------------------------------ */

static void *xcalloc(size_t n, size_t sz) {
    void *p = calloc(n, sz);
    if (!p) { fprintf(stderr, "out of memory (%zu x %zu)\n", n, sz); exit(2); }
    return p;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1.0e6;
}

const char *zone_name(int z) {
    switch (z) {
        case 0: return "bottom-left";
        case 1: return "bottom-right";
        case 2: return "top-left";
        case 3: return "top-right";
        default: return "unknown";
    }
}

int grid_index_of(const Grid *g, int i, int j) { return j * g->N + i; }

/* wall Robin coefficients: -x(x=0)->2, +x(x=1)->0.5, -y(y=0)->1, +y(y=1)->0.5 */
static const double WALL_HB[4] = { 2.0, 0.5, 1.0, 0.5 };
static const int DIR_DI[4] = { -1, 1, 0, 0 };
static const int DIR_DJ[4] = { 0, 0, -1, 1 };

static double k_face(double a, double b) { return 2.0 * a * b / (a + b); }

/* ------------------------------------------------------------------ */
/* sparse stencil matvec for A (symmetric 5-point FV operator)        */
/* ------------------------------------------------------------------ */

static void A_matvec(const Grid *g, const double *x, double *y) {
    const int N = g->N, n = g->n;
    const double *d = g->diag, *gx = g->gx, *gy = g->gy;
    for (int p = 0; p < n; p++) {
        int i = p % N, j = p / N;
        double v = d[p] * x[p];
        if (i + 1 < N) v += -gx[p] * x[p + 1];
        if (i > 0)     v += -gx[p - 1] * x[p - 1];
        if (j + 1 < N) v += -gy[p] * x[p + N];
        if (j > 0)     v += -gy[p - N] * x[p - N];
        y[p] = v;
    }
}

static void mv_A_cb(void *ctx, const double *x, double *y) {
    A_matvec((const Grid *)ctx, x, y);
}

/* Crank-Nicolson operator B = M + (dt/2) A, M = h^2 I. */
typedef struct {
    const Grid *g;
    double dt;
    double *au;   /* scratch for A*x */
} CNCtx;

static void mv_B_cb(void *ctx_, const double *x, double *y) {
    CNCtx *c = (CNCtx *)ctx_;
    const Grid *g = c->g;
    A_matvec(g, x, c->au);
    double m = g->h * g->h, half = 0.5 * c->dt;
    for (int p = 0; p < g->n; p++)
        y[p] = m * x[p] + half * c->au[p];
}

/* ------------------------------------------------------------------ */
/* preconditioned conjugate gradient (Jacobi)                          */
/* ------------------------------------------------------------------ */

typedef void (*mv_fn)(void *ctx, const double *x, double *y);

static int cg_solve(int n, mv_fn mv, void *ctx, const double *prec,
                    const double *b, double *x, double rtol, int maxit) {
    double *r = xcalloc((size_t)n, sizeof(double));
    double *p = xcalloc((size_t)n, sizeof(double));
    double *z = xcalloc((size_t)n, sizeof(double));
    double *Ap = xcalloc((size_t)n, sizeof(double));

    mv(ctx, x, r);                 /* r = A x (then r := b - Ax below) */
    double bnorm2 = 0.0, rnorm2 = 0.0;
    for (int i = 0; i < n; i++) { r[i] = b[i] - r[i]; bnorm2 += b[i] * b[i]; rnorm2 += r[i] * r[i]; }
    double bnorm = sqrt(bnorm2);
    if (bnorm == 0.0) { free(r); free(p); free(z); free(Ap); return 0; }
    double rnorm_true = sqrt(rnorm2);

    for (int i = 0; i < n; i++) z[i] = r[i] / prec[i];
    double rz = 0.0;
    for (int i = 0; i < n; i++) { p[i] = z[i]; rz += r[i] * z[i]; }

    int it = 0;
    for (; it < maxit; it++) {
        if (rnorm_true <= rtol * bnorm || rnorm_true <= 1e-15 * bnorm) break;
        mv(ctx, p, Ap);
        double pAp = 0.0;
        for (int i = 0; i < n; i++) pAp += p[i] * Ap[i];
        if (!(pAp > 0.0)) { it = -1; break; }
        double alpha = rz / pAp;
        rnorm2 = 0.0;
        for (int i = 0; i < n; i++) {
            x[i] += alpha * p[i];
            r[i] -= alpha * Ap[i];
            rnorm2 += r[i] * r[i];
        }
        rnorm_true = sqrt(rnorm2);
        for (int i = 0; i < n; i++) z[i] = r[i] / prec[i];
        double rz_new = 0.0;
        for (int i = 0; i < n; i++) rz_new += r[i] * z[i];
        double beta = rz_new / rz;
        for (int i = 0; i < n; i++) p[i] = z[i] + beta * p[i];
        rz = rz_new;
    }

    free(r); free(p); free(z); free(Ap);
    return it;
}

/* ------------------------------------------------------------------ */
/* parallel precomputation of unit-zone CN step responses            */
/* ------------------------------------------------------------------ */

typedef struct { Grid *g; int z; int rc; } RZoneArg;

static void *build_R_zone(void *arg) {
    RZoneArg *a = (RZoneArg *)arg;
    Grid *g = a->g;
    int z = a->z, n = g->n;
    double dt = WAFER_TMAX / WAFER_NSTEPS;
    double *u = (double *)xcalloc(n, sizeof(double));
    double *au = (double *)xcalloc(n, sizeof(double));
    double *rhs = (double *)xcalloc(n, sizeof(double));
    double *precB = (double *)xcalloc(n, sizeof(double));
    for (int p = 0; p < n; p++) precB[p] = g->h * g->h + 0.5 * dt * g->diag[p];
    CNCtx ctx = { g, dt, au };
    double *Rz = &g->R[(size_t)z * (WAFER_NSTEPS + 1) * WAFER_NCORE];
    a->rc = 0;
    for (int s = 1; s <= WAFER_NSTEPS; s++) {
        A_matvec(g, u, au);
        for (int p = 0; p < n; p++) {
            double bz = (g->zone[p] == z) ? g->h * g->h : 0.0;
            rhs[p] = g->h * g->h * u[p] - 0.5 * dt * au[p] + dt * bz;
        }
        int it = cg_solve(n, mv_B_cb, &ctx, precB, rhs, u, 1e-10, 2000);
        if (it < 0) {
            fprintf(stderr, "grid N=%d: transient CG failed z=%d s=%d\n", g->N, z, s);
            a->rc = -1;
            break;
        }
        for (int c = 0; c < WAFER_NCORE; c++) {
            int off = c * g->core_n;
            double sum = 0.0;
            for (int t = 0; t < g->core_n; t++) sum += u[g->core_idx[off + t]];
            Rz[(size_t)s * WAFER_NCORE + c] = sum / g->core_n;
        }
    }
    free(u); free(au); free(rhs); free(precB);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* grid construction                                                   */
/* ------------------------------------------------------------------ */

Grid *grid_new(int N) {
    if (N != 32 && N != 64) return NULL;
    double t0 = now_ms();
    Grid *g = (Grid *)xcalloc(1, sizeof(Grid));
    g->N = N; g->n = N * N; g->h = 1.0 / N;
    const int n = g->n;
    g->k     = (double *)xcalloc(n, sizeof(double));
    g->zone  = (int *)xcalloc(n, sizeof(int));
    g->diag  = (double *)xcalloc(n, sizeof(double));
    g->gx    = (double *)xcalloc(n, sizeof(double));
    g->gy    = (double *)xcalloc(n, sizeof(double));
    g->K     = (double *)xcalloc((size_t)n * WAFER_NZONE, sizeof(double));
    g->R     = (double *)xcalloc((size_t)WAFER_NZONE * (WAFER_NSTEPS + 1) * WAFER_NCORE,
                                 sizeof(double));
    g->core_n = (N / 8) * (N / 8);
    g->core_idx = (int *)xcalloc((size_t)WAFER_NCORE * g->core_n, sizeof(int));
    g->nw = (N / 2) * (N / 2);
    g->wcells = (int *)xcalloc((size_t)g->nw, sizeof(int));

    for (int j = 0; j < N; j++) {
        for (int i = 0; i < N; i++) {
            int p = j * N + i;
            int inW = (i >= N / 4 && i < 3 * N / 4 && j >= N / 4 && j < 3 * N / 4);
            g->k[p] = inW ? 1.0 : 0.25;
            int z;
            if (i < N / 2 && j < N / 2) z = 0;
            else if (i >= N / 2 && j < N / 2) z = 1;
            else if (i < N / 2 && j >= N / 2) z = 2;
            else z = 3;
            g->zone[p] = z;
        }
    }

    /* assemble stencil */
    for (int j = 0; j < N; j++) {
        for (int i = 0; i < N; i++) {
            int p = j * N + i;
            double kp = g->k[p];
            for (int d = 0; d < 4; d++) {
                int ni = i + DIR_DI[d], nj = j + DIR_DJ[d];
                if (ni >= 0 && ni < N && nj >= 0 && nj < N) {
                    int q = nj * N + ni;
                    double kf = k_face(kp, g->k[q]);
                    g->diag[p] += kf;
                    if (d == 1) g->gx[p] = kf;   /* +x */
                    if (d == 3) g->gy[p] = kf;   /* +y */
                } else {
                    /* Robin face via series resistance h/2-k cell + Robin film */
                    double hb = WALL_HB[d];
                    double cb = hb * g->h * kp / (kp + hb * g->h / 2.0);
                    g->diag[p] += cb;
                }
            }
        }
    }

    /* core cell lists (4x4 cores inside W) */
    for (int b = 0; b < 4; b++) {
        for (int a = 0; a < 4; a++) {
            int c = b * 4 + a;
            int i0 = N / 4 + a * (N / 8);
            int j0 = N / 4 + b * (N / 8);
            int off = c * g->core_n;
            int t = 0;
            for (int j = j0; j < j0 + N / 8; j++)
                for (int i = i0; i < i0 + N / 8; i++)
                    g->core_idx[off + t++] = j * N + i;
        }
    }
    {
        int t = 0;
        for (int j = N / 4; j < 3 * N / 4; j++)
            for (int i = N / 4; i < 3 * N / 4; i++)
                g->wcells[t++] = j * N + i;
    }

    /* cached steady basis K[:,z]: A K_z = h^2 1_{zone z} */
    double *b = (double *)xcalloc(n, sizeof(double));
    double *x = (double *)xcalloc(n, sizeof(double));
    for (int z = 0; z < WAFER_NZONE; z++) {
        for (int p = 0; p < n; p++) b[p] = (g->zone[p] == z) ? g->h * g->h : 0.0;
        memset(x, 0, (size_t)n * sizeof(double));
        int it = cg_solve(n, mv_A_cb, g, g->diag, b, x, 1e-12, 4000);
        if (it < 0) { fprintf(stderr, "grid N=%d: steady CG failed (z=%d)\n", N, z); return NULL; }
        for (int p = 0; p < n; p++) g->K[p * WAFER_NZONE + z] = x[p];
    }
    free(b); free(x);

    /* precompute the four unit-zone CN response series in parallel */
    pthread_t th[WAFER_NZONE];
    RZoneArg rargs[WAFER_NZONE];
    for (int z = 0; z < WAFER_NZONE; z++) {
        rargs[z].g = g; rargs[z].z = z; rargs[z].rc = 0;
        if (pthread_create(&th[z], NULL, build_R_zone, &rargs[z]) != 0) {
            fprintf(stderr, "pthread_create failed for R zone %d\n", z);
            return NULL;
        }
    }
    for (int z = 0; z < WAFER_NZONE; z++) pthread_join(th[z], NULL);
    for (int z = 0; z < WAFER_NZONE; z++)
        if (rargs[z].rc != 0) return NULL;

    if (getenv("WAFER_TIMING"))
        fprintf(stderr, "grid N=%d ready in %.1f ms\n", N, now_ms() - t0);
    return g;
}

void grid_free(Grid *g) {
    if (!g) return;
    free(g->k); free(g->zone); free(g->diag); free(g->gx); free(g->gy);
    free(g->K); free(g->R); free(g->core_idx); free(g->wcells);
    free(g);
}

AppGrids *app_grids_new(void) {
    AppGrids *ag = (AppGrids *)xcalloc(1, sizeof(AppGrids));
    double t0 = now_ms();
    ag->g32 = grid_new(32);
    ag->g64 = grid_new(64);
    if (!ag->g32 || !ag->g64) { app_grids_free(ag); return NULL; }
    if (getenv("WAFER_TIMING"))
        fprintf(stderr, "both grids ready in %.1f ms\n", now_ms() - t0);
    return ag;
}

void app_grids_free(AppGrids *ag) {
    if (!ag) return;
    grid_free(ag->g32); grid_free(ag->g64); free(ag);
}

Grid *app_grid(AppGrids *ag, int N) { return N == 32 ? ag->g32 : ag->g64; }

/* ------------------------------------------------------------------ */
/* 4x4 Gaussian solve with partial pivoting                            */
/* ------------------------------------------------------------------ */

static int solve4(double A[4][4], double rhs[4], double x[4]) {
    for (int col = 0; col < 4; col++) {
        int piv = col;
        for (int r = col + 1; r < 4; r++)
            if (fabs(A[r][col]) > fabs(A[piv][col])) piv = r;
        if (fabs(A[piv][col]) < 1e-14) return -1;
        if (piv != col) {
            for (int c = 0; c < 4; c++) { double t = A[col][c]; A[col][c] = A[piv][c]; A[piv][c] = t; }
            double t = rhs[col]; rhs[col] = rhs[piv]; rhs[piv] = t;
        }
        for (int r = col + 1; r < 4; r++) {
            double f = A[r][col] / A[col][col];
            for (int c = col; c < 4; c++) A[r][c] -= f * A[col][c];
            rhs[r] -= f * rhs[col];
        }
    }
    for (int r = 3; r >= 0; r--) {
        double s = rhs[r];
        for (int c = r + 1; c < 4; c++) s -= A[r][c] * x[c];
        x[r] = s / A[r][r];
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* baseline box QP                                                     */
/* ------------------------------------------------------------------ */

int solve_baseline(const Grid *g, double delta, double M, Baseline *o, int *accepted) {
    memset(o, 0, sizeof(*o));
    const int n = g->n;
    double H[4][4] = {{0,0,0,0},{0,0,0,0},{0,0,0,0},{0,0,0,0}};
    double f[4] = {0,0,0,0};
    double c = 0.0;
    double w = g->h * g->h;

    for (int wi = 0; wi < g->nw; wi++) {
        int p = g->wcells[wi];
        for (int z1 = 0; z1 < 4; z1++) {
            double k1 = g->K[p * 4 + z1];
            f[z1] += -w * k1 * 4.0;
            for (int z2 = 0; z2 < 4; z2++)
                H[z1][z2] += w * k1 * g->K[p * 4 + z2];
        }
        c += w * 16.0;
    }

    double bestJ = INFINITY;
    double bestq[4] = {0,0,0,0};
    int bestPat = -1;
    for (int pat = 0; pat < 81; pat++) {
        int digit[4], t = pat;
        for (int z = 0; z < 4; z++) { digit[z] = t % 3; t /= 3; }
        double q[4] = {0,0,0,0};
        int freez[4], nf = 0;
        for (int z = 0; z < 4; z++) {
            if (digit[z] == 2) q[z] = M;
            else if (digit[z] == 0) freez[nf++] = z;
        }
        if (nf > 0) {
            double A[4][4], rhs[4];
            for (int a = 0; a < nf; a++) {
                int zf = freez[a];
                rhs[a] = -f[zf];
                for (int bb = 0; bb < nf; bb++) A[a][bb] = H[zf][freez[bb]];
                for (int z = 0; z < 4; z++)
                    if (digit[z] == 2) rhs[a] -= H[zf][z] * M;
            }
            /* zero unused entries of A/rhs for solve4 (it only touches nf, but
               solve4 assumes 4x4; pad with identity-ish via local copy) */
            double A4[4][4] = {{1,0,0,0},{0,1,0,0},{0,0,1,0},{0,0,0,1}};
            double r4[4] = {0,0,0,0}, x4[4] = {0,0,0,0};
            for (int a = 0; a < nf; a++) {
                r4[a] = rhs[a];
                for (int bb = 0; bb < nf; bb++) A4[a][bb] = A[a][bb];
            }
            if (solve4(A4, r4, x4) != 0) continue;
            int bad = 0;
            for (int a = 0; a < nf; a++) {
                double qv = x4[a];
                if (qv < -1e-8 || qv > M + 1e-8) { bad = 1; break; }
                q[freez[a]] = qv < 0 ? 0 : (qv > M ? M : qv);
            }
            if (bad) continue;
        }
        double J = c;
        for (int z1 = 0; z1 < 4; z1++) {
            J += 2.0 * f[z1] * q[z1];
            for (int z2 = 0; z2 < 4; z2++) J += H[z1][z2] * q[z1] * q[z2];
        }
        if (J < bestJ - 1e-13) { bestJ = J; memcpy(bestq, q, sizeof(q)); bestPat = pat; }
    }
    if (bestPat < 0) return -1;

    memcpy(o->q, bestq, sizeof(o->q));
    o->J = bestJ;
    o->J_mean = bestJ / 0.25;
    o->rms = sqrt(bestJ > 0 ? bestJ / 0.25 : 0.0);
    o->pattern = bestPat;

    double *u = (double *)xcalloc(n, sizeof(double));
    double *au = (double *)xcalloc(n, sizeof(double));
    double umax = 0.0;
    for (int p = 0; p < n; p++) {
        double v = 0.0;
        for (int z = 0; z < 4; z++) v += g->K[p * 4 + z] * bestq[z];
        u[p] = v;
        if (fabs(v) > umax) umax = fabs(v);
    }
    o->u_max = umax;
    for (int c = 0; c < 16; c++) {
        int off = c * g->core_n;
        double s = 0.0;
        for (int t = 0; t < g->core_n; t++) s += u[g->core_idx[off + t]];
        o->core[c] = s / g->core_n;
        o->dev[c] = o->core[c] - 4.0;
        if (fabs(o->dev[c]) > o->maxdev) o->maxdev = fabs(o->dev[c]);
    }

    A_matvec(g, u, au);
    double tot_rhs = 0.0, tot_au = 0.0, rowres = 0.0;
    for (int z = 0; z < 4; z++) tot_rhs += bestq[z] / 4.0;
    for (int p = 0; p < n; p++) {
        tot_au += au[p];
        double src = (g->zone[p] == 0 ? bestq[0] :
                      g->zone[p] == 1 ? bestq[1] :
                      g->zone[p] == 2 ? bestq[2] : bestq[3]) * g->h * g->h;
        double rr = fabs(au[p] - src);
        if (rr > rowres) rowres = rr;
    }
    o->heat_gap = fabs(tot_rhs - tot_au);
    o->row_res = rowres;
    free(u); free(au);

    if (accepted) *accepted = (o->maxdev <= delta + 1e-9) ? 1 : 0;
    return 0;
}

/* ------------------------------------------------------------------ */
/* order: minimal beta over the whole interval [0,tau]                 */
/* ------------------------------------------------------------------ */

int solve_order(const Grid *g, const Baseline *b, double M, int k,
                double tau, double e, OrderResult *o) {
    memset(o, 0, sizeof(*o));
    o->status = ORDER_SCRAPPED;
    o->reason = NULL;
    if (k < 0 || k > 3 || !(tau > 0.0) || tau > WAFER_TMAX + 1e-9 || !(e > 0.0)) {
        o->reason = "bad_params";
        return -1;
    }
    int it = (int)lround(tau / WAFER_TMAX * WAFER_NSTEPS);
    if (it < 1) it = 1;
    if (it > WAFER_NSTEPS) it = WAFER_NSTEPS;

    double maxq = 0.0;
    for (int j = 0; j < 4; j++) if (j != k && b->q[j] > maxq) maxq = b->q[j];
    double cap = M - maxq;
    o->cap = cap;
    double lo = 0.0, hi = cap;
    int bind_t = -1, bind_c = -1;
    double bind_lo = -1e300;

    for (int ti = 0; ti <= it; ti++) {
        for (int c = 0; c < 16; c++) {
            size_t base = ((size_t)k * (WAFER_NSTEPS + 1) + ti) * 16 + c;
            double Rk = g->R[base];
            double P = 0.0;
            for (int j = 0; j < 4; j++)
                if (j != k)
                    P += g->R[((size_t)j * (WAFER_NSTEPS + 1) + ti) * 16 + c];
            double bt = b->dev[c] - b->q[k] * Rk;
            double U = e - bt;        /* beta*P <= U */
            double Lb = -e - bt;      /* beta*P >= Lb */
            double bl, bh;
            if (fabs(P) < 1e-14) {
                if (!(Lb <= 1e-10 && U >= -1e-10)) {
                    o->reason = "constant_violation";
                    o->bind_t = ti; o->bind_c = c;
                    return 0;
                }
                continue;
            }
            if (P > 0) { bl = Lb / P; bh = U / P; }
            else        { bl = U / P; bh = Lb / P; }
            if (bl > lo) { lo = bl; bind_t = ti; bind_c = c; bind_lo = bl; }
            if (bh < hi) hi = bh;
        }
    }
    o->lo = lo; o->hi = hi; o->bind_t = bind_t; o->bind_c = bind_c;

    if (cap < -1e-9 || lo > hi + 1e-8 || lo > cap + 1e-8) {
        o->reason = "no_feasible_beta";
        return 0;
    }
    double beta = lo > 0.0 ? lo : 0.0;
    if (beta > hi + 1e-8 || beta > cap + 1e-8) {
        o->reason = "no_feasible_beta";
        return 0;
    }

    /* direct verification of the band on the sampled trajectory */
    double worst = 0.0; int wt = 0, wc = 0;
    for (int ti = 0; ti <= it; ti++) {
        for (int c = 0; c < 16; c++) {
            double Rk = g->R[((size_t)k * (WAFER_NSTEPS + 1) + ti) * 16 + c];
            double P = 0.0;
            for (int j = 0; j < 4; j++)
                if (j != k)
                    P += g->R[((size_t)j * (WAFER_NSTEPS + 1) + ti) * 16 + c];
            double D = b->dev[c] - b->q[k] * Rk + beta * P;
            if (fabs(D) > worst) { worst = fabs(D); wt = ti; wc = c; }
        }
    }
    o->status = ORDER_SIGNED;
    o->beta = beta;
    o->worst = worst;
    o->bind_t = wt; o->bind_c = wc;
    (void)bind_lo;
    return 0;
}

/* ------------------------------------------------------------------ */
/* canonical acceptance scenario set                                   */
/* ------------------------------------------------------------------ */

int run_acceptance(AppGrids *ag, AcceptReport *r) {
    double t0 = now_ms();
    Baseline b14_32, b14_64, b95_32, b95_64;
    int acc14_64 = 0, acc01_95 = 0, acc20_95 = 0;
    solve_baseline(ag->g32, 0.2, 14.0, &b14_32, NULL);
    solve_baseline(ag->g64, 0.2, 14.0, &b14_64, &acc14_64);
    solve_baseline(ag->g32, 0.2, 9.5, &b95_32, NULL);
    solve_baseline(ag->g64, 0.1, 9.5, &b95_64, &acc01_95);
    { int a20; solve_baseline(ag->g64, 0.2, 9.5, &b95_64, &a20); acc20_95 = a20; }

    OrderResult o3_14_64, o1_14_64, o3_14_32, o1_14_32;
    OrderResult o3_95_64, o1_95_64;
    solve_order(ag->g64, &b14_64, 14.0, 3, 0.8, 0.35, &o3_14_64);
    solve_order(ag->g64, &b14_64, 14.0, 1, 0.8, 0.42, &o1_14_64);
    solve_order(ag->g32, &b14_32, 14.0, 3, 0.8, 0.35, &o3_14_32);
    solve_order(ag->g32, &b14_32, 14.0, 1, 0.8, 0.42, &o1_14_32);
    solve_order(ag->g64, &b95_64, 9.5, 3, 0.8, 0.35, &o3_95_64);
    solve_order(ag->g64, &b95_64, 9.5, 1, 0.8, 0.42, &o1_95_64);

    r->sign14_64 = b14_64.maxdev; r->sign14_32 = b14_32.maxdev;
    r->sign95_64 = b95_64.maxdev; r->sign95_32 = b95_32.maxdev;
    r->b3_14_64 = o3_14_64.beta;  r->b3_14_32 = o3_14_32.beta;
    r->b1_14_64 = o1_14_64.beta;  r->b1_14_32 = o1_14_32.beta;
    r->acc01_95_64 = acc01_95;
    r->scrap3_95_64 = (o3_95_64.status == ORDER_SCRAPPED);
    r->scrap1_95_64 = (o1_95_64.status == ORDER_SCRAPPED);
    r->heat_gap_max = b14_64.heat_gap;
    if (b14_32.heat_gap > r->heat_gap_max) r->heat_gap_max = b14_32.heat_gap;
    if (b95_64.heat_gap > r->heat_gap_max) r->heat_gap_max = b95_64.heat_gap;
    if (b95_32.heat_gap > r->heat_gap_max) r->heat_gap_max = b95_32.heat_gap;
    r->elapsed_ms = now_ms() - t0;
    (void)acc14_64; (void)acc20_95;
    return 0;
}
