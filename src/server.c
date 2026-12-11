/*
 * server.c — tiny dependency-free HTTP/1.1 sign-off service.
 * Serves the wafer sign-off page (web/) and the JSON API backed by
 * thermal.c.  State (active baseline + record log) persists under
 * WAFER_DATA_DIR so container restarts keep the sign-off history.
 */
#include "thermal.h"
#include "json.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1.0e6;
}

typedef struct {
    char id[48];
    long ts;
    char kind[16];
    char *json;
} Rec;

typedef struct {
    AppGrids *ag;
    char web_dir[512];
    char data_dir[512];
    pthread_mutex_t lock;
    long seq;
    int has_active;
    char active_id[48];
    double active_delta, active_M;
    Baseline active_b64, active_b32;
    Rec *recs;
    size_t nrec, caprec;
    char *accept_json;   /* startup snapshot of /api/acceptance, injected into index.html */
} App;

typedef struct { int fd; App *app; } Conn;

/* ---------------- helpers ---------------- */

static void die(const char *msg) { perror(msg); exit(1); }

static void ensure_dir(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) return;
    if (mkdir(path, 0777) != 0 && errno != EEXIST) die("mkdir data dir");
}

static long now_unix(void) { return (long)time(NULL); }

static void send_all(int fd, const char *d, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t k = send(fd, d + off, n - off, MSG_NOSIGNAL);
        if (k < 0) { if (errno == EINTR) continue; return; }
        off += (size_t)k;
    }
}

static void send_response(int fd, int status, const char *ctype, const char *body, size_t len) {
    char hdr[1024];
    const char *reason = status == 200 ? "OK" : status == 204 ? "No Content" :
                         status == 400 ? "Bad Request" : status == 404 ? "Not Found" :
                         status == 405 ? "Method Not Allowed" : status == 409 ? "Conflict" :
                         status == 500 ? "Internal Server Error" : "OK";
    int hn = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s; charset=utf-8\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET,POST,OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type\r\n"
        "\r\n", status, reason, ctype, len);
    send_all(fd, hdr, (size_t)hn);
    if (status != 204) send_all(fd, body, len);
}

static void send_json_str(int fd, int status, const JBuf *b) {
    send_response(fd, status, "application/json", b->buf, b->len);
}

static void send_json_raw(int fd, int status, const char *s) {
    send_response(fd, status, "application/json", s, strlen(s));
}

/* ---------------- persistence ---------------- */

static void state_path(App *app, char *out, size_t n, const char *name) {
    snprintf(out, n, "%s/%s", app->data_dir, name);
}

static void write_file_atomic(const char *path, const char *data, size_t len) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror("open tmp state"); return; }
    size_t off = 0;
    while (off < len) { ssize_t k = write(fd, data + off, len - off); if (k <= 0) break; off += (size_t)k; }
    close(fd);
    if (rename(tmp, path) != 0) perror("rename state");
}

static void app_persist_state_locked(App *app) {
    JBuf b; jb_init(&b);
    jb_puts(&b, "{\"version\":1,\"seq\":");
    jb_printf(&b, "%ld", app->seq);
    if (app->has_active) {
        jb_puts(&b, ",\"active\":{\"id\":");
        jb_json_escape(&b, app->active_id);
        /* build a compact active object from reconstructed baseline */
        jb_printf(&b, ",\"delta\":%.10g,\"M\":%.10g,\"signed_value\":%.10g,\"q64\":[",
                   app->active_delta, app->active_M, app->active_b64.maxdev);
        for (int z = 0; z < 4; z++) { if (z) jb_putc(&b, ','); jb_num(&b, app->active_b64.q[z]); }
        jb_puts(&b, "],\"dev64\":[");
        for (int c = 0; c < 16; c++) { if (c) jb_putc(&b, ','); jb_num(&b, app->active_b64.dev[c]); }
        jb_puts(&b, "],\"q32\":[");
        for (int z = 0; z < 4; z++) { if (z) jb_putc(&b, ','); jb_num(&b, app->active_b32.q[z]); }
        jb_puts(&b, "],\"dev32\":[");
        for (int c = 0; c < 16; c++) { if (c) jb_putc(&b, ','); jb_num(&b, app->active_b32.dev[c]); }
        jb_puts(&b, "]}");
    } else {
        jb_puts(&b, ",\"active\":null");
    }
    jb_putc(&b, '}');
    char path[600]; state_path(app, path, sizeof(path), "state.json");
    write_file_atomic(path, b.buf, b.len);
    jb_free(&b);
}

static void app_append_record_locked(App *app, const char *kind, const char *id, long ts, const char *json) {
    if (app->nrec == app->caprec) {
        app->caprec = app->caprec ? app->caprec * 2 : 32;
        app->recs = (Rec *)realloc(app->recs, app->caprec * sizeof(Rec));
    }
    Rec *r = &app->recs[app->nrec++];
    snprintf(r->id, sizeof(r->id), "%s", id);
    r->ts = ts;
    snprintf(r->kind, sizeof(r->kind), "%s", kind);
    r->json = strdup(json);
    char path[600]; state_path(app, path, sizeof(path), "records.jsonl");
    FILE *f = fopen(path, "a");
    if (f) { fputs(json, f); fputc('\n', f); fclose(f); }
}

