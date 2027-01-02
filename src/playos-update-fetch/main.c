/* SPDX-License-Identifier: MIT */
/*
 * playos-update-fetch — the only HTTP client in PlayOS (Sprint 23.3)
 *
 * init owns policy, verification, staging and apply. This helper does the two
 * things that must not happen inside PID 1: a TLS handshake and a long download.
 * It reports over the trusted control socket, exactly like playos-install-worker,
 * so init needs no pipe bookkeeping and the messages carry the same framing and
 * peer checks as every other trusted request.
 *
 *   check     --url URL --manifest-out P --sig-out P
 *   download  --url URL --part P --size N
 *
 * Common options: --request-id N, --socket PATH, --allow-http
 *
 * The helper never renames a file and never trusts what it downloaded: init
 * verifies the manifest signature, the bundle size and SHA-256, and only then
 * moves the .part into place.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>

#include "ipc.h"

#define DEFAULT_SOCKET     "/run/playos/control.sock"
#define CA_BUNDLE          "/etc/ssl/certs/ca-certificates.crt"
#define MANIFEST_MAX       (256 * 1024)
#define CONNECT_TIMEOUT_S  15L
#define TOTAL_TIMEOUT_S    1800L   /* a 140 MB bundle over slow Wi-Fi */
#define LOW_SPEED_BYTES    1024L
#define LOW_SPEED_TIME_S   60L

static const char *g_socket = DEFAULT_SOCKET;
static long        g_request_id;
static int         g_allow_http;

/* ── Reporting over the control socket ──────────────────────────────── */

static void
report(const char *type, const char *fields)
{
    struct playos_ipc_message msg;
    int fd;
    int rc;

    fd = playos_ipc_client_connect(g_socket);
    if (fd < 0) {
        fprintf(stderr, "playos-update-fetch: cannot reach %s: %s\n", g_socket,
                strerror(errno));
        return;
    }

    memset(&msg, 0, sizeof(msg));
    rc = playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION, type, fields,
                                      &msg);
    if (rc == 0) {
        (void)playos_ipc_client_send(fd, &msg);
        playos_ipc_message_free(&msg);
    }
    close(fd);
}

static void
report_error(const char *reason, long http_code)
{
    char fields[256];

    snprintf(fields, sizeof(fields),
             "\"request_id\":%ld,\"reason\":\"%s\",\"http_code\":%ld",
             g_request_id, reason ? reason : "unknown", http_code);
    report(PLAYOS_IPC_TYPE_UPDATE_FETCH_ERROR, fields);
}

/* ── libcurl plumbing ───────────────────────────────────────────────── */

struct sink {
    FILE     *f;
    long long written;
    long long limit;          /* 0 = unlimited */
    int       overflow;
};

static size_t
write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    struct sink *s = userdata;
    size_t n = size * nmemb;

    if (s->limit > 0 && s->written + (long long)n > s->limit) {
        s->overflow = 1;
        return 0;             /* aborts the transfer */
    }
    if (s->f && fwrite(ptr, 1, n, s->f) != n)
        return 0;
    s->written += (long long)n;
    return n;
}

struct progress_state {
    time_t last_report;
    int    last_percent;
    long long total;
};

static int
progress_cb(void *userdata, curl_off_t dltotal, curl_off_t dlnow,
            curl_off_t ultotal, curl_off_t ulnow)
{
    struct progress_state *p = userdata;
    long long total = (long long)dltotal;
    long long now = (long long)dlnow;
    int percent = 0;
    time_t t = time(NULL);
    char fields[256];

    (void)ultotal;
    (void)ulnow;

    if (p->total > 0)
        total = p->total;
    if (total > 0)
        percent = (int)((now * 100) / total);

    if (t == p->last_report && percent == p->last_percent)
        return 0;
    if (percent == p->last_percent && t - p->last_report < 1)
        return 0;

    p->last_report = t;
    p->last_percent = percent;

    snprintf(fields, sizeof(fields),
             "\"request_id\":%ld,\"step\":\"download\",\"percent\":%d,"
             "\"received\":%lld,\"total\":%lld",
             g_request_id, percent, now, total);
    report(PLAYOS_IPC_TYPE_UPDATE_FETCH_PROGRESS, fields);
    return 0;
}

