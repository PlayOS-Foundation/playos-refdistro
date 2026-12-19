/*
 * metrics.c — Sprint 63 host-testable parsing of PERF JSON lines and the
 * legacy shell/compositor fps log lines.
 *
 * SPDX-License-Identifier: MIT
 */
#include "devd.h"
#include "third_party/cjson/cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int
num_field(cJSON *o, const char *key, double *out)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!cJSON_IsNumber(v))
        return -1;
    double d = v->valuedouble;
    if (d != d) /* NaN */
        return -1;
    *out = d;
    return 0;
}

static void
metrics_init(devd_metrics_t *m)
{
    memset(m, 0, sizeof(*m));
}

int
devd_scene_valid(const char *scene)
{
    if (!scene || !scene[0])
        return 0;
    for (size_t i = 0; scene[i]; i++) {
        char c = scene[i];
        int ok;

        if (i >= 32)
            return 0;
        ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
             (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok)
            return 0;
    }
    return 1;
}

int
devd_parse_perf_line(const char *line, devd_metrics_t *out)
{
    if (!line || !out)
        return -1;
    metrics_init(out);
    if (strncmp(line, "PERF ", 5) != 0)
        return -1;
    cJSON *root = cJSON_Parse(line + 5);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return -1;
    }

    double v = 0;
    const char *kind = NULL;
    const char *origin = NULL;
    const char *role = NULL;
    cJSON *kind_v = cJSON_GetObjectItemCaseSensitive(root, "kind");
    if (cJSON_IsString(kind_v) && kind_v->valuestring)
        kind = kind_v->valuestring;
    cJSON *origin_v = cJSON_GetObjectItemCaseSensitive(root, "origin");
    if (cJSON_IsString(origin_v) && origin_v->valuestring)
        origin = origin_v->valuestring;
    cJSON *role_v = cJSON_GetObjectItemCaseSensitive(root, "role");
    if (cJSON_IsString(role_v) && role_v->valuestring)
        role = role_v->valuestring;
    cJSON *app_v = cJSON_GetObjectItemCaseSensitive(root, "app");
    const char *app = (cJSON_IsString(app_v) && app_v->valuestring)
                          ? app_v->valuestring : "";
    cJSON *scene_v = cJSON_GetObjectItemCaseSensitive(root, "scene");
    const char *scene = (cJSON_IsString(scene_v) && scene_v->valuestring)
                            ? scene_v->valuestring : "";

    if (num_field(root, "v", &v) != 0 || v != 1.0 || !kind ||
        strcmp(kind, "perf") != 0 || !origin || !*origin || !role || !*role) {
        cJSON_Delete(root);
        return -1;
    }

    double ts = 0, wms = 0, frames = 0, fps = 0;
    if (num_field(root, "ts_ms", &ts) != 0 ||
        num_field(root, "window_ms", &wms) != 0 ||
        num_field(root, "frames", &frames) != 0 ||
        num_field(root, "fps_avg", &fps) != 0) {
        cJSON_Delete(root);
        return -1;
    }
    cJSON *fm = cJSON_GetObjectItemCaseSensitive(root, "frame_ms");
    cJSON *lows = cJSON_GetObjectItemCaseSensitive(root, "lows");
    if (!cJSON_IsObject(fm) || !cJSON_IsObject(lows)) {
        cJSON_Delete(root);
        return -1;
    }
    double favg = 0, p50 = 0, p95 = 0, p99 = 0, fmax = 0;
    double low1 = 0, low0 = 0;
    if (num_field(fm, "avg", &favg) != 0 || num_field(fm, "p50", &p50) != 0 ||
        num_field(fm, "p95", &p95) != 0 || num_field(fm, "p99", &p99) != 0 ||
        num_field(fm, "max", &fmax) != 0 ||
        num_field(lows, "fps_1pct", &low1) != 0 ||
        num_field(lows, "fps_0_1pct", &low0) != 0) {
        cJSON_Delete(root);
        return -1;
    }

    out->valid = 1;
    out->source_metrics = 1;
    snprintf(out->origin, sizeof(out->origin), "%.15s", origin);
    snprintf(out->role, sizeof(out->role), "%.15s", role);
    snprintf(out->app, sizeof(out->app), "%.127s", app);
    if (devd_scene_valid(scene))
        snprintf(out->scene, sizeof(out->scene), "%s", scene);
    out->ts_ms = (long long)ts;
    out->window_ms = (long long)wms;
    out->frames = (int)frames;
    out->fps_avg = fps;
    out->fps_1pct_low = low1;
    out->fps_0_1pct_low = low0;
    out->frame_ms_avg = favg;
    out->frame_ms_p50 = p50;
    out->frame_ms_p95 = p95;
    out->frame_ms_p99 = p99;
    out->frame_ms_max = fmax;
    out->have = DEVD_M_FPS_AVG | DEVD_M_FPS_1PCT | DEVD_M_FPS_0_1PCT |
                 DEVD_M_FRAME_AVG | DEVD_M_FRAME_P50 | DEVD_M_FRAME_P95 |
                 DEVD_M_FRAME_P99 | DEVD_M_FRAME_MAX | DEVD_M_FRAMES |
                 DEVD_M_WINDOW_MS;
    cJSON_Delete(root);
    return 0;
}