static void app_load(App *app) {
    ensure_dir(app->data_dir);
    char path[600]; state_path(app, path, sizeof(path), "state.json");
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        if (sz > 0 && sz < 4 * 1024 * 1024) {
            char *buf = (char *)malloc((size_t)sz + 1);
            size_t rd = fread(buf, 1, (size_t)sz, f); buf[rd] = 0;
            JVal *root = json_parse(buf, rd);
            if (root) {
                JVal *seq = j_obj_get(root, "seq");
                if (seq && seq->type == J_NUM) app->seq = (long)seq->numv;
                JVal *act = j_obj_get(root, "active");
                if (act && act->type == J_OBJ) {
                    app->has_active = 1;
                    JVal *idv = j_obj_get(act, "id");
                    snprintf(app->active_id, sizeof(app->active_id), "%s", j_as_str(idv, "restored"));
                    app->active_delta = j_as_num(j_obj_get(act, "delta"), 0.2);
                    app->active_M = j_as_num(j_obj_get(act, "M"), 14.0);
                    JVal *q64 = j_obj_get(act, "q64"), *d64 = j_obj_get(act, "dev64");
                    JVal *q32 = j_obj_get(act, "q32"), *d32 = j_obj_get(act, "dev32");
                    for (int z = 0; z < 4; z++) {
                        app->active_b64.q[z] = j_as_num(j_arr_get(q64, (size_t)z), 0);
                        app->active_b32.q[z] = j_as_num(j_arr_get(q32, (size_t)z), 0);
                    }
                    for (int c = 0; c < 16; c++) {
                        app->active_b64.dev[c] = j_as_num(j_arr_get(d64, (size_t)c), 0);
                        app->active_b32.dev[c] = j_as_num(j_arr_get(d32, (size_t)c), 0);
                    }
                    app->active_b64.maxdev = j_as_num(j_obj_get(act, "signed_value"), 0);
                    app->active_b32.maxdev = app->active_b64.maxdev;
                }
                json_free(root);
            }
            free(buf);
        }
        fclose(f);
    }
    state_path(app, path, sizeof(path), "records.jsonl");
    f = fopen(path, "rb");
    if (f) {
        char *line = NULL; size_t cap = 0; ssize_t ll;
        while ((ll = getline(&line, &cap, f)) > 0) {
            while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r')) line[--ll] = 0;
            if (ll == 0) continue;
            if (app->nrec == app->caprec) {
                app->caprec = app->caprec ? app->caprec * 2 : 64;
                app->recs = (Rec *)realloc(app->recs, app->caprec * sizeof(Rec));
            }
            Rec *r = &app->recs[app->nrec++];
            r->id[0] = 0; r->ts = 0; r->kind[0] = 0;
            r->json = strdup(line);
        }
        free(line);
        fclose(f);
    }
}

/* ---------------- JSON emitters ---------------- */

static void emit_grid_summary(JBuf *b, int N, const Baseline *B) {
    jb_printf(b, "{\"grid\":%d,\"signed_value\":", N);
    jb_num(b, B->maxdev);
    jb_puts(b, ",\"max_core_dev\":"); jb_num(b, B->maxdev);
    jb_puts(b, ",\"objective_J\":"); jb_num(b, B->J);
    jb_puts(b, ",\"objective_mean\":"); jb_num(b, B->J_mean);
    jb_puts(b, ",\"rms\":"); jb_num(b, B->rms);
    jb_puts(b, ",\"heat_balance_gap\":"); jb_printf(b, "%.3e", B->heat_gap);
    jb_puts(b, ",\"row_residual\":"); jb_printf(b, "%.3e", B->row_res);
    jb_puts(b, ",\"q\":[");
    for (int z = 0; z < 4; z++) { if (z) jb_putc(b, ','); jb_num(b, B->q[z]); }
    jb_puts(b, "],\"cores\":[");
    for (int c = 0; c < 16; c++) { if (c) jb_putc(b, ','); jb_num(b, B->core[c]); }
    jb_puts(b, "],\"core_dev\":[");
    for (int c = 0; c < 16; c++) { if (c) jb_putc(b, ','); jb_num(b, B->dev[c]); }
    jb_puts(b, "]}");
}