/* Configure a handle the same way for every transfer. On failure returns -1 and
 * sets *reason; the caller reports exactly once. */
static int
configure(CURL *h, const char *url, FILE *out, struct sink *sink,
           struct progress_state *prog, const char **reason)
{
    struct stat st;

    if (!g_allow_http && strncmp(url, "https://", 8) != 0) {
        *reason = "insecure_url";
        return -1;
    }
    if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) {
        *reason = "bad_url";
        return -1;
    }

    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, CONNECT_TIMEOUT_S);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, TOTAL_TIMEOUT_S);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, LOW_SPEED_BYTES);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, LOW_SPEED_TIME_S);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "playos-update-fetch/1");
    /* TLS verification is never disabled: a missing CA bundle is an error. */
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
    if (stat(CA_BUNDLE, &st) == 0)
        curl_easy_setopt(h, CURLOPT_CAINFO, CA_BUNDLE);

    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, sink);
    if (prog) {
        curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, progress_cb);
        curl_easy_setopt(h, CURLOPT_XFERINFODATA, prog);
        curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    } else {
        curl_easy_setopt(h, CURLOPT_NOPROGRESS, 1L);
    }

    sink->f = out;
    sink->written = 0;

    return 0;
}

static const char *
curl_reason(CURLcode rc)
{
    switch (rc) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
        return "no_network";
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:
        return "tls_failed";
    case CURLE_OPERATION_TIMEDOUT:
        return "timeout";
    case CURLE_WRITE_ERROR:
        return "write_failed";
    default:
        return "download_failed";
    }
}

/* ── Modes ──────────────────────────────────────────────────────────── */

static int
fetch_to_file(const char *url, const char *path, long long limit,
              long *http_code, const char **reason)
{
    CURL *h = curl_easy_init();
    FILE *f;
    struct sink sink;
    CURLcode rc;

    if (!h) {
        *reason = "internal";
        return -1;
    }
    f = fopen(path, "wb");
    if (!f) {
        curl_easy_cleanup(h);
        *reason = "write_failed";
        return -1;
    }

    memset(&sink, 0, sizeof(sink));
    sink.limit = limit;
    if (configure(h, url, f, &sink, NULL, reason) != 0) {
        fclose(f);
        unlink(path);
        curl_easy_cleanup(h);
        return -1;
    }

    rc = curl_easy_perform(h);
    if (http_code)
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, http_code);
    fclose(f);
    curl_easy_cleanup(h);

    if (rc != CURLE_OK) {
        unlink(path);
        if (sink.overflow && http_code && *http_code >= 400)
            *reason = "http_error";   /* a big error page, not a big manifest */
        else
            *reason = (rc == CURLE_WRITE_ERROR && sink.overflow)
                          ? "too_large" : curl_reason(rc);
        return -1;
    }
    if (http_code && (*http_code < 200 || *http_code >= 300)) {
        unlink(path);
        *reason = "http_error";
        return -1;
    }
    return 0;
}

static int
mode_check(const char *url, const char *manifest_out, const char *sig_out)
{
    char *sig_url;
    const char *reason = "unknown";
    long code = 0;
    size_t n = strlen(url) + 5;
    char fields[512];

    sig_url = malloc(n);
    if (!sig_url) {
        report_error("internal", 0);
        return 1;
    }
    snprintf(sig_url, n, "%s.sig", url);

    if (fetch_to_file(url, manifest_out, MANIFEST_MAX, &code, &reason) != 0) {
        report_error(reason, code);
        free(sig_url);
        return 1;
    }
    if (fetch_to_file(sig_url, sig_out, 1024, &code, &reason) != 0) {
        unlink(manifest_out);
        report_error(reason, code);
        free(sig_url);
        return 1;
    }
    free(sig_url);

    snprintf(fields, sizeof(fields),
             "\"request_id\":%ld,\"manifest\":\"%s\",\"sig\":\"%s\"",
             g_request_id, manifest_out, sig_out);
    report(PLAYOS_IPC_TYPE_UPDATE_FETCH_FETCHED, fields);
    return 0;
}

static long long
file_size(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0)
        return -1;
    return (long long)st.st_size;
}