int
devd_parse_legacy_shell_line(const char *line, devd_metrics_t *out)
{
    if (!line || !out)
        return -1;
    metrics_init(out);
    char *fp = strstr(line, "fps (");
    if (!fp)
        return -1;
    /* Parse the fps number immediately before "fps (". */
    const char *q = fp;
    while (q > line && q[-1] == ' ')
        q--;
    const char *start = q;
    while (start > line && ((start[-1] >= '0' && start[-1] <= '9') ||
                            start[-1] == '.'))
        start--;
    if (start == q)
        return -1;
    char num[64];
    size_t nlen = (size_t)(q - start);
    if (nlen >= sizeof(num))
        return -1;
    memcpy(num, start, nlen);
    num[nlen] = '\0';
    double fps = strtod(num, NULL);
    if (!(fps > 0.0))
        return -1;

    long frames = 0;
    double lastms = 0, p50 = 0, p95 = 0, fmax = 0;
    int got = sscanf(fp + 5, "%ld frames, %lfms/frame p50=%lf p95=%lf max=%lf",
                     &frames, &lastms, &p50, &p95, &fmax);
    if (got < 5 || frames < 0)
        return -1;

    out->valid = 1;
    out->source_metrics = 0;
    snprintf(out->origin, sizeof(out->origin), "shell");
    snprintf(out->role, sizeof(out->role), "shell");
    out->fps_avg = fps;
    out->frames = (int)frames;
    out->frame_ms_p50 = p50;
    out->frame_ms_p95 = p95;
    out->frame_ms_max = fmax;
    out->have = DEVD_M_FPS_AVG | DEVD_M_FRAMES | DEVD_M_FRAME_P50 |
                DEVD_M_FRAME_P95 | DEVD_M_FRAME_MAX;
    return 0;
}

int
devd_parse_legacy_compositor_line(const char *line, const char *role,
                                  devd_metrics_t *out)
{
    if (!line || !out || !role)
        return -1;
    if (strcmp(role, "shell") != 0 && strcmp(role, "game") != 0)
        return -1;
    metrics_init(out);
    const char *fpspos = strstr(line, "fps ");
    if (!fpspos)
        return -1;
    char needle[32];
    snprintf(needle, sizeof(needle), "%s=", role);
    const char *p = strstr(fpspos, needle);
    if (!p)
        return -1;
    p += strlen(needle);
    char *end = NULL;
    double fps = strtod(p, &end);
    if (end == p || !(fps >= 0.0))
        return -1;
    out->valid = 1;
    out->source_metrics = 0;
    snprintf(out->origin, sizeof(out->origin), "compositor");
    snprintf(out->role, sizeof(out->role), "%s", role);
    out->fps_avg = fps;
    out->have = DEVD_M_FPS_AVG;
    return 0;
}

/* Read up to the last max_tail bytes of a file into a NUL-terminated buffer. */
static char *
read_tail(const char *path, size_t max_tail, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size < 0) {
        fclose(f);
        return NULL;
    }
    long start = size > (long)max_tail ? size - (long)max_tail : 0;
    if (fseek(f, start, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    size_t cap = (size_t)(size - start);
    char *buf = malloc(cap + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    buf[n] = '\0';
    if (out_len)
        *out_len = n;
    return buf;
}

int
devd_metrics_latest(const char *path, const char *origin, const char *role,
                    int allow_legacy, devd_metrics_t *out)
{
    if (!path || !out)
        return -1;
    size_t len = 0;
    char *buf = read_tail(path, 262144, &len);
    if (!buf)
        return -1;

    devd_metrics_t best;
    devd_metrics_t legacy;
    metrics_init(&best);
    metrics_init(&legacy);
    int have_best = 0, have_legacy = 0;

    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        if (llen <= 4096) {
            char saved = nl ? *nl : '\0';
            if (nl)
                *nl = '\0';
            /* strip trailing CR */
            size_t l = strlen(p);
            if (l > 0 && p[l - 1] == '\r')
                p[l - 1] = '\0';

            devd_metrics_t rec;
            if (devd_parse_perf_line(p, &rec) == 0) {
                int ok = (!origin || strcmp(rec.origin, origin) == 0) &&
                         (!role || strcmp(rec.role, role) == 0);
                if (ok) {
                    best = rec;
                    have_best = 1;
                }
            } else if (allow_legacy) {
                int matched = 0;
                if (origin && strcmp(origin, "shell") == 0 &&
                    (!role || strcmp(role, "shell") == 0)) {
                    if (devd_parse_legacy_shell_line(p, &rec) == 0)
                        matched = 1;
                } else if (origin && strcmp(origin, "compositor") == 0 && role) {
                    if (devd_parse_legacy_compositor_line(p, role, &rec) == 0)
                        matched = 1;
                }
                if (matched) {
                    legacy = rec;
                    have_legacy = 1;
                }
            }
            if (nl)
                *nl = saved;
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    free(buf);

    if (have_best) {
        *out = best;
        return 0;
    }
    if (have_legacy) {
        *out = legacy;
        return 0;
    }
    return -1;
}