static void emit_order_grid(JBuf *b, int N, const OrderResult *o) {
    jb_printf(b, "{\"grid\":%d,\"status\":\"%s\"", N, o->status == ORDER_SIGNED ? "signed" : "scrapped");
    if (o->status == ORDER_SIGNED) {
        jb_puts(b, ",\"beta\":"); jb_num(b, o->beta);
        jb_puts(b, ",\"worst_dev\":"); jb_num(b, o->worst);
    } else {
        jb_puts(b, ",\"beta\":null");
        jb_puts(b, ",\"reason\":"); jb_json_escape(b, o->reason ? o->reason : "infeasible");
    }
    jb_puts(b, ",\"interval_lo\":"); jb_num(b, o->lo);
    jb_puts(b, ",\"interval_hi\":"); jb_num(b, o->hi);
    jb_puts(b, ",\"beta_cap\":"); jb_num(b, o->cap);
    jb_printf(b, ",\"bind_t_index\":%d,\"bind_core\":%d}", o->bind_t, o->bind_c);
}

static void err_json(JBuf *b, const char *code, const char *msg) {
    jb_puts(b, "{\"ok\":false,\"code\":"); jb_json_escape(b, code);
    jb_puts(b, ",\"error\":"); jb_json_escape(b, msg); jb_putc(b, '}');
}

/* ---------------- handlers ---------------- */

static void handle_health(App *app, int fd) {
    JBuf b; jb_init(&b);
    jb_puts(&b, "{\"ok\":true,\"service\":\"wafer-signoff\",\"version\":\"1.0\",");
    jb_puts(&b, "\"grids\":[32,64],\"authoritative_grid\":64,");
    jb_printf(&b, "\"records\":%zu,\"active_baseline\":", app->nrec);
    if (app->has_active) jb_json_escape(&b, app->active_id); else jb_puts(&b, "null");
    jb_putc(&b, '}');
    send_json_str(fd, 200, &b); jb_free(&b);
}

static void handle_state(App *app, int fd) {
    pthread_mutex_lock(&app->lock);
    JBuf b; jb_init(&b);
    jb_puts(&b, "{\"ok\":true,\"active\":");
    if (app->has_active) {
        jb_puts(&b, "{\"id\":"); jb_json_escape(&b, app->active_id);
        jb_printf(&b, ",\"delta\":%.10g,\"M\":%.10g,\"signed_value_64\":", app->active_delta, app->active_M);
        jb_num(&b, app->active_b64.maxdev);
        jb_puts(&b, ",\"signed_value_32\":"); jb_num(&b, app->active_b32.maxdev);
        jb_puts(&b, ",\"q64\":[");
        for (int z = 0; z < 4; z++) { if (z) jb_putc(&b, ','); jb_num(&b, app->active_b64.q[z]); }
        jb_puts(&b, "],\"q32\":[");
        for (int z = 0; z < 4; z++) { if (z) jb_putc(&b, ','); jb_num(&b, app->active_b32.q[z]); }
        jb_puts(&b, "]}");
    } else jb_puts(&b, "null");
    jb_printf(&b, ",\"record_count\":%zu,\"seq\":%ld}", app->nrec, app->seq);
    pthread_mutex_unlock(&app->lock);
    send_json_str(fd, 200, &b); jb_free(&b);
}

static void handle_records(App *app, int fd) {
    pthread_mutex_lock(&app->lock);
    JBuf b; jb_init(&b);
    jb_printf(&b, "{\"ok\":true,\"count\":%zu,\"records\":[", app->nrec);
    for (size_t i = 0; i < app->nrec; i++) {
        if (i) jb_putc(&b, ',');
        jb_puts(&b, app->recs[i].json);
    }
    jb_puts(&b, "]}");
    pthread_mutex_unlock(&app->lock);
    send_json_str(fd, 200, &b); jb_free(&b);
}

static int valid_delta_M(const JVal *root, double *delta, double *M, JBuf *err) {
    JVal *dv = j_obj_get(root, "delta");
    JVal *Mv = j_obj_get(root, "M");
    if (!dv || dv->type != J_NUM || !isfinite(dv->numv) || dv->numv <= 0) {
        err_json(err, "INVALID_DELTA", "delta must be a finite number > 0"); return 0;
    }
    if (!Mv || Mv->type != J_NUM || !isfinite(Mv->numv) || Mv->numv <= 0 || Mv->numv > 200.0) {
        err_json(err, "INVALID_M", "M must satisfy 0 < M <= 200"); return 0;
    }
    *delta = dv->numv; *M = Mv->numv;
    return 1;
}

