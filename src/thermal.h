/*
 * thermal.h — Wafer thermal sign-off solver (C11, no external dependencies).
 *
 * Model (see task spec):
 *   Domain [0,1]^2, four supply zones (quadrants):
 *     0 = bottom-left (x<1/2,y<1/2), 1 = bottom-right,
 *     2 = top-left,                  3 = top-right.
 *   W = [1/4,3/4]^2 is split into a 4x4 array of cores; k=1 inside W,
 *   k=0.25 outside W; harmonic face conductivity enforces heat-flux continuity.
 *   PDE: u_t = div(k grad u) + q.
 *   Robin walls (-k du/dn = h u, ambient 0):
 *     x=0 -> h=2,  y=0 -> h=1,  x=1 and y=1 -> h=0.5.
 *
 * Discretisation: cell-centred finite volumes on an N x N uniform grid
 * (N=32 and N=64; the fine N=64 grid is authoritative).  Robin boundary
 * faces use the flux-consistent series resistance of half a cell plus the
 * Robin film, which is second-order accurate and keeps the discrete heat
 * budget exactly conservative.
 *
 * Baseline: minimise J(q)=h^2 sum_{cells in W}(u-4)^2 over q in [0,M]^4
 * (convex box QP, solved by active-set enumeration of the 3^4 bound
 * patterns).  Sign-off metric is the achieved maximum core-average
 * deviation s = max_c |ubar_c - 4|; the baseline is accepted iff
 * s <= delta.
 *
 * Orders: for a ticket (k, tau, e), starting from the signed steady
 * baseline, zone k is switched to q=0 and every other zone receives an
 * extra beta (subject to q_j+beta <= M).  By linearity the transient is
 * built from precomputed unit-zone Crank-Nicolson step responses R[z,t,c];
 * the whole-interval band constraint |ubar_c(t)-4| <= e becomes a set of
 * linear inequalities in beta, intersected to the minimal feasible beta.
 * No feasible beta -> wafer scrapped.
 */
#ifndef WAFER_THERMAL_H
#define WAFER_THERMAL_H

#include <stddef.h>

#define WAFER_MAX_GRID 64
#define WAFER_NCORE 16
#define WAFER_NZONE 4
#define WAFER_TMAX 2.0
#define WAFER_NSTEPS 500           /* CN steps over [0,2], dt=0.004 (converged to <2e-5) */
#define WAFER_MAX_ORDERS 8

typedef struct {
    int N;                 /* cells per side (32 or 64) */
    int n;                 /* N*N unknowns */
    double h;
    double *k;             /* n cell conductivities */
    int    *zone;          /* n zone id 0..3 */
    double *diag;          /* A diagonal */
    double *gx;            /* conductance to +x face, 0 at x=N-1 */
    double *gy;            /* conductance to +y face, 0 at y=N-1 */
    double *K;             /* n*4 steady basis, u[p*4+z] = response to unit q_z */
    double *R;             /* 4*(NSTEPS+1)*16 core step responses */
    int    *core_idx;      /* 16 * core_cap cell indices */
    int      core_n;       /* cells per core = (N/8)^2 */
    int     *wcells;       /* NW = (N/2)^2 cells of W */
    int      nw;
} Grid;

typedef struct {
    double J;              /* integral_W (u-4)^2 dA */
    double J_mean;         /* J / |W|, |W| = 1/4 */
    double rms;            /* sqrt(J_mean) */
    double q[WAFER_NZONE];
    double u_max;          /* max |u| (diagnostic) */
    double core[WAFER_NCORE];   /* core averages */
    double dev[WAFER_NCORE];    /* core - 4 */
    double maxdev;         /* max |dev|  -> sign-off value */
    double heat_gap;       /* discrete heat-budget residual */
    double row_res;        /* max row residual of A u = source */
    int    pattern;        /* active-set pattern index */
} Baseline;

typedef enum { ORDER_SIGNED = 0, ORDER_SCRAPPED = 1 } OrderStatus;

typedef struct {
    OrderStatus status;
    double beta;           /* minimal compensation (signed) */
    double worst;          /* max |ubar-4| at beta over [0,tau] */
    double lo, hi, cap;    /* feasible interval / headroom */
    int    bind_t;         /* binding time sample index */
    int    bind_c;         /* binding core */
    const char *reason;    /* when scrapped */
} OrderResult;

/* Build a grid (matrix, cached steady basis K and transient responses R).
 * Returns NULL on allocation failure. */
Grid *grid_new(int N);
void  grid_free(Grid *g);

/* Solve the box-QP baseline for given delta/M.  delta is only used for the
 * acceptance flag returned via *accepted (maxdev <= delta). */
int solve_baseline(const Grid *g, double delta, double M, Baseline *out, int *accepted);

/* Evaluate one add/remove order against an existing baseline (same M). */
int solve_order(const Grid *g, const Baseline *b, double M, int k,
                double tau, double e, OrderResult *out);

typedef struct {
    Grid *g32;
    Grid *g64;
} AppGrids;

AppGrids *app_grids_new(void);   /* builds both grids (K + CN responses) */
void      app_grids_free(AppGrids *ag);
Grid     *app_grid(AppGrids *ag, int N);

/* Convenience: run the canonical acceptance scenario set.  All numbers are
 * written into caller-provided JSON-free plain structs; returns 0 always. */
typedef struct {
    double sign14_64, sign14_32;
    double b3_14_64, b3_14_32;
    double b1_14_64, b1_14_32;
    int    acc01_95_64;                 /* 1 if (delta=.1,M=9.5) accepted (expect 0) */
    double sign95_64, sign95_32;
    int    scrap3_95_64, scrap1_95_64;  /* 1 if scrapped (expect 1) */
    double heat_gap_max;
    double elapsed_ms;
} AcceptReport;

int run_acceptance(AppGrids *ag, AcceptReport *rep);

/* Small helpers exposed for the server / self-check. */
const char *zone_name(int z);
int  grid_index_of(const Grid *g, int i, int j);

#endif