static int
mode_download(const char *url, const char *part, long long expected_size)
{
    CURL *h;
    FILE *f;
    struct sink sink;
    struct progress_state prog;
    CURLcode rc;
    long code = 0;
    long long have;
    const char *reason = "unknown";
    char fields[384];

    if (expected_size <= 0) {
        report_error("bad_request", 0);
        return 1;
    }

    /* Resume only from a partial that cannot already be complete; a longer
     * .part is corrupt and is discarded. */
    have = file_size(part);
    if (have > expected_size) {
        unlink(part);
        have = -1;
    }

    h = curl_easy_init();
    if (!h) {
        report_error("internal", 0);
        return 1;
    }
    f = fopen(part, have > 0 ? "ab" : "wb");
    if (!f) {
        curl_easy_cleanup(h);
        report_error("write_failed", 0);
        return 1;
    }

    memset(&sink, 0, sizeof(sink));
    memset(&prog, 0, sizeof(prog));
    sink.limit = expected_size;
    prog.total = expected_size;
    prog.last_percent = -1;

    if (configure(h, url, f, &sink, &prog, &reason) != 0) {
        fclose(f);
        curl_easy_cleanup(h);
        report_error(reason, 0);
        return 1;
    }
    if (have > 0)
        curl_easy_setopt(h, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)have);

    rc = curl_easy_perform(h);
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
    fclose(f);
    curl_easy_cleanup(h);

    if (rc != CURLE_OK) {
        if (sink.overflow && code >= 400)
            reason = "http_error";
        else
            reason = (rc == CURLE_WRITE_ERROR && sink.overflow)
                         ? "too_large" : curl_reason(rc);
        report_error(reason, code);
        return 1;
    }
    if (code < 200 || code >= 300) {
        unlink(part);
        report_error("http_error", code);
        return 1;
    }

    if (file_size(part) != expected_size) {
        report_error("size_mismatch", code);
        return 1;
    }

    snprintf(fields, sizeof(fields),
             "\"request_id\":%ld,\"path\":\"%s\",\"size\":%lld",
             g_request_id, part, expected_size);
    report(PLAYOS_IPC_TYPE_UPDATE_FETCH_COMPLETE, fields);
    return 0;
}

/* ── Entry point ────────────────────────────────────────────────────── */

static void
usage(void)
{
    fprintf(stderr,
            "usage: playos-update-fetch check --url URL --manifest-out P --sig-out P\n"
            "       playos-update-fetch download --url URL --part P --size N\n"
            "common: --request-id N --socket PATH --allow-http\n");
}

int
main(int argc, char **argv)
{
    const char *mode, *url = NULL, *manifest_out = NULL, *sig_out = NULL;
    const char *part = NULL;
    long long size = 0;
    int rc;

    if (argc < 2) {
        usage();
        return 2;
    }
    mode = argv[1];

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;

        if (strcmp(a, "--url") == 0 && v) { url = v; i++; }
        else if (strcmp(a, "--manifest-out") == 0 && v) { manifest_out = v; i++; }
        else if (strcmp(a, "--sig-out") == 0 && v) { sig_out = v; i++; }
        else if (strcmp(a, "--part") == 0 && v) { part = v; i++; }
        else if (strcmp(a, "--size") == 0 && v) { size = strtoll(v, NULL, 10); i++; }
        else if (strcmp(a, "--request-id") == 0 && v) { g_request_id = strtol(v, NULL, 10); i++; }
        else if (strcmp(a, "--socket") == 0 && v) { g_socket = v; i++; }
        else if (strcmp(a, "--allow-http") == 0) { g_allow_http = 1; }
        else { usage(); return 2; }
    }

    if (!url) {
        usage();
        return 2;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
        report_error("internal", 0);
        return 1;
    }

    if (strcmp(mode, "check") == 0) {
        if (!manifest_out || !sig_out) {
            usage();
            rc = 2;
        } else {
            rc = mode_check(url, manifest_out, sig_out);
        }
    } else if (strcmp(mode, "download") == 0) {
        if (!part || size <= 0) {
            usage();
            rc = 2;
        } else {
            rc = mode_download(url, part, size);
        }
    } else {
        usage();
        rc = 2;
    }

    curl_global_cleanup();
    return rc;
}