static void handle_baseline(App *app, const char *body, size_t blen, int fd) {
    JVal *root = json_parse(body, blen);
    JBuf err; jb_init(&err);
    if (!root) { err_json(&err, "BAD_JSON", "request body is not valid JSON"); send_json_str(fd, 400, &err); jb_free(&err); return; }
    double delta, M;
    if (!valid_delta_M(root, &delta, &M, &err)) { json_free(root); send_json_str(fd, 400, &err); jb_free(&err); return; }

    Baseline b32, b64; int acc32 = 0, acc64 = 0;
    solve_baseline(app->ag->g32, delta, M, &b32, &acc32);
    solve_baseline(app->ag->g64, delta, M, &b64, &acc64);

    long ts = now_unix();
    char id[48];
    pthread_mutex_lock(&app->lock);
    long seq = ++app->seq;
    snprintf(id, sizeof(id), "BL-%06ld-%ld", seq, ts);

    JBuf b; jb_init(&b);
    jb_puts(&b, "{\"ok\":true,\"kind\":\"baseline\",\"id\":"); jb_json_escape(&b, id);
    jb_printf(&b, ",\"ts\":%ld,\"delta\":%.10g,\"M\":%.10g,", ts, delta, M);
    jb_printf(&b, "\"accepted\":%s,\"accepted_grid64\":%s,\"accepted_grid32\":%s,",
              acc64 ? "true" : "false", acc64 ? "true" : "false", acc32 ? "true" : "false");
    jb_puts(&b, "\"authoritative_grid\":64,\"fine\":"); emit_grid_summary(&b, 64, &b64);
    jb_puts(&b, ",\"coarse\":"); emit_grid_summary(&b, 32, &b32);
    jb_puts(&b, ",\"gate_rule\":\"max_core_dev<=delta on grid 64\"");
    int activated = 0;
    if (acc64) {
        app->has_active = 1;
        snprintf(app->active_id, sizeof(app->active_id), "%s", id);
        app->active_delta = delta; app->active_M = M;
        app->active_b64 = b64; app->active_b32 = b32;
        activated = 1;
        app_persist_state_locked(app);
    }
    jb_printf(&b, ",\"active_changed\":%s,\"active_id\":", activated ? "true" : "false");
    if (app->has_active) jb_json_escape(&b, app->active_id); else jb_puts(&b, "null");
    jb_putc(&b, '}');

    app_append_record_locked(app, "baseline", id, ts, b.buf);
    pthread_mutex_unlock(&app->lock);

    send_json_str(fd, 200, &b);
    jb_free(&b); jb_free(&err); json_free(root);
}

/* Resolve the baseline to run orders against. Caller need not hold lock.
 * Returns 0 and fills copies; -1 with error JSON filled on failure. */
static int resolve_baseline(App *app, const JVal *root, Baseline *b64, Baseline *b32,
                           double *M, char *bid, size_t bidn, JBuf *err, int *inline_flag) {
    const JVal *inl = j_obj_get(root, "baseline");
    if (inl && inl->type == J_OBJ) {
        double delta, Mv;
        if (!valid_delta_M(inl, &delta, &Mv, err)) return -1;
        solve_baseline(app->ag->g64, delta, Mv, b64, NULL);
        solve_baseline(app->ag->g32, delta, Mv, b32, NULL);
        *M = Mv; *inline_flag = 1;
        snprintf(bid, bidn, "inline(%.4g,%.4g)", delta, Mv);
        return 0;
    }
    const JVal *idv = j_obj_get(root, "baseline_id");
    pthread_mutex_lock(&app->lock);
    const char *want = j_as_str(idv, NULL);
    if (want && want[0]) {
        int found = 0;
        for (size_t i = app->nrec; i-- > 0;) {
            /* records store full response; match by prefix parse is costly; match id inside string */
            char needle[80]; snprintf(needle, sizeof(needle), "\"id\":\"%s\"", want);
            if (strstr(app->recs[i].json, needle)) {
                /* reconstruct from the stored baseline response via state-like extraction is
                   non-trivial; instead require it to be the active one or parse below */
                JVal *rv = json_parse(app->recs[i].json, strlen(app->recs[i].json));
                if (rv) {
                    JVal *fine = j_obj_get(rv, "fine");
                    JVal *coarse = j_obj_get(rv, "coarse");
                    JVal *Mv = j_obj_get(rv, "M");
                    if (fine) {
                        for (int z = 0; z < 4; z++) b64->q[z] = j_as_num(j_obj_get(fine, "q") ? j_arr_get(j_obj_get(fine, "q"), (size_t)z) : NULL, 0);
                        JVal *d64 = j_obj_get(fine, "core_dev");
                        for (int c = 0; c < 16; c++) b64->dev[c] = j_as_num(j_arr_get(d64, (size_t)c), 0);
                        b64->maxdev = j_as_num(j_obj_get(fine, "max_core_dev"), 0);
                    }
                    if (coarse) {
                        for (int z = 0; z < 4; z++) b32->q[z] = j_as_num(j_arr_get(j_obj_get(coarse, "q"), (size_t)z), 0);
                        JVal *d32 = j_obj_get(coarse, "core_dev");
                        for (int c = 0; c < 16; c++) b32->dev[c] = j_as_num(j_arr_get(d32, (size_t)c), 0);
                        b32->maxdev = j_as_num(j_obj_get(coarse, "max_core_dev"), 0);
                    }
                    *M = j_as_num(Mv, app->active_M);
                    found = 1;
                }
                json_free(rv);
                if (found) { snprintf(bid, bidn, "%s", want); }
                break;
            }
        }
        pthread_mutex_unlock(&app->lock);
        if (found) { *inline_flag = 0; return 0; }
        err_json(err, "BASELINE_NOT_FOUND", "no signed baseline with the given baseline_id");
        return -1;
    }
    if (!app->has_active) {
        pthread_mutex_unlock(&app->lock);
        err_json(err, "NO_BASELINE", "no active signed baseline; submit /api/baseline first");
        return -1;
    }
    *b64 = app->active_b64; *b32 = app->active_b32; *M = app->active_M;
    snprintf(bid, bidn, "%s", app->active_id);
    pthread_mutex_unlock(&app->lock);
    *inline_flag = 0;
    return 0;
}

static void handle_orders(App *app, const char *body, size_t blen, int fd) {
    JVal *root = json_parse(body, blen);
    JBuf err; jb_init(&err);
    if (!root) { err_json(&err, "BAD_JSON", "request body is not valid JSON"); send_json_str(fd, 400, &err); jb_free(&err); return; }
    JVal *arr = j_obj_get(root, "orders");
    if (!arr || arr->type != J_ARR || arr->nitems == 0 || arr->nitems > WAFER_MAX_ORDERS) {
        err_json(&err, "BAD_ORDERS", "orders must be an array of 1..8 tickets");
        json_free(root); send_json_str(fd, 400, &err); jb_free(&err); return;
    }
    for (size_t i = 0; i < arr->nitems; i++) {
        JVal *o = j_arr_get(arr, i);
        JVal *kv = j_obj_get(o, "k"), *tv = j_obj_get(o, "tau"), *ev = j_obj_get(o, "e");
        double kd = j_as_num(kv, -1), tau = j_as_num(tv, 0), e = j_as_num(ev, 0);
        int k = (int)kd;
        if (!kv || kv->type != J_NUM || kd != (double)k || k < 0 || k > 3 ||
            !tv || tv->type != J_NUM || !isfinite(tau) || tau <= 0 || tau > 2.0 + 1e-12 ||
            !ev || ev->type != J_NUM || !isfinite(e) || e <= 0) {
            err_json(&err, "BAD_ORDER", "each ticket needs integer k in 0..3, 0<tau<=2, e>0");
            json_free(root); send_json_str(fd, 400, &err); jb_free(&err); return;
        }
    }

    Baseline b64, b32; double M; char bid[64]; int inl;
    if (resolve_baseline(app, root, &b64, &b32, &M, bid, sizeof(bid), &err, &inl) != 0) {
        json_free(root); send_json_str(fd, 409, &err); jb_free(&err); return;
    }

    long ts = now_unix();
    char id[48];
    pthread_mutex_lock(&app->lock);
    long seq = ++app->seq;
    snprintf(id, sizeof(id), "OD-%06ld-%ld", seq, ts);

    JBuf b; jb_init(&b);
    jb_puts(&b, "{\"ok\":true,\"kind\":\"orders\",\"id\":"); jb_json_escape(&b, id);
    jb_printf(&b, ",\"ts\":%ld,\"baseline_id\":", ts); jb_json_escape(&b, bid);
    jb_printf(&b, ",\"M\":%.10g,\"orders\":[", M);
    int all_scrap = 1;
    for (size_t i = 0; i < arr->nitems; i++) {
        JVal *ov = j_arr_get(arr, i);
        int k = (int)j_as_num(j_obj_get(ov, "k"), 0);
        double tau = j_as_num(j_obj_get(ov, "tau"), 0.8);
        double e = j_as_num(j_obj_get(ov, "e"), 0.3);
        OrderResult r64, r32;
        solve_order(app->ag->g64, &b64, M, k, tau, e, &r64);
        solve_order(app->ag->g32, &b32, M, k, tau, e, &r32);
        if (r64.status == ORDER_SIGNED) all_scrap = 0;
        if (i) jb_putc(&b, ',');
        jb_printf(&b, "{\"index\":%zu,\"k\":%d,\"zone\":", i, k);
        jb_json_escape(&b, zone_name(k));
        jb_printf(&b, ",\"tau\":%.10g,\"e\":%.10g,\"fine\":", tau, e);
        emit_order_grid(&b, 64, &r64);
        jb_puts(&b, ",\"coarse\":"); emit_order_grid(&b, 32, &r32);
        jb_putc(&b, '}');
    }
    jb_printf(&b, "],\"all_scrapped\":%s}", all_scrap ? "true" : "false");
    app_append_record_locked(app, "orders", id, ts, b.buf);
    pthread_mutex_unlock(&app->lock);

    send_json_str(fd, 200, &b);
    jb_free(&b); jb_free(&err); json_free(root);
}

static char *build_acceptance_json(App *app) {
    AcceptReport r;
    run_acceptance(app->ag, &r);
    JBuf b; jb_init(&b);
    jb_puts(&b, "{\"ok\":true,\"kind\":\"acceptance\",\"elapsed_ms\":"); jb_printf(&b, "%.2f", r.elapsed_ms);
    jb_printf(&b, ",\"heat_balance_gap_max\":%.3e", r.heat_gap_max);
    jb_puts(&b, ",\"grids\":[32,64],\"authoritative_grid\":64,\"checks\":[");
    typedef struct { const char *name; double exp, act, tol; int verdict; } Check;
    Check ck[8];
    int nc = 0;
    ck[nc++] = (Check){ "sign(0.2,14)@64", 0.075, r.sign14_64, 0.005, fabs(r.sign14_64-0.075)<=0.005 };
    ck[nc++] = (Check){ "sign(0.2,9.5)@64", 0.115, r.sign95_64, 0.03, fabs(r.sign95_64-0.115)<=0.03 };
    ck[nc++] = (Check){ "beta(k=3,e=.35)@64", 1.90, r.b3_14_64, 0.03, fabs(r.b3_14_64-1.90)<=0.03 };
    ck[nc++] = (Check){ "beta(k=1,e=.42)@64", 2.59, r.b1_14_64, 0.03, fabs(r.b1_14_64-2.59)<=0.03 };
    ck[nc++] = (Check){ "reject(0.1,9.5)@64", 0.0, (double)!r.acc01_95_64, 0.5, !r.acc01_95_64 };
    ck[nc++] = (Check){ "scrap order k=3 @9.5", 1.0, (double)r.scrap3_95_64, 0.5, r.scrap3_95_64 };
    ck[nc++] = (Check){ "scrap order k=1 @9.5", 1.0, (double)r.scrap1_95_64, 0.5, r.scrap1_95_64 };
    ck[nc++] = (Check){ "heat_balance_gap<=1e-7", 0.0, r.heat_gap_max, 1e-7, r.heat_gap_max <= 1e-7 };
    int allpass = 1, tight = 1;
    for (int i = 0; i < nc; i++) {
        if (i) jb_putc(&b, ',');
        jb_puts(&b, "{\"metric\":"); jb_json_escape(&b, ck[i].name);
        jb_printf(&b, ",\"expected\":"); jb_num(&b, ck[i].exp);
        jb_puts(&b, ",\"actual\":"); jb_num(&b, ck[i].act);
        jb_puts(&b, ",\"tol\":"); jb_num(&b, ck[i].tol);
        jb_printf(&b, ",\"pass\":%s}", ck[i].verdict ? "true" : "false");
        if (!ck[i].verdict) allpass = 0;
    }
    /* tight 5e-3 numeric sweep on the four headline scalars */
    double tight_vals[4] = { r.sign14_64, r.sign95_64, r.b3_14_64, r.b1_14_64 };
    double tight_exp[4] = { 0.075, 0.115, 1.90, 2.59 };
    for (int i = 0; i < 4; i++) if (fabs(tight_vals[i] - tight_exp[i]) > 0.005) tight = 0;
    jb_printf(&b, "],\"grid32\":{\"sign14\":"); jb_num(&b, r.sign14_32);
    jb_puts(&b, ",\"sign95\":"); jb_num(&b, r.sign95_32);
    jb_puts(&b, ",\"beta_k3\":"); jb_num(&b, r.b3_14_32);
    jb_puts(&b, ",\"beta_k1\":"); jb_num(&b, r.b1_14_32);
    jb_puts(&b, "},\"grid64\":{\"sign14\":"); jb_num(&b, r.sign14_64);
    jb_puts(&b, ",\"sign95\":"); jb_num(&b, r.sign95_64);
    jb_puts(&b, ",\"beta_k3\":"); jb_num(&b, r.b3_14_64);
    jb_puts(&b, ",\"beta_k1\":"); jb_num(&b, r.b1_14_64);
    jb_puts(&b, "},");
    jb_printf(&b, "\"all_pass\":%s,\"tight_5e-3_pass\":%s}", allpass ? "true" : "false", tight ? "true" : "false");
    char *out = strdup(b.buf);
    jb_free(&b);
    return out;
}

static void handle_acceptance(App *app, int fd) {
    char *json = build_acceptance_json(app);
    send_json_raw(fd, 200, json);
    free(json);
}

/* ---------------- static files ---------------- */

static const char *content_type(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (!strcmp(dot, ".html") || !strcmp(dot, ".htm")) return "text/html";
    if (!strcmp(dot, ".js")) return "application/javascript";
    if (!strcmp(dot, ".css")) return "text/css";
    if (!strcmp(dot, ".json")) return "application/json";
    if (!strcmp(dot, ".svg")) return "image/svg+xml";
    if (!strcmp(dot, ".ico")) return "image/x-icon";
    if (!strcmp(dot, ".png")) return "image/png";
    return "application/octet-stream";
}

static void serve_static(App *app, const char *urlpath, int fd) {
    char rel[1024];
    const char *p = urlpath;
    if (strcmp(p, "/") == 0) p = "/index.html";
    if (strstr(p, "..") || strchr(p, '\\')) { send_json_raw(fd, 400, "{\"ok\":false,\"error\":\"bad path\"}"); return; }
    snprintf(rel, sizeof(rel), "%s%s", app->web_dir, p);
    struct stat st;
    if (stat(rel, &st) != 0 || !S_ISREG(st.st_mode)) { send_json_raw(fd, 404, "{\"ok\":false,\"error\":\"not found\"}"); return; }
    int fh = open(rel, O_RDONLY);
    if (fh < 0) { send_json_raw(fd, 404, "{\"ok\":false,\"error\":\"not found\"}"); return; }
    char *buf = (char *)malloc((size_t)st.st_size + 1);
    size_t off = 0;
    while (off < (size_t)st.st_size) { ssize_t k = read(fh, buf + off, (size_t)st.st_size - off); if (k <= 0) break; off += (size_t)k; }
    close(fh);
    buf[off] = 0;

    /* Inject the live-computed acceptance report into index.html so the
       golden numbers are present in the served document even for clients
       that do not execute JavaScript (curl / simple scrapers). */
    const char *base = strrchr(rel, '/'); base = base ? base + 1 : rel;
    const char *marker = "<!-- acceptance-bootstrap -->";
    char *m = (!strcmp(base, "index.html") && app->accept_json) ? strstr(buf, marker) : NULL;
    if (m) {
        JBuf out; jb_init(&out);
        jb_printf(&out, "%.*s", (int)(m - buf), buf);
        jb_puts(&out, "<script id=\"acceptance-bootstrap\" type=\"application/json\">");
        jb_puts(&out, app->accept_json);
        jb_puts(&out, "</script>");
        jb_puts(&out, m + strlen(marker));
        send_response(fd, 200, content_type(rel), out.buf, out.len);
        jb_free(&out);
    } else {
        send_response(fd, 200, content_type(rel), buf, off);
    }
    free(buf);
}

/* ---------------- connection / request ---------------- */

typedef struct { char *buf; size_t len, cap; } RBuf;

static void rbuf_init(RBuf *r) { r->cap = 4096; r->len = 0; r->buf = (char *)malloc(r->cap); }
static void rbuf_free(RBuf *r) { free(r->buf); }
static int rbuf_append(RBuf *r, const char *d, size_t n) {
    if (r->len + n + 1 > r->cap) {
        size_t cap = r->cap; while (cap < r->len + n + 1) cap *= 2;
        char *nb = (char *)realloc(r->buf, cap); if (!nb) return -1;
        r->buf = nb; r->cap = cap;
    }
    memcpy(r->buf + r->len, d, n); r->len += n; r->buf[r->len] = 0; return 0;
}

static void *conn_thread(void *arg) {
    Conn *c = (Conn *)arg;
    int fd = c->fd; App *app = c->app;
    struct timeval tv = { 15, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    RBuf rb; rbuf_init(&rb);
    char tmp[4096];
    size_t header_end = (size_t)-1;
    long content_len = -1;
    for (;;) {
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        if (rbuf_append(&rb, tmp, (size_t)n) != 0) break;
        if (header_end == (size_t)-1) {
            char *sep = strstr(rb.buf, "\r\n\r\n");
            if (sep) {
                header_end = (size_t)(sep - rb.buf) + 4;
                rb.buf[header_end - 4] = 0; /* temporarily NUL the header terminator for parsing */
                char *cl = strstr(rb.buf, "Content-Length:");
                if (!cl) cl = strstr(rb.buf, "content-length:");
                if (cl) content_len = atol(cl + 15);
                rb.buf[header_end - 4] = '\r'; /* restore */
            }
        }
        if (header_end != (size_t)-1 && content_len < 0) break; /* header-only request */
        if (header_end != (size_t)-1 && content_len >= 0 &&
            rb.len >= header_end + (size_t)content_len) break;
        if (rb.len > 2 * 1024 * 1024) break;
    }

    if (header_end != (size_t)-1) {
        /* parse request line from the header region */
        char line[1024]; size_t ll = header_end - 4;
        if (ll >= sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, rb.buf, ll); line[ll] = 0;
        char method[16] = {0}, path[1024] = {0};
        sscanf(line, "%15s %1023s", method, path);
        char *q = strchr(path, '?'); if (q) *q = 0;
        char *body = rb.buf + header_end;
        size_t blen = (content_len > 0 && header_end + (size_t)content_len <= rb.len)
                      ? (size_t)content_len : (rb.len - header_end);

        if (!strcmp(method, "OPTIONS")) {
            send_response(fd, 204, "text/plain", "", 0);
        } else if (!strcmp(method, "GET") && (!strcmp(path, "/api/health") || !strcmp(path, "/health"))) {
            handle_health(app, fd);
        } else if (!strcmp(method, "GET") && (!strcmp(path, "/api/state") || !strcmp(path, "/api/active"))) {
            handle_state(app, fd);
        } else if (!strcmp(method, "GET") && (!strcmp(path, "/api/records") || !strcmp(path, "/api/history"))) {
            handle_records(app, fd);
        } else if ((!strcmp(method, "GET") || !strcmp(method, "POST")) &&
                   (!strcmp(path, "/api/acceptance") || !strcmp(path, "/api/selftest") ||
                    !strcmp(path, "/api/verify") || !strcmp(path, "/api/golden"))) {
            handle_acceptance(app, fd);
        } else if (!strcmp(method, "POST") && (!strcmp(path, "/api/baseline") || !strcmp(path, "/api/signoff") || !strcmp(path, "/api/sign"))) {
            handle_baseline(app, body, blen, fd);
        } else if (!strcmp(method, "POST") && (!strcmp(path, "/api/orders") || !strcmp(path, "/api/order") || !strcmp(path, "/api/tickets"))) {
            handle_orders(app, body, blen, fd);
        } else if (!strcmp(method, "GET") && (path[0] == '/' && (strstr(path, ".") || !strcmp(path, "/")))) {
            serve_static(app, path, fd);
        } else if (!strcmp(method, "GET") && (!strcmp(path, "/api") || !strcmp(path, "/api/"))) {
            send_json_raw(fd, 200,
                "{\"ok\":true,\"endpoints\":[\"GET /api/health\",\"GET /api/state\","
                "\"GET /api/records\",\"POST /api/baseline {delta,M}\","
                "\"POST /api/orders {baseline_id?,baseline?,orders:[{k,tau,e}]},"
                "\"GET/POST /api/acceptance\"]}");
        } else {
            send_json_raw(fd, 404, "{\"ok\":false,\"error\":\"unknown route\"}");
        }
    }
    rbuf_free(&rb);
    close(fd);
    free(c);
    return NULL;
}

/* ---------------- health client mode ---------------- */

static int health_probe(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 1;
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    struct timeval tv = { 3, 0 }; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { close(fd); return 1; }
    const char *req = "GET /api/health HTTP/1.0\r\nHost: localhost\r\n\r\n";
    send_all(fd, req, strlen(req));
    char buf[4096]; size_t total = 0;
    for (;;) {
        ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
        if (total >= sizeof(buf) - 1) break;
    }
    buf[total] = 0;
    int ok = strstr(buf, "\"ok\":true") != NULL;
    close(fd);
    return ok ? 0 : 1;
}

/* ---------------- main ---------------- */

static void usage(void) {
    fprintf(stderr, "usage: wafer-server [--port P] [--web DIR] [--data DIR] [--health]\n");
}

int main(int argc, char **argv) {
    int port = 8080;
    const char *penv = getenv("PORT");
    if (penv && *penv) port = atoi(penv);
    const char *web = getenv("WAFER_WEB_DIR");
    const char *data = getenv("WAFER_DATA_DIR");
    if (!web) web = "./web";
    if (!data) data = "./.wafer-data";
    int probe = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--web") && i + 1 < argc) web = argv[++i];
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) data = argv[++i];
        else if (!strcmp(argv[i], "--health")) probe = 1;
        else { usage(); return 2; }
    }

    if (probe) return health_probe(port);

    App app; memset(&app, 0, sizeof(app));
    pthread_mutex_init(&app.lock, NULL);
    snprintf(app.web_dir, sizeof(app.web_dir), "%s", web);
    snprintf(app.data_dir, sizeof(app.data_dir), "%s", data);
    app_load(&app);

    double t0 = now_ms();
    app.ag = app_grids_new();
    if (!app.ag) { fprintf(stderr, "failed to build solver grids\n"); return 1; }
    app.accept_json = build_acceptance_json(&app);
    fprintf(stderr, "wafer-signoff solver ready (grids 32/64) in %.0f ms; web=%s data=%s port=%d\n",
            now_ms() - t0, app.web_dir, app.data_dir, port);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) die("socket");
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr; memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET; addr.sin_addr.s_addr = htonl(INADDR_ANY); addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) die("bind");
    if (listen(srv, 64) != 0) die("listen");
    fprintf(stderr, "listening on 0.0.0.0:%d\n", port);

    for (;;) {
        struct sockaddr_in ca; socklen_t cl = sizeof(ca);
        int fd = accept(srv, (struct sockaddr *)&ca, &cl);
        if (fd < 0) { if (errno == EINTR) continue; perror("accept"); continue; }
        Conn *c = (Conn *)malloc(sizeof(Conn));
        c->fd = fd; c->app = &app;
        pthread_t th;
        if (pthread_create(&th, NULL, conn_thread, c) != 0) { close(fd); free(c); continue; }
        pthread_detach(th);
    }
    /* unreachable */
    app_grids_free(app.ag);
    pthread_mutex_destroy(&app.lock);
    return 0;
}
