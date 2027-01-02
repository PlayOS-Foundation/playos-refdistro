/*
 * playos-devd — dev-only companion service (Sprint 30)
 *
 * Speaks the v1 JSON-lines protocol on /run/playos/devd.sock and optionally
 * 127.0.0.1:7788. It orchestrates verified staging, bind mounts, shell restarts,
 * screenshots and log streaming. It must never be shipped in production.
 *
 * SPDX-License-Identifier: MIT
 */

#include "devd.h"
#include "sha256.h"
#include "third_party/cjson/cJSON.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include "playos/playos_device.h"
#include "playos/playos.h"
#include <linux/input-event-codes.h>
#include <linux/uinput.h>
#include <math.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define DEVD_MAX_FRAME   (1024u * 1024u)
#define DEVD_MAX_CHUNK   (64u * 1024u)
#define DEVD_MAX_UPLOAD  (64u * 1024u * 1024u)
#define DEVD_MAX_BUNDLE  (256u * 1024u * 1024u)
#define DEVD_MAX_CLIENTS 2
#define DEVD_MAX_LINE    4096

#define DEVD_UNIX        "/run/playos/devd.sock"
#define DEVD_TOKEN_PATH  "/run/playos/devd.token"
#define DEVD_READY_PATH  "/run/playos/devd.ready"
#define DEVD_DEVICE_ID   "/data/config/device-id"
#define DEVD_LOG_PATH    "/data/log/devd.log"
#define DEVD_STAGING     "/data/devd/staging"
#define DEVD_REPORTS     "/data/devd/reports"
#define DEVD_HOTSWAP     "/data/shell-hotswap"
#define DEVD_UPDATES     "/data/updates"
#define DEVD_MAX_RAW     (256u * 1024u)
#define PLAYOS_CONTROL_SOCKET "/run/playos/control.sock"
#define PLAYOS_CTRL_MAGIC 0x504C4F53u
#define PLAYOS_CTRL_TIMEOUT_MS 300000
#define PLAYOS_BOOT_JSON "/EFI/playos/boot.json"
#define PLAYOS_INIT_LOG  "/data/log/init.log"

static volatile sig_atomic_t g_running = 1;
static char g_token[65];
static int g_unix_fd = -1;
static int g_tcp_fd = -1;
static int g_beacon_fd = -1;
static int g_beacon_port = 7788;
static int g_uinput_pad = -1;
static int g_uinput_kbd = -1;
static unsigned g_stream_seq = 0;
static unsigned g_report_seq = 0;
static char g_device_id[17];

static void caps_add(cJSON *caps);

/* Sprint 63 helpers (defined later) */
static long read_long_file(const char *path);
static int proc_cpu_rss(pid_t pid, long *ticks, long *rss_kb);
static pid_t find_game_pid(const char *game_id);
static int mkdir_p(const char *path);
static int find_running_game(char *out, size_t outsz);
static double now_monotonic_ms(void);
static cJSON *metrics_summary_json(const devd_metrics_t *m);
static void add_metric_value(cJSON *o, const char *key, const devd_metrics_t *m,
                             unsigned flag, double scale);
static cJSON *build_gpu_json(void);
static cJSON *build_thermal_zones_json(void);
static cJSON *build_power_json(char *profile_out, size_t profile_outsz);
static cJSON *build_audio_json(void);
static int write_text_atomic(const char *path, const char *text);
static void get_perf_profile_name(char *out, size_t outsz);

/* Sprint 21: local user profile helpers (defined with the screenshot code). */
static int devd_profile_id_valid(const char *id);
static void devd_active_profile_id(char *out, size_t outsz);
static int devd_profile_lookup(const char *id, char *name, size_t namesz,
                               char *color, size_t colorsz);

typedef struct {
    int    active;
    char   id[32];
    char   kind[16];
    char   name[128];
    char   path[512];
    int    fd;
    sha256_ctx sha;
    off_t  written;
    off_t  expected;
    char   expected_hex[65];
    int    owner_fd;
    int    detached;
} upload_t;

static upload_t g_upload;

static int file_sha256(const char *path, char out[65]);

typedef struct {
    int    fd;
    int    authed;
    int    close_after;
    int    auth_failures;
    char   buf[DEVD_MAX_FRAME];
    size_t len;

    int    stream_fd;
    char   stream_id[24];
    char   stream_path[512];
    off_t  stream_off;
    char   stream_partial[DEVD_MAX_LINE];
    size_t stream_partial_len;
    char   stream_grep[128];
    char   stream_level[8];
    int    stream_since_boot;
    int    raw_upload;
    int    stream_screen;
    int    screen_fps;
    double screen_until;
    double screen_next;
    unsigned screen_frames;
    unsigned screen_dropped;
    double keepalive_at;
} client_t;

static client_t g_clients[DEVD_MAX_CLIENTS];

/* ── small helpers ─────────────────────────────────────────────────── */

static void
on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

static void
log_line(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(DEVD_LOG_PATH, "a");
    if (!f)
        return;
    fprintf(f, "%ld ", (long)time(NULL));
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int
write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void
send_json(client_t *c, cJSON *obj)
{
    char *txt;
    if (!obj)
        return;
    txt = cJSON_PrintUnformatted(obj);
    if (txt) {
        write_all(c->fd, txt, strlen(txt));
        write_all(c->fd, "\n", 1);
        cJSON_free(txt);
    }
    cJSON_Delete(obj);
}

static cJSON *
response(int id)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "v", 1);
    cJSON_AddNumberToObject(o, "id", id);
    cJSON_AddBoolToObject(o, "ok", 1);
    return o;
}

static void
send_error(client_t *c, int id, const char *code, const char *message)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *e = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "v", 1);
    cJSON_AddNumberToObject(o, "id", id);
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(e, "code", code);
    cJSON_AddStringToObject(e, "message", message ? message : "");
    cJSON_AddItemToObject(o, "error", e);
    send_json(c, o);
}

static const char *
jstr(cJSON *o, const char *key)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return (cJSON_IsString(v) && v->valuestring) ? v->valuestring : NULL;
}

static int
jint(cJSON *o, const char *key, int fallback)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(v) ? (int)v->valuedouble : fallback;
}

const char *
devd_device_arch(void)
{
#if defined(__x86_64__) || defined(__amd64__)
    return "x86_64";
#elif defined(__aarch64__)
    return "aarch64";
#else
    return "unknown";
#endif
}

static int
manifest_required_string(cJSON *root, const char *key, char *out, size_t outsz)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsString(v) || !v->valuestring || !v->valuestring[0])
        return -1;
    if (snprintf(out, outsz, "%s", v->valuestring) >= (int)outsz)
        return -1;
    return 0;
}

const char *
devd_manifest_validate(const char *json, const char *expected_id,
                       const char *device_arch, int max_api,
                       struct devd_manifest_info *out, char *err, size_t errsz)
{
    static char fallback_err[160];
    if (!err || errsz == 0) {
        err = fallback_err;
        errsz = sizeof(fallback_err);
    }
    err[0] = '\0';
    cJSON *root = json ? cJSON_Parse(json) : NULL;
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        snprintf(err, errsz, "manifest.json is missing or not a JSON object");
        return "invalid_manifest";
    }

    struct devd_manifest_info info;
    memset(&info, 0, sizeof(info));
    if (manifest_required_string(root, "id", info.id, sizeof(info.id)) != 0 ||
        manifest_required_string(root, "name", info.name, sizeof(info.name)) != 0 ||
        manifest_required_string(root, "version", info.version,
                                 sizeof(info.version)) != 0) {
        snprintf(err, errsz, "manifest requires non-empty id, name and version");
        cJSON_Delete(root);
        return "invalid_manifest";
    }
    if (!devd_game_id_valid(info.id)) {
        snprintf(err, errsz, "manifest id %s is not a safe game id", info.id);
        cJSON_Delete(root);
        return "invalid_manifest";
    }
    if (expected_id && strcmp(info.id, expected_id) != 0) {
        snprintf(err, errsz, "manifest id %s does not match requested id %s",
                 info.id, expected_id);
        cJSON_Delete(root);
        return "id_mismatch";
    }
    if (manifest_required_string(root, "executable", info.executable,
                                 sizeof(info.executable)) != 0 ||
        !devd_rel_path_valid(info.executable)) {
        snprintf(err, errsz, "manifest executable is not a safe relative path");
        cJSON_Delete(root);
        return "unsafe_path";
    }
    cJSON *icon = cJSON_GetObjectItemCaseSensitive(root, "icon");
    if (icon && !cJSON_IsNull(icon)) {
        if (!cJSON_IsString(icon) || !icon->valuestring ||
            !devd_rel_path_valid(icon->valuestring) ||
            strlen(icon->valuestring) >= sizeof(info.icon)) {
            snprintf(err, errsz, "manifest icon is not a safe relative path");
            cJSON_Delete(root);
            return "unsafe_path";
        }
        snprintf(info.icon, sizeof(info.icon), "%s", icon->valuestring);
    }
    char arch[64];
    if (manifest_required_string(root, "architecture", arch, sizeof(arch)) != 0) {
        snprintf(err, errsz, "manifest architecture is required");
        cJSON_Delete(root);
        return "invalid_manifest";
    }
    if (device_arch && strcmp(arch, device_arch) != 0) {
        snprintf(err, errsz, "manifest architecture %s does not match device %s",
                 arch, device_arch);
        cJSON_Delete(root);
        return "arch_mismatch";
    }
    cJSON *api = cJSON_GetObjectItemCaseSensitive(root, "api_version");
    if (!cJSON_IsNumber(api) || api->valuedouble != (double)(int)api->valuedouble ||
        (int)api->valuedouble < 1) {
        snprintf(err, errsz, "manifest api_version must be an integer >= 1");
        cJSON_Delete(root);
        return "invalid_manifest";
    }
    int api_version = (int)api->valuedouble;
    if (max_api > 0 && api_version > max_api) {
        snprintf(err, errsz, "manifest api_version %d is newer than device API %d",
                 api_version, max_api);
        cJSON_Delete(root);
        return "api_too_new";
    }
    if (out)
        *out = info;
    cJSON_Delete(root);
    return NULL;
}

static int
jbool(cJSON *o, const char *key, int fallback)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : fallback;
}

static void
hex_random(char out[65])
{
    unsigned char bytes[32];
    size_t got = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        while (got < sizeof(bytes)) {
            ssize_t n = read(fd, bytes + got, sizeof(bytes) - got);
            if (n <= 0)
                break;
            got += (size_t)n;
        }
        close(fd);
    }
    if (got != sizeof(bytes)) {
        for (size_t i = 0; i < sizeof(bytes); i++)
            bytes[i] = (unsigned char)(rand() ^ (int)time(NULL) ^ (int)i);
    }
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(bytes); i++) {
        out[i * 2] = hx[bytes[i] >> 4];
        out[i * 2 + 1] = hx[bytes[i] & 15];
    }
    out[64] = '\0';
}

static int
token_ok(const char *candidate)
{
    if (!candidate || strlen(candidate) != 64)
        return 0;
    unsigned char diff = 0;
    for (int i = 0; i < 64; i++)
        diff |= (unsigned char)(candidate[i] ^ g_token[i]);
    return diff == 0;
}

static int
read_file(const char *path, char *out, size_t outsz)
{
    FILE *f = fopen(path, "r");
    size_t n;
    if (!f)
        return -1;
    n = fread(out, 1, outsz - 1, f);
    fclose(f);
    out[n] = '\0';
    return 0;
}

static int
read_key(const char *path, const char *key, char *out, size_t outsz)
{
    FILE *f = fopen(path, "r");
    char line[512];
    size_t klen = strlen(key);
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) == 0 && line[klen] == '=') {
            char *v = line + klen + 1;
            char *nl = strchr(v, '\n');
            if (nl) *nl = '\0';
            snprintf(out, outsz, "%s", v);
            fclose(f);
            return 0;
        }
    }
    fclose(f);
    return -1;
}

/* ── base64 ────────────────────────────────────────────────────────── */

static const char b64tab[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *
devd_base64_encode(const unsigned char *data, size_t len)
{
    size_t out_len = 4 * ((len + 2) / 3);
    char *out = malloc(out_len + 1);
    size_t i, j = 0;
    if (!out)
        return NULL;
    for (i = 0; i + 2 < len; i += 3) {
        uint32_t v = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8) |
                     data[i + 2];
        out[j++] = b64tab[(v >> 18) & 63];
        out[j++] = b64tab[(v >> 12) & 63];
        out[j++] = b64tab[(v >> 6) & 63];
        out[j++] = b64tab[v & 63];
    }
    if (i < len) {
        uint32_t v = (uint32_t)data[i] << 16;
        out[j++] = b64tab[(v >> 18) & 63];
        if (i + 1 < len) {
            v |= (uint32_t)data[i + 1] << 8;
            out[j++] = b64tab[(v >> 12) & 63];
            out[j++] = b64tab[(v >> 6) & 63];
            out[j++] = '=';
        } else {
            out[j++] = b64tab[(v >> 12) & 63];
            out[j++] = '=';
            out[j++] = '=';
        }
    }
    out[j] = '\0';
    return out;
}

static int
b64val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int
devd_base64_decode(const char *in, unsigned char **out, size_t *out_len)
{
    size_t n = strlen(in), j = 0;
    unsigned char *buf = malloc((n / 4 + 1) * 3 + 3);
    int quad[4], qn = 0;

    if (!buf)
        return -1;
    for (size_t i = 0; i < n; i++) {
        char c = in[i];
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t')
            continue;
        if (c == '=') {
            quad[qn++] = -2;
        } else {
            int v = b64val(c);
            if (v < 0) { free(buf); return -1; }
            quad[qn++] = v;
        }
        if (qn == 4) {
            if (quad[0] < 0 || quad[1] < 0) { free(buf); return -1; }
            buf[j++] = (unsigned char)((quad[0] << 2) | (quad[1] >> 4));
            if (quad[2] >= 0)
                buf[j++] = (unsigned char)(((quad[1] & 15) << 4) | (quad[2] >> 2));
            if (quad[3] >= 0)
                buf[j++] = (unsigned char)(((quad[2] & 3) << 6) | quad[3]);
            qn = 0;
        }
    }
    if (qn != 0) { free(buf); return -1; }
    *out = buf;
    *out_len = j;
    return 0;
}

/* ── path safety ───────────────────────────────────────────────────── */

static int
path_has_dotdot(const char *rel)
{
    const char *p = rel;
    while (*p) {
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == 2 && p[0] == '.' && p[1] == '.')
            return 1;
        p = e ? e + 1 : p + n;
    }
    return 0;
}

int
devd_path_join(const char *root, const char *rel, char *out, size_t outsz)
{
    char root_real[PATH_MAX];
    char candidate[PATH_MAX];
    char resolved[PATH_MAX];

    if (!rel || !*rel || rel[0] == '/' || path_has_dotdot(rel))
        return -1;
    if (!realpath(root, root_real))
        return -1;
    if (snprintf(candidate, sizeof(candidate), "%s/%s", root_real, rel) >=
        (int)sizeof(candidate))
        return -1;
    if (!realpath(candidate, resolved)) {
        /* For write targets, resolve the parent and rebuild the leaf. */
        char parent[PATH_MAX];
        const char *slash = strrchr(candidate, '/');
        if (!slash)
            return -1;
        snprintf(parent, sizeof(parent), "%.*s",
                 (int)(slash - candidate), candidate);
        if (!realpath(parent, resolved))
            return -1;
        if (snprintf(resolved + strlen(resolved),
                     sizeof(resolved) - strlen(resolved), "/%s", slash + 1) >=
            (int)(sizeof(resolved) - strlen(resolved)))
            return -1;
    }
    size_t rlen = strlen(root_real);
    if (strncmp(resolved, root_real, rlen) != 0 ||
        (resolved[rlen] != '/' && resolved[rlen] != '\0'))
        return -1;
    if (snprintf(out, outsz, "%s", resolved) >= (int)outsz)
        return -1;
    return 0;
}

int
devd_rel_path_valid(const char *rel)
{
    if (!rel || !rel[0])
        return 0;
    size_t len = strlen(rel);
    if (len > 255 || rel[0] == '/' || rel[len - 1] == '/')
        return 0;
    const char *p = rel;
    while (*p) {
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == 0 || (n == 1 && p[0] == '.') ||
            (n == 2 && p[0] == '.' && p[1] == '.'))
            return 0;
        for (size_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)p[i];
            if (c == '\\' || c < 0x20 || c == 0x7f)
                return 0;
        }
        if (!e)
            break;
        p = e + 1;
    }
    return 1;
}

int
devd_remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(path) == 0 || errno == ENOENT ? 0 : -1;
    DIR *d = opendir(path);
    if (!d)
        return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char child[PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", path, e->d_name) >=
            (int)sizeof(child)) {
            rc = -1;
            break;
        }
        if (devd_remove_tree(child) != 0) {
            rc = -1;
            break;
        }
    }
    closedir(d);
    if (rc == 0 && rmdir(path) != 0)
        rc = -1;
    return rc;
}

int
devd_stage_cleanup(const char *staging_root, const char *payload_path)
{
    if (!staging_root || !payload_path)
        return -1;
    size_t rlen = strlen(staging_root);
    if (rlen == 0 || staging_root[rlen - 1] != '/')
        return -1;
    char parent[PATH_MAX];
    if (snprintf(parent, sizeof(parent), "%s", payload_path) >=
        (int)sizeof(parent))
        return -1;
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent)
        return -1;
    *slash = '\0';
    if (strncmp(parent, staging_root, rlen) != 0 || parent[rlen] == '\0')
        return -1;
    return devd_remove_tree(parent);
}

int
devd_game_swap(const char *root, const char *id, const char *stage_dir,
               int *replaced, char *err, size_t errsz)
{
    if (replaced)
        *replaced = 0;
    if (!root || !id || !stage_dir || !devd_game_id_valid(id)) {
        if (err && errsz)
            snprintf(err, errsz, "invalid install arguments");
        return -1;
    }
    if (mkdir_p(root) != 0) {
        if (err && errsz)
            snprintf(err, errsz, "cannot create games root");
        return -1;
    }
    char cur[PATH_MAX], newp[PATH_MAX], oldp[PATH_MAX];
    if (snprintf(cur, sizeof(cur), "%s/%s", root, id) >= (int)sizeof(cur) ||
        snprintf(newp, sizeof(newp), "%s/%s.new", root, id) >= (int)sizeof(newp) ||
        snprintf(oldp, sizeof(oldp), "%s/%s.old", root, id) >= (int)sizeof(oldp)) {
        if (err && errsz)
            snprintf(err, errsz, "install path too long");
        return -1;
    }
    (void)devd_remove_tree(newp);
    (void)devd_remove_tree(oldp);
    if (rename(stage_dir, newp) != 0) {
        if (err && errsz)
            snprintf(err, errsz, "cannot stage new install");
        return -1;
    }
    struct stat st;
    int had_prev = lstat(cur, &st) == 0;
    if (had_prev && rename(cur, oldp) != 0) {
        (void)devd_remove_tree(newp);
        if (err && errsz)
            snprintf(err, errsz, "cannot move previous install");
        return -1;
    }
    if (rename(newp, cur) != 0) {
        if (had_prev)
            (void)rename(oldp, cur);
        (void)devd_remove_tree(newp);
        if (err && errsz)
            snprintf(err, errsz, "cannot activate new install");
        return -1;
    }
    if (had_prev)
        (void)devd_remove_tree(oldp);
    if (replaced)
        *replaced = had_prev;
    return 0;
}

/* ── process helpers ───────────────────────────────────────────────── */

static pid_t
find_process(const char *name)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        char path[300], cmd[512];
        FILE *f;
        size_t n;
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;

        snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        f = fopen(path, "r");
        if (f) {
            n = fread(cmd, 1, sizeof(cmd) - 1, f);
            fclose(f);
            cmd[n] = '\0';
            if (n > 0) {
                char *base = strrchr(cmd, '/');
                base = base ? base + 1 : cmd;
                if (strcmp(base, name) == 0) {
                    pid_t pid = (pid_t)atoi(e->d_name);
                    closedir(d);
                    return pid;
                }
                continue;
            }
        }

        /* Fallback: comm is truncated to 15 chars for long names. */
        snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
        f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(cmd, sizeof(cmd), f)) {
            cmd[strcspn(cmd, "\n")] = '\0';
            if (strncmp(cmd, name, 15) == 0) {
                pid_t pid = (pid_t)atoi(e->d_name);
                fclose(f);
                closedir(d);
                return pid;
            }
        }
        fclose(f);
    }
    closedir(d);
    return 0;
}

static int
wait_new_process(const char *name, pid_t old_pid, int timeout_ms)
{
    int waited = 0;
    while (waited < timeout_ms) {
        pid_t pid = find_process(name);
        if (pid > 0 && pid != old_pid)
            return pid;
        usleep(100 * 1000);
        waited += 100;
    }
    return 0;
}


/* ── tar extraction (strict ustar) ─────────────────────────────────── */

static int
mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    size_t len;
    snprintf(tmp, sizeof(tmp), "%s", path);
    len = strlen(tmp);
    if (len == 0)
        return -1;
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

static unsigned long long
tar_octal(const char *s, size_t n)
{
    unsigned long long v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] >= '0' && s[i] <= '7')
            v = v * 8 + (unsigned long long)(s[i] - '0');
        else if (s[i] == ' ' || s[i] == '\0')
            break;
        else
            return ~0ULL;
    }
    return v;
}

int
devd_tar_extract(const char *tar_path, const char *dst_dir)
{
    FILE *f = fopen(tar_path, "rb");
    char header[512];
    char name[300];
    int rc = -1;

    if (!f)
        return -1;
    if (mkdir_p(dst_dir) != 0)
        goto out;

    for (;;) {
        size_t n = fread(header, 1, sizeof(header), f);
        if (n == 0)
            break;
        if (n != sizeof(header))
            goto out;
        int all_zero = 1;
        for (size_t i = 0; i < sizeof(header); i++)
            if (header[i] != 0) { all_zero = 0; break; }
        if (all_zero)
            break;

        char type = header[156];
        if (type != '0' && type != '\0' && type != '5')
            goto out; /* symlink/hardlink/device/fifo/sparse rejected */

        const char *hname = header;
        const char *prefix = header + 345;
        if (prefix[0] && prefix[0] != '\0') {
            snprintf(name, sizeof(name), "%.155s/%.100s", prefix, hname);
        } else {
            snprintf(name, sizeof(name), "%.100s", hname);
        }
        size_t nlen = strlen(name);
        int trailing_slash = nlen > 0 && name[nlen - 1] == '/';
        while (nlen > 0 && name[nlen - 1] == '/')
            name[--nlen] = '\0';
        if (name[0] == '\0')
            continue;
        if (trailing_slash && type != '5')
            goto out;
        if (!devd_rel_path_valid(name))
            goto out;

        unsigned long long mode = tar_octal(header + 100, 8);
        int exec_bit = mode != ~0ULL && (mode & 0111) != 0;
        unsigned long long size = tar_octal(header + 124, 12);
        if (size == ~0ULL || size > DEVD_MAX_UPLOAD)
            goto out;

        char out[PATH_MAX];
        {
            char rel_parent[300], full_parent[PATH_MAX];
            const char *slash = strrchr(name, '/');
            if (slash) {
                size_t plen = (size_t)(slash - name);
                if (plen == 0 || plen >= sizeof(rel_parent))
                    goto out;
                memcpy(rel_parent, name, plen);
                rel_parent[plen] = '\0';
                if (snprintf(full_parent, sizeof(full_parent), "%s/%s",
                             dst_dir, rel_parent) >= (int)sizeof(full_parent) ||
                    mkdir_p(full_parent) != 0)
                    goto out;
            }
        }
        if (devd_path_join(dst_dir, name, out, sizeof(out)) != 0)
            goto out;

        if (type == '5') {
            if (mkdir_p(out) != 0)
                goto out;
            (void)chmod(out, 0755);
        } else {
            char parent[PATH_MAX];
            snprintf(parent, sizeof(parent), "%s", out);
            char *slash = strrchr(parent, '/');
            if (slash) {
                *slash = '\0';
                if (mkdir_p(parent) != 0)
                    goto out;
            }
            int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
            if (fd < 0)
                goto out;
            unsigned long long left = size;
            char buf[8192];
            while (left > 0) {
                size_t want = left > sizeof(buf) ? sizeof(buf) : (size_t)left;
                if (fread(buf, 1, want, f) != want) {
                    close(fd);
                    goto out;
                }
                if (write_all(fd, buf, want) != 0) {
                    close(fd);
                    goto out;
                }
                left -= want;
            }
            (void)fchmod(fd, exec_bit ? 0755 : 0644);
            close(fd);
        }
        unsigned long long pad = (512 - (size % 512)) % 512;
        if (pad && fseek(f, (long)pad, SEEK_CUR) != 0)
            goto out;
    }
    rc = 0;
out:
    fclose(f);
    return rc;
}

/* ── uploads ───────────────────────────────────────────────────────── */

static void
upload_reset(void)
{
    if (g_upload.fd >= 0)
        close(g_upload.fd);
    memset(&g_upload, 0, sizeof(g_upload));
    g_upload.fd = -1;
}

int
devd_upload_kind_valid(const char *kind)
{
    return kind && (strcmp(kind, "binary") == 0 ||
                    strcmp(kind, "assets_tar") == 0 ||
                    strcmp(kind, "game_tar") == 0 ||
                    strcmp(kind, "update_bundle") == 0);
}

size_t
devd_upload_limit(const char *kind)
{
    if (kind && (strcmp(kind, "update_bundle") == 0 ||
                 strcmp(kind, "game_tar") == 0))
        return DEVD_MAX_BUNDLE;
    return DEVD_MAX_UPLOAD;
}

int
devd_upload_name_valid(const char *kind, const char *name)
{
    if (!name || !name[0] || strlen(name) >= 128)
        return 0;
    for (const char *p = name; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-'))
            return 0;
    }
    if (kind && strcmp(kind, "update_bundle") == 0) {
        size_t n = strlen(name);
        if (n <= 8 || strcmp(name + n - 8, ".playosb") != 0)
            return 0;
    }
    if (kind && strcmp(kind, "game_tar") == 0) {
        size_t n = strlen(name);
        if (n <= 4 || strcmp(name + n - 4, ".tar") != 0)
            return 0;
    }
    return 1;
}

static void
upload_detach(int fd)
{
    if (g_upload.active && g_upload.owner_fd == fd) {
        if (g_upload.fd >= 0)
            close(g_upload.fd);
        g_upload.fd = -1;
        g_upload.active = 0;
        g_upload.detached = 1;
        g_upload.owner_fd = 0;
    }
}

static int
upload_write_chunk_data(const char *data, size_t len, off_t offset)
{
    if (!g_upload.active || offset != g_upload.written)
        return -2;
    if (len > DEVD_MAX_RAW || g_upload.written + (off_t)len > g_upload.expected)
        return -1;
    if (write_all(g_upload.fd, data, len) != 0)
        return -1;
    sha256_update(&g_upload.sha, (const unsigned char *)data, len);
    g_upload.written += (off_t)len;
    return 0;
}

static int
rehash_prefix(const char *path, off_t size, sha256_ctx *out)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    sha256_init(out);
    unsigned char buf[65536];
    off_t left = size;
    while (left > 0) {
        ssize_t n = read(fd, buf, left < (off_t)sizeof(buf) ? (size_t)left : sizeof(buf));
        if (n <= 0) {
            close(fd);
            return -1;
        }
        sha256_update(out, buf, (size_t)n);
        left -= n;
    }
    close(fd);
    return 0;
}

static int
upload_begin(cJSON *args, cJSON *resp)
{
    const char *kind = jstr(args, "kind");
    const char *name = jstr(args, "name");
    const char *sha = jstr(args, "sha256");
    int size = jint(args, "size", -1);
    char id[32];

    const char *resume = jstr(args, "resume_id");

    if (g_upload.active)
        return -2; /* busy */
    if (!devd_upload_kind_valid(kind) || !devd_upload_name_valid(kind, name))
        return -1;
    if (!sha || strlen(sha) != 64 || size < 0 ||
        (unsigned long long)size > devd_upload_limit(kind))
        return -1;

    if (resume && resume[0]) {
        for (const char *p = resume; *p; p++)
            if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                  *p == '-'))
                return -1;
        char dir[300], path[512];
        if (snprintf(dir, sizeof(dir), "%s/%s", DEVD_STAGING, resume) >= (int)sizeof(dir) ||
            snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path))
            return -1;
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
            return -1;
        if (st.st_size > (off_t)size)
            return -1;
        sha256_ctx sha_ctx;
        if (rehash_prefix(path, (off_t)st.st_size, &sha_ctx) != 0)
            return -1;
        memset(&g_upload, 0, sizeof(g_upload));
        g_upload.fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
        if (g_upload.fd < 0)
            return -1;
        snprintf(g_upload.id, sizeof(g_upload.id), "%s", resume);
        snprintf(g_upload.kind, sizeof(g_upload.kind), "%s", kind);
        snprintf(g_upload.name, sizeof(g_upload.name), "%s", name);
        snprintf(g_upload.path, sizeof(g_upload.path), "%s", path);
        snprintf(g_upload.expected_hex, sizeof(g_upload.expected_hex), "%s", sha);
        g_upload.expected = size;
        g_upload.written = (off_t)st.st_size;
        g_upload.sha = sha_ctx;
        g_upload.owner_fd = 0;   /* set by op_push after send */
        g_upload.active = 1;
        g_upload.detached = 0;
        cJSON_AddStringToObject(resp, "upload_id", resume);
        cJSON_AddNumberToObject(resp, "max_chunk", DEVD_MAX_CHUNK);
        cJSON_AddNumberToObject(resp, "received", (double)g_upload.written);
        cJSON_AddBoolToObject(resp, "resumed", 1);
        return 0;
    }

    if (g_upload.detached) {
        char dir[300];
        unlink(g_upload.path);
        snprintf(dir, sizeof(dir), "%s/%s", DEVD_STAGING, g_upload.id);
        rmdir(dir);
        upload_reset();
    }

    snprintf(id, sizeof(id), "u-%u-%ld", ++g_stream_seq, (long)getpid());
    snprintf(g_upload.id, sizeof(g_upload.id), "%s", id);
    snprintf(g_upload.kind, sizeof(g_upload.kind), "%s", kind);
    snprintf(g_upload.name, sizeof(g_upload.name), "%s", name);
    snprintf(g_upload.expected_hex, sizeof(g_upload.expected_hex), "%s", sha);
    g_upload.expected = size;

    char dir[300];
    if (snprintf(dir, sizeof(dir), "%s/%s", DEVD_STAGING, id) >= (int)sizeof(dir))
        return -1;
    if (mkdir_p(dir) != 0)
        return -1;
    if (snprintf(g_upload.path, sizeof(g_upload.path), "%s/%s", dir, name) >=
        (int)sizeof(g_upload.path))
        return -1;
    g_upload.fd = open(g_upload.path,
                       O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (g_upload.fd < 0)
        return -1;
    sha256_init(&g_upload.sha);
    g_upload.active = 1;
    g_upload.written = 0;

    cJSON_AddStringToObject(resp, "upload_id", id);
    cJSON_AddNumberToObject(resp, "max_chunk", DEVD_MAX_CHUNK);
    return 0;
}

static int
upload_chunk(cJSON *args, cJSON *resp)
{
    const char *id = jstr(args, "upload_id");
    const char *data = jstr(args, "data");
    int offset = jint(args, "offset", -1);
    unsigned char *raw = NULL;
    size_t raw_len = 0;

    if (!g_upload.active || !id || strcmp(id, g_upload.id) != 0)
        return -1;
    if (offset < 0 || offset != g_upload.written)
        return -2; /* conflict */
    if (!data || devd_base64_decode(data, &raw, &raw_len) != 0)
        return -1;
    if (raw_len > DEVD_MAX_CHUNK) {
        free(raw);
        return -1;
    }
    int rc = upload_write_chunk_data((const char *)raw, raw_len, offset);
    free(raw);
    if (rc != 0)
        return rc;
    cJSON_AddNumberToObject(resp, "received", (double)raw_len);
    return 0;
}

static int
upload_finish(cJSON *resp)
{
    unsigned char digest[32];
    char hex[65];

    if (!g_upload.active)
        return -1;
    if (g_upload.written != g_upload.expected)
        return -1;
    sha256_final(&g_upload.sha, digest);
    sha256_hex(digest, sizeof(digest), hex);
    if (g_upload.fd >= 0) {
        fsync(g_upload.fd);
        close(g_upload.fd);
    }
    g_upload.fd = -1;
    if (strcmp(hex, g_upload.expected_hex) != 0) {
        unlink(g_upload.path);
        char dir[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s/%s", DEVD_STAGING, g_upload.id);
        rmdir(dir);
        upload_reset();
        return -3; /* verify failed */
    }

    char rel[512];
    snprintf(rel, sizeof(rel), "staging/%s/%s", g_upload.id, g_upload.name);

    if (strcmp(g_upload.kind, "update_bundle") == 0) {
        char dst[PATH_MAX], dir[300];
        snprintf(dir, sizeof(dir), "%s/%s", DEVD_STAGING, g_upload.id);
        if (mkdir_p(DEVD_UPDATES) != 0 ||
            snprintf(dst, sizeof(dst), "%s/%s", DEVD_UPDATES, g_upload.name) >= (int)sizeof(dst)) {
            unlink(g_upload.path);
            rmdir(dir);
            upload_reset();
            return -5;
        }
        if (access(dst, F_OK) == 0) {
            char existing[65];
            if (file_sha256(dst, existing) != 0 || strcmp(existing, hex) != 0) {
                unlink(g_upload.path);
                rmdir(dir);
                upload_reset();
                return -5;
            }
            unlink(g_upload.path);
        } else if (rename(g_upload.path, dst) != 0) {
            unlink(g_upload.path);
            rmdir(dir);
            upload_reset();
            return -5;
        }
        rmdir(dir);
        cJSON_AddStringToObject(resp, "path", dst);
        cJSON_AddStringToObject(resp, "kind", "update_bundle");
        cJSON_AddStringToObject(resp, "sha256", hex);
        upload_reset();
        return 0;
    }

    int is_assets = strcmp(g_upload.kind, "assets_tar") == 0;
    int is_game = strcmp(g_upload.kind, "game_tar") == 0;
    if (is_assets || is_game) {
        char dir[300], dst[320];
        const char *leaf = is_game ? "game" : "assets";
        if (snprintf(dir, sizeof(dir), "%s/%s", DEVD_STAGING, g_upload.id) >= (int)sizeof(dir) ||
            snprintf(dst, sizeof(dst), "%s/%s", dir, leaf) >= (int)sizeof(dst)) {
            upload_reset();
            return -4;
        }
        if (devd_tar_extract(g_upload.path, dst) != 0) {
            (void)devd_remove_tree(dst);
            upload_reset();
            return -4;
        }
        snprintf(rel, sizeof(rel), "staging/%s/%s", g_upload.id, leaf);
        unlink(g_upload.path);
    }
    cJSON_AddStringToObject(resp, "path", rel);
    cJSON_AddStringToObject(resp, "kind",
                            is_assets ? "assets" : (is_game ? "game" : "binary"));
    cJSON_AddStringToObject(resp, "sha256", hex);
    upload_reset();
    return 0;
}

/* ── Sprint 31: control socket + boot.json ─────────────────────────── */

int
devd_update_path_valid(const char *path)
{
    static const char prefix[] = "/data/updates/";
    if (!path || strncmp(path, prefix, sizeof(prefix) - 1) != 0)
        return 0;
    const char *name = path + sizeof(prefix) - 1;
    if (strchr(name, '/'))
        return 0;
    return devd_upload_name_valid("update_bundle", name);
}

int
devd_display_mode_valid(const char *mode)
{
    return mode && (strcmp(mode, "mirror") == 0 || strcmp(mode, "external") == 0);
}

int
devd_config_key_valid(const char *key)
{
    return key && (strcmp(key, "theme") == 0 || strcmp(key, "accent") == 0 ||
                   strcmp(key, "hdmi_mode") == 0 || strcmp(key, "status_bar") == 0 ||
                   strcmp(key, "screenshot") == 0 || strcmp(key, "reduce_motion") == 0 ||
                   strcmp(key, "ui_sounds") == 0);
}

int
devd_config_value_valid(const char *key, const char *value)
{
    if (!devd_config_key_valid(key) || !value || !value[0])
        return 0;
    if (strcmp(key, "theme") == 0)
        return !strcmp(value, "blue") || !strcmp(value, "dark") ||
               !strcmp(value, "high-contrast") || !strcmp(value, "oled") ||
               !strcmp(value, "midnight");
    if (strcmp(key, "accent") == 0)
        return !strcmp(value, "auto") || !strcmp(value, "blue") ||
               !strcmp(value, "teal") || !strcmp(value, "amber") ||
               !strcmp(value, "violet");
    if (strcmp(key, "status_bar") == 0)
        return !strcmp(value, "full") || !strcmp(value, "compact") ||
               !strcmp(value, "off");
    if (strcmp(key, "hdmi_mode") == 0)
        return devd_display_mode_valid(value);
    /* boolean keys */
    return !strcmp(value, "true") || !strcmp(value, "false") ||
           !strcmp(value, "1") || !strcmp(value, "0");
}

int
devd_game_id_valid(const char *id)
{
    if (!id || !id[0] || strlen(id) >= 128)
        return 0;
    if (!((id[0] >= 'a' && id[0] <= 'z') || (id[0] >= 'A' && id[0] <= 'Z') ||
          (id[0] >= '0' && id[0] <= '9')))
        return 0;
    for (const char *p = id + 1; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-'))
            return 0;
    if (strstr(id, ".."))
        return 0;
    return 1;
}

int
devd_boot_state_read(const char *path, struct devd_boot_state *out)
{
    char buf[8192];
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (!root)
        return -1;
    memset(out, 0, sizeof(*out));

    cJSON *active = cJSON_GetObjectItemCaseSensitive(root, "active_slot");
    if (cJSON_IsString(active) && active->valuestring[0])
        out->active_slot = active->valuestring[0];

    for (int i = 0; i < 2; i++) {
        const char *key = i == 0 ? "slot_a" : "slot_b";
        cJSON *slot = cJSON_GetObjectItemCaseSensitive(root, key);
        cJSON *ver = slot ? cJSON_GetObjectItemCaseSensitive(slot, "version") : NULL;
        cJSON *health = slot ? cJSON_GetObjectItemCaseSensitive(slot, "health") : NULL;
        cJSON *count = slot ? cJSON_GetObjectItemCaseSensitive(slot, "boot_count") : NULL;
        if (cJSON_IsString(ver))
            snprintf(out->version[i], sizeof(out->version[i]), "%s", ver->valuestring);
        if (cJSON_IsString(health))
            snprintf(out->health[i], sizeof(out->health[i]), "%s", health->valuestring);
        if (cJSON_IsNumber(count))
            out->boot_count[i] = count->valueint;
    }
    cJSON_Delete(root);
    return (out->active_slot == 'a' || out->active_slot == 'b') ? 0 : -1;
}

static int
bundle_version(const char *path, char *out, size_t outsz)
{
    out[0] = '\0';
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    unsigned char hdr[8];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        memcmp(hdr, "PBS1", 4) != 0) {
        fclose(f);
        return -1;
    }
    uint32_t hl = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
                  ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
    if (hl == 0 || hl > 4096) {
        fclose(f);
        return -1;
    }
    char *json = malloc(hl + 1);
    if (!json) {
        fclose(f);
        return -1;
    }
    if (fread(json, 1, hl, f) != hl) {
        free(json);
        fclose(f);
        return -1;
    }
    fclose(f);
    json[hl] = '\0';
    cJSON *root = cJSON_Parse(json);
    free(json);
    if (!root)
        return -1;
    cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "version");
    int rc = -1;
    if (cJSON_IsString(ver) && ver->valuestring[0]) {
        snprintf(out, outsz, "%s", ver->valuestring);
        rc = 0;
    }
    cJSON_Delete(root);
    return rc;
}

static int
ctrl_open(void)
{
    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", PLAYOS_CONTROL_SOCKET);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    struct timeval tv = { .tv_sec = PLAYOS_CTRL_TIMEOUT_MS / 1000,
                          .tv_usec = (PLAYOS_CTRL_TIMEOUT_MS % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

static int
ctrl_send(int fd, const char *body)
{
    unsigned char hdr[8];
    uint32_t magic = PLAYOS_CTRL_MAGIC;
    uint32_t len = (uint32_t)strlen(body);
    memcpy(hdr, &magic, 4);
    memcpy(hdr + 4, &len, 4);
    struct iovec iov[2] = {
        { .iov_base = hdr, .iov_len = sizeof(hdr) },
        { .iov_base = (void *)body, .iov_len = len },
    };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = iov;
    msg.msg_iovlen = 2;
    return sendmsg(fd, &msg, MSG_NOSIGNAL) < 0 ? -1 : 0;
}

/* Returns 1 with a malloc'd body, 0 on EOF, -1 on error/timeout. */
static int
ctrl_recv(int fd, char **body_out)
{
    unsigned char buf[8 + 65536];
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n == 0)
        return 0;
    if (n < 8)
        return -1;
    uint32_t magic, len;
    memcpy(&magic, buf, 4);
    memcpy(&len, buf + 4, 4);
    if (magic != PLAYOS_CTRL_MAGIC || (size_t)len != (size_t)n - 8)
        return -1;
    char *body = malloc(len + 1);
    if (!body)
        return -1;
    memcpy(body, buf + 8, len);
    body[len] = '\0';
    *body_out = body;
    return 1;
}

static int
ctrl_request(const char *body, char *err, size_t errsz)
{
    int fd = ctrl_open();
    if (fd < 0) {
        snprintf(err, errsz, "control socket unavailable");
        return -1;
    }
    if (ctrl_send(fd, body) != 0) {
        close(fd);
        snprintf(err, errsz, "control send failed");
        return -1;
    }

    char *reply = NULL;
    int r = ctrl_recv(fd, &reply);
    if (r <= 0) {
        close(fd);
        snprintf(err, errsz, r == 0 ? "control closed before ack"
                                   : "control recv failed");
        return -1;
    }

    cJSON *root = cJSON_Parse(reply);
    free(reply);
    const char *type = root ? jstr(root, "type") : NULL;
    if (type && strcmp(type, "ApplyUpdateError") == 0) {
        const char *reason = jstr(root, "reason");
        snprintf(err, errsz, "%s", reason ? reason : "invalid_bundle");
        cJSON_Delete(root);
        close(fd);
        return -1;
    }
    if (!type || strcmp(type, "ApplyUpdateAck") != 0) {
        cJSON_Delete(root);
        close(fd);
        snprintf(err, errsz, "unexpected control reply");
        return -1;
    }
    cJSON_Delete(root);

    /* The handler runs synchronously and init closes the fd when it returns.
     * Read to EOF; a timeout is a failure, not success. */
    for (;;) {
        char *more = NULL;
        r = ctrl_recv(fd, &more);
        free(more);
        if (r == 0)
            break;
        if (r < 0) {
            close(fd);
            snprintf(err, errsz, "update timed out");
            return -1;
        }
    }
    close(fd);
    err[0] = '\0';
    return 0;
}

static void
last_apply_failure(char *out, size_t outsz)
{
    out[0] = '\0';
    FILE *f = fopen(PLAYOS_INIT_LOG, "rb");
    if (!f)
        return;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return;
    }
    long sz = ftell(f);
    long start = sz > 8192 ? sz - 8192 : 0;
    if (start < 0 || fseek(f, start, SEEK_SET) != 0) {
        fclose(f);
        return;
    }
    char buf[8193];
    size_t n = fread(buf, 1, 8192, f);
    fclose(f);
    buf[n] = '\0';

    char *last = NULL;
    for (char *p = buf; (p = strstr(p, "ApplyUpdate failed")) != NULL; p++)
        last = p;
    if (!last)
        return;
    char *nl = strchr(last, '\n');
    size_t len = nl ? (size_t)(nl - last) : strlen(last);
    if (len >= outsz)
        len = outsz - 1;
    memcpy(out, last, len);
    out[len] = '\0';
}

static void
op_update(client_t *c, int id, cJSON *args)
{
    const char *path = jstr(args, "path");
    if (!devd_update_path_valid(path) || access(path, R_OK) != 0) {
        send_error(c, id, "not_found", "bundle not found under /data/updates");
        return;
    }

    struct devd_boot_state before, after;
    if (devd_boot_state_read(PLAYOS_BOOT_JSON, &before) != 0) {
        send_error(c, id, "internal", "boot.json unreadable before update");
        return;
    }

    char version[64];
    (void)bundle_version(path, version, sizeof(version));

    cJSON *msg = cJSON_CreateObject();
    cJSON_AddNumberToObject(msg, "v", 1);
    cJSON_AddStringToObject(msg, "type", "ApplyUpdate");
    cJSON_AddStringToObject(msg, "path", path);
    char *body = cJSON_PrintUnformatted(msg);
    cJSON_Delete(msg);
    if (!body) {
        send_error(c, id, "internal", "cannot build request");
        return;
    }

    log_line("update begin path=%s", path);
    char err[160];
    int rc = ctrl_request(body, err, sizeof(err));
    cJSON_free(body);
    if (rc != 0) {
        log_line("update failed: %s", err);
        const char *code = "apply_failed";
        if (strcmp(err, "game_running") == 0 || strcmp(err, "invalid_bundle") == 0)
            code = err;
        send_error(c, id, code, err);
        return;
    }

    if (devd_boot_state_read(PLAYOS_BOOT_JSON, &after) != 0) {
        send_error(c, id, "apply_unknown", "boot.json unreadable after update");
        return;
    }

    int idx = after.active_slot == 'b' ? 1 : 0;
    int flipped = after.active_slot != before.active_slot;
    int pending = strcmp(after.health[idx], "pending") == 0;
    int version_ok = version[0] == '\0' || strcmp(after.version[idx], version) == 0;
    if (!flipped || !pending || !version_ok) {
        char detail[256];
        last_apply_failure(detail, sizeof(detail));
        log_line("update not applied: slot=%c health=%s version=%s",
                 after.active_slot, after.health[idx], after.version[idx]);
        send_error(c, id, "apply_failed",
                   detail[0] ? detail : "slot did not switch to pending");
        return;
    }

    char slot[2] = { after.active_slot, '\0' };
    log_line("update applied slot=%c version=%s", after.active_slot,
             after.version[idx]);
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "accepted", 1);
    cJSON_AddStringToObject(r, "active_slot", slot);
    cJSON_AddStringToObject(r, "version", after.version[idx]);
    cJSON_AddStringToObject(r, "health", after.health[idx]);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_reboot(client_t *c, int id, cJSON *args)
{
    (void)args;
    int fd = ctrl_open();
    if (fd < 0) {
        send_error(c, id, "internal", "control socket unavailable");
        return;
    }
    const char *body = "{\"v\":1,\"type\":\"Reboot\"}";
    if (ctrl_send(fd, body) == 0) {
        char *reply = NULL;
        (void)ctrl_recv(fd, &reply);   /* ack or EOF; the device is going down */
        free(reply);
    }
    close(fd);
    log_line("reboot requested");
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "reboot", "requested");
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static int
upload_end(cJSON *args, cJSON *resp)
{
    const char *id = jstr(args, "upload_id");
    if (!g_upload.active || !id || strcmp(id, g_upload.id) != 0)
        return -1;
    return upload_finish(resp);
}

/* ── operations ────────────────────────────────────────────────────── */

static void
op_hello(client_t *c, int id, cJSON *args)
{
    const char *token = jstr(args, "token");
    int proto = jint(args, "protocol", -1);

    if (c->authed) {
        send_error(c, id, "conflict", "hello already completed");
        return;
    }
    if (proto != 1) {
        send_error(c, id, "unsupported", "protocol must be 1");
        return;
    }
    if (!token_ok(token)) {
        c->auth_failures++;
        log_line("auth-fail peer=%d attempts=%d", c->fd, c->auth_failures);
        send_error(c, id, "unauthorized", "invalid token");
        if (c->auth_failures >= 3)
            c->close_after = 1;
        return;
    }
    c->authed = 1;
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "server", "playos-devd/0.1");
    cJSON_AddNumberToObject(r, "protocol", 1);
    cJSON *caps = cJSON_CreateArray();
    const char *names[] = {"doctor", "status", "push", "hotswap", "rollback",
                           "screenshot", "download", "logs", "restart", "bench",
                           "update", "reboot", "display", "display_set", "config",
                           "config_set", "games", "games_launch", "games_terminate",
                           "games_deploy", "slots", "slots_rollback", "input_attach",
                           "input_destroy", "input", "input_seq",
                           "crashes", "perf", "profile", "device_profile", "screen_stream",
                           "time", "time_sync", "time_set", "wifi"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        cJSON_AddItemToArray(caps, cJSON_CreateString(names[i]));
    cJSON_AddItemToObject(r, "capabilities", caps);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static const char *const k_device_capabilities[] = {
    "input.basic", "input.touch", "input.keyboard", "input.touchpad",
    "input.mouse", "display.info", "display.brightness",
    "display.panel_overdrive", "power.battery", "power.firmware_profile",
    "power.suspend_s0i3", "power.battery_limit", "power.tdp",
    "wireless.bluetooth", "system.overlay"
};

static void
op_device_profile(client_t *c, int id)
{
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON *caps = cJSON_CreateArray();
    cJSON *mism = cJSON_CreateArray();
    const char *profile_id = playos_device_profile_id();
    int schema = playos_device_profile_schema_version();

    cJSON_AddStringToObject(r, "id", profile_id);
    cJSON_AddStringToObject(r, "name", playos_device_profile_name());
    cJSON_AddNumberToObject(r, "schema_version", schema);
    cJSON_AddStringToObject(r, "hash", playos_device_profile_hash());
    cJSON_AddStringToObject(r, "profile_file",
                            "/usr/share/playos/device-profile.json");
    cJSON_AddBoolToObject(r, "valid", schema == 1);
    cJSON_AddNumberToObject(r, "display_width", playos_device_display_width());
    cJSON_AddNumberToObject(r, "display_height", playos_device_display_height());
    cJSON_AddNumberToObject(r, "display_refresh_rate",
                            playos_device_display_refresh_rate());

    for (size_t i = 0; i < sizeof(k_device_capabilities) /
                               sizeof(k_device_capabilities[0]); i++) {
        const char *cid = k_device_capabilities[i];
        int sup = playos_device_capability_supported(cid);
        int prb = playos_device_capability_probed(cid);
        int eff = playos_device_has_capability(cid);
        cJSON *co = cJSON_CreateObject();
        cJSON_AddStringToObject(co, "id", cid);
        cJSON_AddBoolToObject(co, "supported", sup);
        cJSON_AddBoolToObject(co, "probed", prb);
        cJSON_AddBoolToObject(co, "effective", eff);
        cJSON_AddItemToArray(caps, co);
        if (prb && !sup) {
            cJSON *m = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "id", cid);
            cJSON_AddStringToObject(m, "kind", "probe_without_profile");
            cJSON_AddItemToArray(mism, m);
        } else if (sup && !prb) {
            cJSON *m = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "id", cid);
            cJSON_AddStringToObject(m, "kind", "profile_without_probe");
            cJSON_AddItemToArray(mism, m);
        }
    }
    cJSON_AddItemToObject(r, "capabilities", caps);
    cJSON_AddItemToObject(r, "mismatches", mism);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_doctor(client_t *c, int id)
{
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON *checks = cJSON_CreateArray();
    char buf[8192], hash[65];
    int all_ok = 1;

    struct { const char *name; int ok; char detail[256]; } items[12];
    int n = 0;

    char ver[64] = "unknown", spec[64] = "unknown", shellv[64] = "unknown";
    read_key("/etc/playos/build-info", "PLAYOS_VERSION", ver, sizeof(ver));
    read_key("/etc/playos/build-info", "PLAYOS_SPEC_COMMIT", spec, sizeof(spec));
    read_key("/etc/playos/build-info", "PLAYOS_SHELL_COMMIT", shellv, sizeof(shellv));
    snprintf(items[n].detail, sizeof(items[n].detail),
             "PlayOS %s · spec %.12s · shell %.12s", ver, spec, shellv);
    items[n].name = "build_info"; items[n].ok = access("/etc/playos/build-info", R_OK) == 0; n++;

    FILE *f = fopen("/usr/bin/playos-shell", "rb");
    if (f) {
        sha256_ctx sc; unsigned char d[32]; char b[8192]; size_t k;
        sha256_init(&sc);
        while ((k = fread(b, 1, sizeof(b), f)) > 0) sha256_update(&sc, (unsigned char*)b, k);
        sha256_final(&sc, d); sha256_hex(d, 32, hash); fclose(f);
        snprintf(items[n].detail, sizeof(items[n].detail), "sha256=%.16s…", hash);
        items[n].name = "shell_hash"; items[n].ok = 1; n++;
    } else {
        items[n].name = "shell_hash"; items[n].ok = 0;
        snprintf(items[n].detail, sizeof(items[n].detail), "missing"); n++;
    }

    int binds = 0;
    if (read_file("/proc/self/mounts", buf, sizeof(buf)) == 0) {
        if (strstr(buf, "/usr/bin/playos-shell")) binds++;
        if (strstr(buf, "/usr/share/playos-shell/assets")) binds++;
    }
    /* A clean image has no binds; a hot-swapped one should have both. */
    items[n].name = "bind_mounts"; items[n].ok = (binds == 0 || binds == 2);
    snprintf(items[n].detail, sizeof(items[n].detail), "%d/2 mounted%s",
             binds, binds == 0 ? " (image shell)" : ""); n++;

    int icons = 0;
    DIR *d = opendir("/usr/share/playos-shell/assets/media_bar/icons");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
            if (e->d_name[0] != '.' && strstr(e->d_name, ".png")) icons++;
        closedir(d);
    }
    items[n].name = "assets"; items[n].ok = icons >= 4;
    snprintf(items[n].detail, sizeof(items[n].detail), "%d media_bar icons", icons); n++;

    items[n].name = "logs"; items[n].ok = access(DEVD_LOG_PATH, R_OK) == 0 ||
        access("/data/log/shell-stderr.log", R_OK) == 0;
    snprintf(items[n].detail, sizeof(items[n].detail), "%s",
             items[n].ok ? "shell/devd logs readable" : "logs unavailable"); n++;

    char ip[64] = "";
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) == 0) {
        for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
            if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET &&
                strcmp(p->ifa_name, "lo") != 0) {
                struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
                inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
                break;
            }
        }
        freeifaddrs(ifa);
    }
    items[n].name = "network"; items[n].ok = ip[0] != '\0';
    snprintf(items[n].detail, sizeof(items[n].detail), "%s", ip[0] ? ip : "no IPv4"); n++;

    struct statvfs sv;
    unsigned long free_mb = 0;
    if (statvfs("/data", &sv) == 0)
        free_mb = (unsigned long)((sv.f_bavail * sv.f_frsize) / (1024 * 1024));
    items[n].name = "data_space"; items[n].ok = free_mb > 16;
    snprintf(items[n].detail, sizeof(items[n].detail), "%lu MiB free", free_mb); n++;

    /* Sprint 21: local user profiles (default "Player 1", implicit guest). */
    {
        char pid[64], pname[128] = "", pcolor[32] = "";
        int is_guest;
        devd_active_profile_id(pid, sizeof(pid));
        is_guest = strcmp(pid, "guest") == 0;
        if (!is_guest)
            (void)devd_profile_lookup(pid, pname, sizeof(pname),
                                      pcolor, sizeof(pcolor));
        items[n].name = "profile";
        items[n].ok = access("/data/config/profiles.json", R_OK) == 0 &&
                      (is_guest || pname[0] || strcmp(pid, "default") == 0);
        snprintf(items[n].detail, sizeof(items[n].detail), "active %s (%s)%s",
                 is_guest ? "Guest" : (pname[0] ? pname : pid), pid,
                 access("/data/config/profiles.json", R_OK) == 0
                     ? "" : " · registry missing");
        n++;
    }

    /* Sprint 102: durable store quarantine visibility (never logs content). */
    {
        static const char *const stores[] = {
            "/data/config/settings.json",
            "/data/config/downloads.json",
            "/data/config/profiles.json",
            "/data/profiles/default/settings/settings.json",
        };
        int present = 0, bad = 0;
        char p2[300];
        for (size_t i = 0; i < sizeof(stores) / sizeof(stores[0]); i++) {
            if (access(stores[i], R_OK) == 0)
                present++;
            snprintf(p2, sizeof(p2), "%s.bad", stores[i]);
            if (access(p2, F_OK) == 0)
                bad++;
            snprintf(p2, sizeof(p2), "%s.bad.1", stores[i]);
            if (access(p2, F_OK) == 0)
                bad++;
        }
        items[n].name = "stores";
        items[n].ok = (bad == 0);
        snprintf(items[n].detail, sizeof(items[n].detail),
                 "%d store file(s), %d quarantined (.bad)%s",
                 present, bad, bad ? " — check store logs" : "");
        n++;
    }

    {
        const char *dpid = playos_device_profile_id();
        int dschema = playos_device_profile_schema_version();
        const char *dhash = playos_device_profile_hash();
        items[n].name = "device_profile";
        items[n].ok = (dschema == 1 && dhash[0] != '\0');
        snprintf(items[n].detail, sizeof(items[n].detail),
                 "id=%s schema=%d sha256=%.16s%s",
                 dpid, dschema, dhash,
                 items[n].ok ? "…" : " (generic fallback)");
        n++;
    }

    for (int i = 0; i < n; i++) {
        cJSON *chk = cJSON_CreateObject();
        cJSON_AddStringToObject(chk, "name", items[i].name);
        cJSON_AddBoolToObject(chk, "ok", items[i].ok);
        cJSON_AddStringToObject(chk, "detail", items[i].detail);
        cJSON_AddItemToArray(checks, chk);
        if (!items[i].ok) all_ok = 0;
    }
    cJSON_AddBoolToObject(r, "ok", all_ok);
    cJSON_AddItemToObject(r, "checks", checks);
    if (g_device_id[0])
        cJSON_AddStringToObject(r, "id", g_device_id);
    cJSON *doctor_caps = cJSON_CreateObject();
    caps_add(doctor_caps);
    cJSON_AddItemToObject(r, "caps", doctor_caps);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_status(client_t *c, int id)
{
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    char buf[8192], hash[65];

    cJSON *dev = cJSON_CreateObject();
    if (read_file("/sys/class/dmi/id/product_name", buf, sizeof(buf)) == 0) {
        buf[strcspn(buf, "\n")] = '\0';
        cJSON_AddStringToObject(dev, "model", buf);
    } else {
        cJSON_AddStringToObject(dev, "model", "unknown");
    }
    if (read_file("/proc/sys/kernel/osrelease", buf, sizeof(buf)) == 0) {
        buf[strcspn(buf, "\n")] = '\0';
        cJSON_AddStringToObject(dev, "kernel", buf);
    }
    char ver[64] = "unknown";
    read_key("/etc/playos/build-info", "PLAYOS_VERSION", ver, sizeof(ver));
    cJSON_AddStringToObject(dev, "os_version", ver);
    cJSON_AddStringToObject(dev, "architecture", devd_device_arch());
    cJSON_AddNumberToObject(dev, "api_version", PLAYOS_API_VERSION);
    cJSON_AddItemToObject(r, "device", dev);
    if (g_device_id[0])
        cJSON_AddStringToObject(r, "id", g_device_id);
    cJSON *status_caps = cJSON_CreateObject();
    caps_add(status_caps);
    cJSON_AddItemToObject(r, "caps", status_caps);

    {
        char pid[64], pname[128] = "", pcolor[32] = "";
        int is_guest;
        devd_active_profile_id(pid, sizeof(pid));
        is_guest = strcmp(pid, "guest") == 0;
        if (!is_guest)
            (void)devd_profile_lookup(pid, pname, sizeof(pname),
                                      pcolor, sizeof(pcolor));
        cJSON *prof = cJSON_CreateObject();
        cJSON_AddStringToObject(prof, "id", pid);
        cJSON_AddStringToObject(prof, "name",
                                is_guest ? "Guest"
                                         : (pname[0] ? pname : pid));
        cJSON_AddStringToObject(prof, "color",
                                is_guest ? "slate"
                                         : (pcolor[0] ? pcolor : "blue"));
        cJSON_AddBoolToObject(prof, "guest", is_guest);
        cJSON_AddItemToObject(r, "profile", prof);
    }

    if (read_file("/proc/sys/kernel/random/boot_id", buf, sizeof(buf)) == 0) {
        buf[strcspn(buf, "\n")] = '\0';
        cJSON_AddStringToObject(r, "boot_id", buf);
    }
    if (read_file("/proc/uptime", buf, sizeof(buf)) == 0)
        cJSON_AddNumberToObject(r, "uptime_s", atof(buf));
    else
        cJSON_AddNumberToObject(r, "uptime_s", 0);

    FILE *f = fopen("/usr/bin/playos-shell", "rb");
    if (f) {
        sha256_ctx sc; unsigned char d[32]; char b[8192]; size_t k;
        sha256_init(&sc);
        while ((k = fread(b, 1, sizeof(b), f)) > 0) sha256_update(&sc, (unsigned char*)b, k);
        sha256_final(&sc, d); sha256_hex(d, 32, hash); fclose(f);
        cJSON_AddStringToObject(r, "shell_sha256", hash);
    }
    cJSON *bi = cJSON_CreateObject();
    char spec[64] = "unknown", shellv[64] = "unknown";
    read_key("/etc/playos/build-info", "PLAYOS_SPEC_COMMIT", spec, sizeof(spec));
    read_key("/etc/playos/build-info", "PLAYOS_SHELL_COMMIT", shellv, sizeof(shellv));
    if (access("/etc/playos/build-info", R_OK) == 0) {
        cJSON_AddStringToObject(bi, "spec", spec);
        cJSON_AddStringToObject(bi, "shell", shellv);
        cJSON_AddItemToObject(r, "build_info", bi);
    } else {
        cJSON_Delete(bi);
        cJSON_AddNullToObject(r, "build_info");
    }

    cJSON *svc = cJSON_CreateArray();
    const char *names[] = {"playos-shell", "playos-compositor", "playos-overlay"};
    for (int i = 0; i < 3; i++) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "name", names[i] + 7);
        cJSON_AddNumberToObject(s, "pid", (double)find_process(names[i]));
        cJSON_AddItemToArray(svc, s);
    }
    cJSON_AddItemToObject(r, "services", svc);

    cJSON *mnts = cJSON_CreateArray();
    if (read_file("/proc/self/mounts", buf, sizeof(buf)) == 0) {
        const char *paths[] = {"/usr/bin/playos-shell", "/usr/share/playos-shell/assets"};
        for (int i = 0; i < 2; i++) {
            if (strstr(buf, paths[i])) {
                cJSON *m = cJSON_CreateObject();
                cJSON_AddStringToObject(m, "path", paths[i]);
                cJSON_AddBoolToObject(m, "bind", 1);
                cJSON_AddItemToArray(mnts, m);
            }
        }
    }
    cJSON_AddItemToObject(r, "mounts", mnts);

    cJSON *net = cJSON_CreateArray();
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) == 0) {
        for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET ||
                strcmp(p->ifa_name, "lo") == 0)
                continue;
            struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
            char ip[64];
            inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
            cJSON *n = cJSON_CreateObject();
            cJSON_AddStringToObject(n, "ifname", p->ifa_name);
            cJSON_AddStringToObject(n, "ipv4", ip);
            cJSON_AddItemToArray(net, n);
        }
        freeifaddrs(ifa);
    }
    cJSON_AddItemToObject(r, "network", net);

    struct statvfs sv;
    unsigned long free_mb = 0;
    if (statvfs("/data", &sv) == 0)
        free_mb = (unsigned long)((sv.f_bavail * sv.f_frsize) / (1024 * 1024));
    cJSON_AddNumberToObject(r, "data_free_mb", free_mb);

    /* Sprint 46 / ADR-0016: is this install managed by the boot manager, and
     * which update format does init accept? */
    int boot_slots = access("/EFI/playos/manager", F_OK) == 0 &&
                     access("/EFI/EFI/playos/boot-a.efi", F_OK) == 0;
    cJSON_AddBoolToObject(r, "boot_slots", boot_slots);
    cJSON_AddNumberToObject(r, "update_boot", boot_slots ? 2 : 0);

    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_push(client_t *c, int id, const char *sub, cJSON *args)
{
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    int rc;

    int begin_raw = 0;
    if (strcmp(sub, "push_begin") == 0) {
        const char *enc = jstr(args, "encoding");
        begin_raw = enc && strcmp(enc, "raw") == 0;
        rc = upload_begin(args, r);
        if (rc == 0) {
            g_upload.owner_fd = c->fd;
            if (begin_raw) {
                cJSON_AddBoolToObject(r, "raw", 1);
                cJSON_AddNumberToObject(r, "max_raw_chunk", DEVD_MAX_RAW);
            }
        }
    }
    else if (strcmp(sub, "push_chunk") == 0)
        rc = upload_chunk(args, r);
    else if (strcmp(sub, "push_end") == 0)
        rc = upload_end(args, r);
    else
        rc = -5;

    if (rc == 0) {
        cJSON_AddItemToObject(o, "result", r);
        send_json(c, o);
        if (begin_raw)
            c->raw_upload = 1;
    } else {
        cJSON_Delete(r);
        cJSON_Delete(o);
        if (rc == -2) send_error(c, id, "busy", "upload/operation busy");
        else if (rc == -3) send_error(c, id, "verify_failed", "sha256/size mismatch");
        else if (rc == -4) send_error(c, id, "denied", "unsafe archive");
        else if (rc == -5) send_error(c, id, "unsupported", "unknown push op");
        else send_error(c, id, "bad_request", "invalid upload arguments");
    }
}

static int
copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    int out;
    char buf[8192];
    ssize_t n;
    if (in < 0)
        return -1;
    out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) { close(in); return -1; }
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        if (write_all(out, buf, (size_t)n) != 0) {
            close(in); close(out); return -1;
        }
    }
    close(in);
    if (fsync(out) != 0) { close(out); return -1; }
    close(out);
    return n < 0 ? -1 : 0;
}

static int
file_sha256(const char *path, char out[65])
{
    FILE *f = fopen(path, "rb");
    sha256_ctx sc;
    unsigned char d[32];
    char b[8192];
    size_t k;
    if (!f)
        return -1;
    sha256_init(&sc);
    while ((k = fread(b, 1, sizeof(b), f)) > 0)
        sha256_update(&sc, (unsigned char *)b, k);
    sha256_final(&sc, d);
    sha256_hex(d, 32, out);
    fclose(f);
    return 0;
}

struct hotswap_service {
    const char *name;
    const char *target;
    const char *staging;   /* directory */
    const char *proc;
    int has_assets;
};

static const struct hotswap_service k_services[] = {
    { "shell",      "/usr/bin/playos-shell",      "/data/shell-hotswap",      "playos-shell",      1 },
    { "compositor", "/usr/bin/playos-compositor", "/data/compositor-hotswap", "playos-compositor", 0 },
    { "overlay",    "/usr/bin/playos-overlay",    "/data/overlay-hotswap",    "playos-overlay",    0 },
};

static const struct hotswap_service *
hotswap_service_lookup(const char *name)
{
    if (!name)
        name = "shell";
    for (size_t i = 0; i < sizeof(k_services) / sizeof(k_services[0]); i++)
        if (strcmp(name, k_services[i].name) == 0)
            return &k_services[i];
    return NULL;
}

static pid_t
restart_proc(const char *comm)
{
    pid_t old = find_process(comm);
    if (old <= 0)
        return 0;
    kill(old, SIGTERM);
    return wait_new_process(comm, old, 5000);
}

static void
restart_wayland_clients(pid_t *shell_pid, pid_t *overlay_pid)
{
    if (shell_pid)
        *shell_pid = restart_proc("playos-shell");
    if (overlay_pid)
        *overlay_pid = restart_proc("playos-overlay");
}

static void
op_hotswap(client_t *c, int id, cJSON *args)
{
    const char *service = jstr(args, "service");
    const char *binary = jstr(args, "binary");
    const char *assets = jstr(args, "assets");
    int restart = jbool(args, "restart", 1);
    const struct hotswap_service *svc = hotswap_service_lookup(service);
    if (!svc) {
        send_error(c, id, "bad_request", "unknown service");
        return;
    }
    if (svc->has_assets == 0)
        assets = NULL;

    char bpath[PATH_MAX], apath[PATH_MAX], hash[65];
    char srcbin[PATH_MAX], tmpbin[PATH_MAX];
    const char *base = strrchr(svc->target, '/');
    base = base ? base + 1 : svc->target;

    if (!binary || devd_path_join("/data/devd", binary, srcbin, sizeof(srcbin)) != 0 ||
        file_sha256(srcbin, hash) != 0) {
        send_error(c, id, "not_found", "binary upload not found");
        return;
    }
    if (mkdir_p(svc->staging) != 0 ||
        snprintf(bpath, sizeof(bpath), "%s/%s", svc->staging, base) >= (int)sizeof(bpath) ||
        snprintf(tmpbin, sizeof(tmpbin), "%s/%s.tmp", svc->staging, base) >= (int)sizeof(tmpbin)) {
        send_error(c, id, "internal", "hotswap staging failed");
        return;
    }
    if (copy_file(srcbin, tmpbin) != 0 || rename(tmpbin, bpath) != 0) {
        unlink(tmpbin);
        send_error(c, id, "internal", "cannot stage binary");
        return;
    }

    if (assets) {
        if (devd_path_join("/data/devd", assets, apath, sizeof(apath)) != 0) {
            send_error(c, id, "not_found", "assets upload not found");
            return;
        }
    }

    umount2(svc->target, MNT_DETACH);
    if (assets)
        umount2("/usr/share/playos-shell/assets", MNT_DETACH);

    if (mount(bpath, svc->target, NULL, MS_BIND, NULL) != 0) {
        send_error(c, id, "internal", "bind mount binary failed");
        return;
    }
    if (assets &&
        mount(apath, "/usr/share/playos-shell/assets", NULL, MS_BIND, NULL) != 0) {
        umount2(svc->target, MNT_DETACH);
        send_error(c, id, "internal", "bind mount assets failed");
        return;
    }

    pid_t old_pid = find_process(svc->proc);
    pid_t new_pid = old_pid;
    pid_t shell_pid = 0, overlay_pid = 0;
    if (restart && old_pid > 0) {
        kill(old_pid, SIGTERM);
        new_pid = wait_new_process(svc->proc, old_pid, 5000);
    }
    if (restart && strcmp(svc->name, "compositor") == 0)
        restart_wayland_clients(&shell_pid, &overlay_pid);

    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "service", svc->name);
    cJSON_AddNumberToObject(r, "old_pid", (double)old_pid);
    cJSON_AddNumberToObject(r, "new_pid", (double)new_pid);
    cJSON_AddBoolToObject(r, "restarted", restart && new_pid > 0 && new_pid != old_pid);
    cJSON_AddStringToObject(r, "binary_sha256", hash);
    if (shell_pid)
        cJSON_AddNumberToObject(r, "shell_pid", (double)shell_pid);
    if (overlay_pid)
        cJSON_AddNumberToObject(r, "overlay_pid", (double)overlay_pid);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
    log_line("hotswap service=%s binary=%s old=%d new=%d", svc->name, hash,
             (int)old_pid, (int)new_pid);
}

static void
op_rollback(client_t *c, int id, cJSON *args)
{
    const char *service = jstr(args, "service");
    int restart = jbool(args, "restart", 1);
    const struct hotswap_service *svc = hotswap_service_lookup(service);
    if (!svc) {
        send_error(c, id, "bad_request", "unknown service");
        return;
    }

    umount2(svc->target, MNT_DETACH);
    if (svc->has_assets)
        umount2("/usr/share/playos-shell/assets", MNT_DETACH);

    pid_t pid = find_process(svc->proc);
    pid_t new_pid = pid;
    pid_t shell_pid = 0, overlay_pid = 0;
    if (restart && pid > 0) {
        kill(pid, SIGTERM);
        new_pid = wait_new_process(svc->proc, pid, 5000);
    }
    if (restart && strcmp(svc->name, "compositor") == 0)
        restart_wayland_clients(&shell_pid, &overlay_pid);

    char hash[65] = "";
    file_sha256(svc->target, hash);
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "service", svc->name);
    cJSON_AddNumberToObject(r, "pid", (double)new_pid);
    cJSON_AddStringToObject(r, "sha256", hash);
    if (strcmp(svc->name, "shell") == 0)
        cJSON_AddStringToObject(r, "shell_sha256", hash);
    if (shell_pid)
        cJSON_AddNumberToObject(r, "shell_pid", (double)shell_pid);
    if (overlay_pid)
        cJSON_AddNumberToObject(r, "overlay_pid", (double)overlay_pid);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}


static void
op_restart(client_t *c, int id, cJSON *args)
{
    const char *service = jstr(args, "service");
    const char *comm;
    if (!service || (strcmp(service, "shell") != 0 && strcmp(service, "overlay") != 0)) {
        send_error(c, id, "bad_request", "service must be shell or overlay");
        return;
    }
    comm = strcmp(service, "shell") == 0 ? "playos-shell" : "playos-overlay";
    pid_t old = find_process(comm);
    if (old <= 0) {
        send_error(c, id, "not_found", "service not running");
        return;
    }
    kill(old, SIGTERM);
    pid_t new_pid = wait_new_process(comm, old, 5000);
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "service", service);
    cJSON_AddNumberToObject(r, "old_pid", (double)old);
    cJSON_AddNumberToObject(r, "new_pid", (double)new_pid);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

/* ── screenshot / download ─────────────────────────────────────────── */

static int
devd_profile_id_valid(const char *id)
{
    size_t len;
    if (!id || !id[0])
        return 0;
    len = strlen(id);
    if (len > 32)
        return 0;
    if (!((id[0] >= 'a' && id[0] <= 'z') ||
          (id[0] >= '0' && id[0] <= '9')))
        return 0;
    for (size_t i = 1; i < len; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static void
devd_active_profile_id(char *out, size_t outsz)
{
    FILE *f;
    char buf[8192];
    size_t n;
    const char *p;

    snprintf(out, outsz, "default");
    f = fopen("/data/config/profiles.json", "rb");
    if (!f)
        return;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    p = strstr(buf, "\"active\":\"");
    if (p) {
        char id[64];
        size_t o = 0;
        p += strlen("\"active\":\"");
        while (*p && *p != '"' && o + 1 < sizeof(id))
            id[o++] = *p++;
        id[o] = '\0';
        if (*p == '"' && devd_profile_id_valid(id))
            snprintf(out, outsz, "%s", id);
    }
}

static int
devd_json_str_field(const char *json, const char *key, char *out, size_t outsz)
{
    char pat[64];
    const char *p;
    size_t o = 0;

    if (!json || !key || !out || outsz == 0)
        return -1;
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    p = strstr(json, pat);
    if (!p)
        return -1;
    p += strlen(pat);
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
        }
        if (o + 1 < outsz)
            out[o++] = c;
    }
    if (*p != '"')
        return -1;
    out[o] = '\0';
    return 0;
}

static int
devd_profile_lookup(const char *id, char *name, size_t namesz,
                    char *color, size_t colorsz)
{
    FILE *f;
    char buf[16384];
    size_t n;
    char needle[128];
    const char *p, *end;
    char seg[512];
    size_t seglen;

    if (!id || !id[0] || strcmp(id, "guest") == 0)
        return -1;
    f = fopen("/data/config/profiles.json", "rb");
    if (!f)
        return -1;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    snprintf(needle, sizeof(needle), "\"id\":\"%s\"", id);
    p = strstr(buf, needle);
    if (!p)
        return -1;
    end = strchr(p, '}');
    seglen = end ? (size_t)(end - p) : strlen(p);
    if (seglen >= sizeof(seg))
        seglen = sizeof(seg) - 1;
    memcpy(seg, p, seglen);
    seg[seglen] = '\0';
    if (name && namesz)
        (void)devd_json_str_field(seg, "name", name, namesz);
    if (color && colorsz)
        (void)devd_json_str_field(seg, "color", color, colorsz);
    return 0;
}

static void
devd_scan_shot_dir(const char *dir, char *best_full, size_t fullsz,
                   char *best_name, size_t namesz, time_t *best_mtime)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        char p[512];
        struct stat st;
        if (strncmp(e->d_name, "playos-", 7) != 0 ||
            strstr(e->d_name, ".png") == NULL)
            continue;
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        if (stat(p, &st) == 0 && (!best_mtime || st.st_mtime >= *best_mtime)) {
            if (best_mtime) *best_mtime = st.st_mtime;
            if (best_full) snprintf(best_full, fullsz, "%s", p);
            if (best_name) snprintf(best_name, namesz, "%s", e->d_name);
        }
    }
    closedir(d);
}

static int
devd_newest_screenshot(char *full, size_t fullsz, char *name, size_t namesz,
                       time_t *mtime)
{
    time_t best = 0;
    char best_full[512] = "", best_name[256] = "";
    char active[64], dir[512];
    DIR *pd;

    devd_scan_shot_dir("/data/screenshots", best_full, sizeof(best_full),
                       best_name, sizeof(best_name), &best);
    devd_active_profile_id(active, sizeof(active));
    snprintf(dir, sizeof(dir), "/data/profiles/%s/screenshots", active);
    devd_scan_shot_dir(dir, best_full, sizeof(best_full), best_name,
                       sizeof(best_name), &best);
    pd = opendir("/data/profiles");
    if (pd) {
        struct dirent *e;
        while ((e = readdir(pd)) != NULL) {
            if (e->d_name[0] == '.' || !devd_profile_id_valid(e->d_name))
                continue;
            snprintf(dir, sizeof(dir), "/data/profiles/%s/screenshots",
                     e->d_name);
            devd_scan_shot_dir(dir, best_full, sizeof(best_full), best_name,
                               sizeof(best_name), &best);
        }
        closedir(pd);
    }
    if (!best_name[0])
        return -1;
    if (full) snprintf(full, fullsz, "%s", best_full);
    if (name) snprintf(name, namesz, "%s", best_name);
    if (mtime) *mtime = best;
    return 0;
}

static int
devd_find_screenshot(const char *name, char *full, size_t fullsz)
{
    char active[64], dir[512];
    DIR *pd;

    if (!name || !name[0] || strchr(name, '/') || strstr(name, ".."))
        return -1;
    snprintf(dir, sizeof(dir), "/data/screenshots/%s", name);
    if (access(dir, F_OK) == 0) {
        snprintf(full, fullsz, "%s", dir);
        return 0;
    }
    devd_active_profile_id(active, sizeof(active));
    snprintf(dir, sizeof(dir), "/data/profiles/%s/screenshots/%s", active,
             name);
    if (access(dir, F_OK) == 0) {
        snprintf(full, fullsz, "%s", dir);
        return 0;
    }
    pd = opendir("/data/profiles");
    if (pd) {
        struct dirent *e;
        while ((e = readdir(pd)) != NULL) {
            if (e->d_name[0] == '.' || !devd_profile_id_valid(e->d_name))
                continue;
            snprintf(dir, sizeof(dir), "/data/profiles/%s/screenshots/%s",
                     e->d_name, name);
            if (access(dir, F_OK) == 0) {
                snprintf(full, fullsz, "%s", dir);
                closedir(pd);
                return 0;
            }
        }
        closedir(pd);
    }
    return -1;
}

static int
screenshot_one(int timeout, char *rel, size_t relsz, char *hash, size_t hashsz,
               int *out_w, int *out_h, long *out_size)
{
    char before_full[512] = "", after_full[512] = "", after_name[256] = "";
    time_t before_mtime = 0;
    pid_t pid = find_process("playos-shell");
    if (pid <= 0)
        return -1;

    devd_newest_screenshot(before_full, sizeof(before_full), NULL, 0,
                           &before_mtime);
    kill(pid, SIGUSR1);
    int waited = 0;
    while (waited < timeout) {
        time_t mt = 0;
        if (devd_newest_screenshot(after_full, sizeof(after_full),
                                   after_name, sizeof(after_name), &mt) == 0 &&
            (before_full[0] == '\0' || strcmp(after_full, before_full) != 0 ||
             mt > before_mtime)) {
            file_sha256(after_full, hash);

            struct stat st;
            int w = 0, h = 0;
            FILE *f = fopen(after_full, "rb");
            unsigned char ihdr[24];
            if (f) {
                if (fread(ihdr, 1, sizeof(ihdr), f) == sizeof(ihdr)) {
                    w = (ihdr[16] << 24) | (ihdr[17] << 16) | (ihdr[18] << 8) | ihdr[19];
                    h = (ihdr[20] << 24) | (ihdr[21] << 16) | (ihdr[22] << 8) | ihdr[23];
                }
                fclose(f);
            }
            if (stat(after_full, &st) != 0)
                return -1;
            snprintf(rel, relsz, "screenshots/%s", after_name);
            *out_w = w;
            *out_h = h;
            *out_size = (long)st.st_size;
            return 0;
        }
        usleep(100 * 1000);
        waited += 100;
    }
    return -1;
}

static void
op_screenshot(client_t *c, int id, cJSON *args)
{
    int timeout = jint(args, "timeout_ms", 3000);
    int burst = jint(args, "burst", 1);
    int interval = jint(args, "interval_ms", 0);
    if (burst < 1) burst = 1;
    if (burst > 20) burst = 20;
    if (interval < 0) interval = 0;
    if (interval > 5000) interval = 5000;

    cJSON *shots = cJSON_CreateArray();
    char rel_first[300] = "", hash_first[65] = "";
    int w_first = 0, h_first = 0;
    long size_first = 0;

    for (int i = 0; i < burst; i++) {
        char rel[300], hash[65] = "";
        int w = 0, h = 0;
        long size = 0;
        if (screenshot_one(timeout, rel, sizeof(rel), hash, sizeof(hash),
                           &w, &h, &size) != 0) {
            cJSON_Delete(shots);
            send_error(c, id, "internal", "screenshot timeout");
            return;
        }
        cJSON *shot = cJSON_CreateObject();
        cJSON_AddStringToObject(shot, "path", rel);
        cJSON_AddNumberToObject(shot, "size", (double)size);
        cJSON_AddNumberToObject(shot, "width", w);
        cJSON_AddNumberToObject(shot, "height", h);
        cJSON_AddStringToObject(shot, "sha256", hash);
        cJSON_AddItemToArray(shots, shot);
        if (i == 0) {
            snprintf(rel_first, sizeof(rel_first), "%s", rel);
            snprintf(hash_first, sizeof(hash_first), "%s", hash);
            w_first = w; h_first = h; size_first = size;
        }
        if (i + 1 < burst && interval > 0)
            usleep((useconds_t)interval * 1000);
    }

    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    if (burst == 1) {
        cJSON_AddStringToObject(r, "path", rel_first);
        cJSON_AddNumberToObject(r, "size", (double)size_first);
        cJSON_AddNumberToObject(r, "width", w_first);
        cJSON_AddNumberToObject(r, "height", h_first);
        cJSON_AddStringToObject(r, "sha256", hash_first);
    }
    cJSON_AddItemToObject(r, "shots", shots);
    cJSON_AddNumberToObject(r, "burst", burst);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_download(client_t *c, int id, cJSON *args)
{
    const char *path = jstr(args, "path");
    int offset = jint(args, "offset", 0);
    int length = jint(args, "length", 65536);
    char full[PATH_MAX];
    int ok = 0;

    if (!path || offset < 0 || length < 0 || length > 65536) {
        send_error(c, id, "bad_request", "invalid download request");
        return;
    }
    if (strncmp(path, "screenshots/", 12) == 0) {
        if (devd_find_screenshot(path + 12, full, sizeof(full)) == 0)
            ok = 1;
        else if (!strchr(path + 12, '/'))
            ok = 1; /* allowlist ok; missing file reports not_found below */
    }
    if (!ok && strncmp(path, "log/", 4) == 0)
        ok = devd_path_join("/data/log", path + 4, full, sizeof(full)) == 0;
    if (!ok && strncmp(path, "devd/", 5) == 0)
        ok = devd_path_join("/data/devd", path + 5, full, sizeof(full)) == 0;
    if (!ok && strncmp(path, "reports/", 8) == 0) {
        if (devd_path_join(DEVD_REPORTS, path + 8, full, sizeof(full)) != 0) {
            send_error(c, id, "not_found", "report not found");
            return;
        }
        ok = 1;
    }
    if (!ok && strncmp(path, "screenshots/", 12) != 0) {
        send_error(c, id, "denied", "path outside allowlist");
        return;
    }
    int fd = open(full, O_RDONLY);
    if (fd < 0) {
        send_error(c, id, "not_found", "file not found");
        return;
    }
    struct stat st;
    fstat(fd, &st);
    if (offset >= st.st_size) {
        close(fd);
        send_error(c, id, "bad_request", "offset past end");
        return;
    }
    if (offset + length > st.st_size)
        length = (int)(st.st_size - offset);
    unsigned char buf[65536];
    ssize_t n = pread(fd, buf, (size_t)length, offset);
    close(fd);
    if (n < 0) {
        send_error(c, id, "internal", "read failed");
        return;
    }
    char *b64 = devd_base64_encode(buf, (size_t)n);
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "data", b64 ? b64 : "");
    cJSON_AddBoolToObject(r, "eof", offset + n >= st.st_size);
    cJSON_AddItemToObject(o, "result", r);
    free(b64);
    send_json(c, o);
}

/* ── logs ──────────────────────────────────────────────────────────── */

static const char *
log_path_for(const char *source)
{
    if (!source) return NULL;
    if (strcmp(source, "shell") == 0) return "/data/log/shell-stderr.log";
    if (strcmp(source, "compositor") == 0) return "/data/log/compositor-stderr.log";
    if (strcmp(source, "init") == 0) return "/data/log/init.log";
    if (strcmp(source, "devd") == 0) return DEVD_LOG_PATH;
    if (strcmp(source, "boot") == 0) return "/data/log/boot-marks.log";
    return NULL;
}

static int
log_line_matches(const client_t *c, const char *line)
{
    if (c->stream_grep[0] && !strstr(line, c->stream_grep))
        return 0;
    if (c->stream_level[0]) {
        char tag[16];
        snprintf(tag, sizeof(tag), "[%s]", c->stream_level);
        if (!strstr(line, tag))
            return 0;
    }
    return 1;
}

static const char *const k_boot_markers[] = {
    "entering main loop",
    "ready, socket=",
    "IPC server listening",
};

static off_t
since_boot_offset(const char *path, off_t size)
{
    if (size <= 0)
        return 0;
    off_t window = size > 262144 ? 262144 : size;
    FILE *f = fopen(path, "rb");
    if (!f)
        return size - window;
    if (fseek(f, size - window, SEEK_SET) != 0) {
        fclose(f);
        return size - window;
    }
    char *data = malloc((size_t)window + 1);
    if (!data) {
        fclose(f);
        return size - window;
    }
    size_t n = fread(data, 1, (size_t)window, f);
    fclose(f);
    data[n] = '\0';

    char *last = NULL;
    for (size_t i = 0; i < sizeof(k_boot_markers) / sizeof(k_boot_markers[0]); i++) {
        char *p = data;
        while ((p = strstr(p, k_boot_markers[i])) != NULL) {
            if (!last || p > last)
                last = p;
            p++;
        }
    }
    off_t base = size - window;
    off_t off = base;
    if (last) {
        char *nl = strchr(last, '\n');
        off = base + (nl ? (off_t)(nl + 1 - data) : (off_t)(last - data));
    }
    free(data);
    return off;
}

static void
op_logs(client_t *c, int id, cJSON *args)
{
    const char *source = jstr(args, "source");
    const char *mode = jstr(args, "mode");
    int lines = jint(args, "lines", 50);
    char game_path[512];
    const char *path = NULL;

    if (source && strcmp(source, "game") == 0) {
        const char *gid = jstr(args, "game_id");
        if (!devd_game_id_valid(gid)) {
            send_error(c, id, "bad_request", "invalid game id");
            return;
        }
        snprintf(game_path, sizeof(game_path), "/data/log/game-%s-stderr.log", gid);
        path = game_path;
    } else {
        path = log_path_for(source);
    }

    if (!path) {
        send_error(c, id, "bad_request", "unknown log source");
        return;
    }
    if (lines < 0) lines = 0;
    if (lines > 1000) lines = 1000;

    const char *grep = jstr(args, "grep");
    const char *level = jstr(args, "level");
    int since_boot = jbool(args, "since_boot", 0);
    snprintf(c->stream_grep, sizeof(c->stream_grep), "%s", grep ? grep : "");
    c->stream_level[0] = '\0';
    if (level) {
        size_t j = 0;
        for (const char *p = level; *p && j + 1 < sizeof(c->stream_level); p++)
            c->stream_level[j++] = (char)toupper((unsigned char)*p);
        c->stream_level[j] = '\0';
    }
    c->stream_since_boot = since_boot;

    if (mode && strcmp(mode, "follow") == 0) {
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            send_error(c, id, "not_found", "log not found");
            return;
        }
        off_t off = lseek(fd, 0, SEEK_END);
        if (since_boot)
            off = since_boot_offset(path, off);
        snprintf(c->stream_id, sizeof(c->stream_id), "l-%u", ++g_stream_seq);
        snprintf(c->stream_path, sizeof(c->stream_path), "%s", path);
        c->stream_fd = fd;
        c->stream_off = off;
        c->stream_partial_len = 0;
        c->keepalive_at = (double)time(NULL) + 15.0;
        cJSON *o = response(id);
        cJSON *r = cJSON_CreateObject();
        cJSON_AddStringToObject(r, "stream_id", c->stream_id);
        cJSON_AddItemToObject(o, "result", r);
        send_json(c, o);
        return;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        send_error(c, id, "not_found", "log not found");
        return;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long start = size > 262144 ? size - 262144 : 0;
    fseek(f, start, SEEK_SET);
    char *data = malloc((size_t)(size - start) + 1);
    size_t got = data ? fread(data, 1, (size_t)(size - start), f) : 0;
    fclose(f);
    if (data) data[got] = '\0';

    char *boot_start = data;
    if (since_boot && data) {
        char *last = NULL;
        for (size_t i = 0; i < sizeof(k_boot_markers) / sizeof(k_boot_markers[0]); i++) {
            char *q = data;
            while ((q = strstr(q, k_boot_markers[i])) != NULL) {
                if (!last || q > last)
                    last = q;
                q++;
            }
        }
        if (last) {
            char *nl = strchr(last, '\n');
            boot_start = nl ? nl + 1 : last;
        }
    }

    char *lines_arr[1024];
    int total = 0;
    char *p = boot_start;
    while (p && *p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        if (*p && log_line_matches(c, p)) {
            lines_arr[total % 1024] = p;
            total++;
        }
        if (!nl) break;
        p = nl + 1;
    }
    int count = total > 1024 ? 1024 : total;
    int want = lines < count ? lines : count;
    int start_idx = (total - want) % 1024;
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < want; i++)
        cJSON_AddItemToArray(arr,
            cJSON_CreateString(lines_arr[(start_idx + i) % 1024]));
    cJSON_AddItemToObject(r, "lines", arr);
    cJSON_AddNullToObject(r, "stream_id");
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
    free(data);
}

static void
stream_stop(client_t *c)
{
    if (c->stream_fd >= 0)
        close(c->stream_fd);
    c->stream_fd = -1;
    c->stream_id[0] = '\0';
    c->stream_partial_len = 0;
    c->stream_screen = 0;
    c->screen_fps = 0;
    c->screen_until = 0;
    c->screen_next = 0;
    c->screen_frames = 0;
    c->screen_dropped = 0;
}

static void
op_logs_stop(client_t *c, int id, cJSON *args)
{
    const char *sid = jstr(args, "stream_id");
    if (sid && c->stream_id[0] && strcmp(sid, c->stream_id) != 0) {
        send_error(c, id, "not_found", "unknown stream");
        return;
    }
    stream_stop(c);
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "stopped", 1);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
stream_pump(client_t *c)
{
    char buf[4096];
    if (c->stream_fd < 0)
        return;
    for (;;) {
        ssize_t n = read(c->stream_fd, buf, sizeof(buf));
        if (n <= 0)
            break;
        for (ssize_t i = 0; i < n; i++) {
            char ch = buf[i];
            if (ch == '\n') {
                if (log_line_matches(c, c->stream_partial)) {
                    cJSON *ev = cJSON_CreateObject();
                    cJSON *d = cJSON_CreateObject();
                    cJSON_AddNumberToObject(ev, "v", 1);
                    cJSON_AddStringToObject(ev, "event", "log");
                    cJSON_AddStringToObject(d, "stream_id", c->stream_id);
                    cJSON_AddStringToObject(d, "line", c->stream_partial);
                    cJSON_AddItemToObject(ev, "data", d);
                    send_json(c, ev);
                }
                c->stream_partial_len = 0;
            } else if (c->stream_partial_len + 1 < sizeof(c->stream_partial)) {
                c->stream_partial[c->stream_partial_len++] = ch;
                c->stream_partial[c->stream_partial_len] = '\0';
            }
        }
    }
    double now = (double)time(NULL);
    if (now >= c->keepalive_at) {
        cJSON *ev = cJSON_CreateObject();
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(ev, "v", 1);
        cJSON_AddStringToObject(ev, "event", "keepalive");
        cJSON_AddStringToObject(d, "stream_id", c->stream_id);
        cJSON_AddItemToObject(ev, "data", d);
        send_json(c, ev);
        c->keepalive_at = now + 15.0;
    }
}

static void
op_bench(client_t *c, int id, cJSON *args)
{
    int duration = jint(args, "duration_ms", 1000);
    if (duration < 100 || duration > 300000)
        duration = 1000;
    const char *target_in = jstr(args, "target");
    if (!target_in || !target_in[0])
        target_in = "shell";
    char target[160];
    snprintf(target, sizeof(target), "%s", target_in);

    char primary[512] = "", fallback[512] = "";
    const char *p_origin = NULL, *p_role = NULL;
    const char *f_origin = NULL, *f_role = NULL;
    int p_allow = 0, f_allow = 0;
    char gid[128] = "";
    pid_t pid = 0;

    if (strcmp(target, "shell") == 0) {
        snprintf(primary, sizeof(primary), "/data/log/shell-stderr.log");
        p_origin = "shell"; p_role = "shell"; p_allow = 1;
        pid = find_process("playos-shell");
    } else if (strcmp(target, "compositor") == 0) {
        snprintf(primary, sizeof(primary), "/data/log/compositor-stderr.log");
        p_origin = "compositor"; p_role = "shell"; p_allow = 1;
        pid = find_process("playos-compositor");
    } else if (strcmp(target, "overlay") == 0) {
        snprintf(primary, sizeof(primary), "/data/log/compositor-stderr.log");
        p_origin = "compositor"; p_role = "overlay"; p_allow = 0;
        pid = find_process("playos-overlay");
    } else if (strcmp(target, "game") == 0 ||
               strncmp(target, "game:", 5) == 0) {
        if (strncmp(target, "game:", 5) == 0) {
            snprintf(gid, sizeof(gid), "%s", target + 5);
            if (!devd_game_id_valid(gid)) {
                send_error(c, id, "bad_request", "invalid game id");
                return;
            }
        } else if (!find_running_game(gid, sizeof(gid))) {
            send_error(c, id, "not_found", "no game running");
            return;
        }
        snprintf(primary, sizeof(primary), "/data/log/game-%s-stderr.log", gid);
        p_origin = "game"; p_role = "game"; p_allow = 0;
        snprintf(fallback, sizeof(fallback), "/data/log/compositor-stderr.log");
        f_origin = "compositor"; f_role = "game"; f_allow = 1;
        pid = find_game_pid(gid);
    } else {
        send_error(c, id, "bad_request", "unknown bench target");
        return;
    }

    long t0 = 0, rss0 = 0;
    int have_pid = 0;
    if (pid > 0 && proc_cpu_rss(pid, &t0, &rss0) == 0)
        have_pid = 1;
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0)
        hz = 100;

    devd_metrics_t res;
    memset(&res, 0, sizeof(res));
    int found = 0;
    double start = now_monotonic_ms();
    for (;;) {
        devd_metrics_t m;
        if (devd_metrics_latest(primary, p_origin, p_role, p_allow, &m) == 0) {
            res = m;
            found = 1;
        } else if (fallback[0] &&
                   devd_metrics_latest(fallback, f_origin, f_role, f_allow, &m) == 0) {
            res = m;
            found = 1;
        }
        double elapsed = now_monotonic_ms() - start;
        if (elapsed >= (double)duration)
            break;
        double remain = (double)duration - elapsed;
        if (remain > 200.0)
            remain = 200.0;
        usleep((useconds_t)(remain * 1000.0));
    }
    double elapsed_ms = now_monotonic_ms() - start;
    if (elapsed_ms < 1.0)
        elapsed_ms = 1.0;
    if (!found) {
        send_error(c, id, "internal", "no metrics in bench window");
        return;
    }

    double cpu = -1.0;
    if (have_pid) {
        long t1 = 0, rss1 = 0;
        if (proc_cpu_rss(pid, &t1, &rss1) == 0)
            cpu = (double)(t1 - t0) / (double)hz / (elapsed_ms / 1000.0) * 100.0;
    }

    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "duration_ms", duration);
    cJSON_AddStringToObject(r, "target", target);
    cJSON_AddStringToObject(r, "source", res.source_metrics ? "metrics" : "legacy");
    if (res.scene[0])
        cJSON_AddStringToObject(r, "scene", res.scene);
    add_metric_value(r, "fps_avg", &res, DEVD_M_FPS_AVG, 1.0);
    if ((res.have & DEVD_M_FRAME_MAX) && res.frame_ms_max > 0.0)
        cJSON_AddNumberToObject(r, "fps_min", 1000.0 / res.frame_ms_max);
    else
        cJSON_AddNullToObject(r, "fps_min");
    add_metric_value(r, "fps_1pct_low", &res, DEVD_M_FPS_1PCT, 1.0);
    add_metric_value(r, "fps_0_1pct_low", &res, DEVD_M_FPS_0_1PCT, 1.0);
    add_metric_value(r, "frame_ms_avg", &res, DEVD_M_FRAME_AVG, 1.0);
    add_metric_value(r, "frame_ms_p50", &res, DEVD_M_FRAME_P50, 1.0);
    add_metric_value(r, "frame_ms_p95", &res, DEVD_M_FRAME_P95, 1.0);
    add_metric_value(r, "frame_ms_p99", &res, DEVD_M_FRAME_P99, 1.0);
    add_metric_value(r, "frame_ms_max", &res, DEVD_M_FRAME_MAX, 1.0);
    if (res.have & DEVD_M_FRAMES)
        cJSON_AddNumberToObject(r, "frames", res.frames);
    else
        cJSON_AddNullToObject(r, "frames");
    add_metric_value(r, "window_ms", &res, DEVD_M_WINDOW_MS, 1.0);
    if (cpu >= 0.0)
        cJSON_AddNumberToObject(r, "cpu_percent", cpu);
    else
        cJSON_AddNullToObject(r, "cpu_percent");
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
    log_line("bench target=%s source=%s found=%d fps=%.1f cpu=%.1f",
             target, res.source_metrics ? "metrics" : "legacy", found,
             (res.have & DEVD_M_FPS_AVG) ? res.fps_avg : -1.0, cpu);
}

/* ── Sprint 41: device control ops ─────────────────────────────────── */

#define SETTINGS_PATH "/data/config/settings.json"
#define HDMI_MODE_PATH "/data/config/hdmi-mode"

static int
write_policy_mode(const char *mode)
{
    char tmp[] = "/data/config/hdmi-mode.tmp";
    FILE *f = fopen(tmp, "w");
    if (!f)
        return -1;
    int ok = fprintf(f, "%s\n", mode) > 0;
    fflush(f);
    fsync(fileno(f));
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, HDMI_MODE_PATH) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static void
read_policy_mode(char *out, size_t outsz)
{
    snprintf(out, outsz, "mirror");
    FILE *f = fopen(HDMI_MODE_PATH, "r");
    if (!f)
        return;
    char buf[32] = {0};
    if (fgets(buf, sizeof(buf), f)) {
        buf[strcspn(buf, "\r\n")] = '\0';
        if (devd_display_mode_valid(buf))
            snprintf(out, outsz, "%s", buf);
    }
    fclose(f);
}

static int
ctrl_exchange(const char *body, char *reply, size_t replysz,
              char *err, size_t errsz)
{
    int fd = ctrl_open();
    if (fd < 0) {
        snprintf(err, errsz, "control socket unavailable");
        return -1;
    }
    if (ctrl_send(fd, body) != 0) {
        close(fd);
        snprintf(err, errsz, "control send failed");
        return -1;
    }
    char *r = NULL;
    int n = ctrl_recv(fd, &r);
    close(fd);
    if (n <= 0) {
        snprintf(err, errsz, "control %s", n == 0 ? "closed" : "recv failed");
        return -1;
    }
    snprintf(reply, replysz, "%s", r);
    free(r);
    return 0;
}

static void
settings_profile_path(char *out, size_t outsz)
{
    char active[64];
    devd_active_profile_id(active, sizeof(active));
    snprintf(out, outsz, "/data/profiles/%s/settings/settings.json", active);
}

static uint32_t
settings_crc32(const void *data, size_t len)
{
    const unsigned char *p = data;
    uint32_t crc = 0xFFFFFFFFu;

    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return ~crc;
}

/* Load the settings payload: the shell stores settings in a playos-store
 * envelope ({"format":"playos-store","data":{...}}), while legacy/hand-made
 * files are flat JSON. Return the payload object (owned by the caller). */
static cJSON *
settings_read_payload(const char *path)
{
    cJSON *root;
    cJSON *fmt;
    cJSON *data;

    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    root = cJSON_Parse(buf);
    if (!root)
        return NULL;
    fmt = cJSON_GetObjectItemCaseSensitive(root, "format");
    data = cJSON_GetObjectItemCaseSensitive(root, "data");
    if (cJSON_IsString(fmt) && strcmp(fmt->valuestring, "playos-store") == 0 &&
        cJSON_IsObject(data)) {
        cJSON *payload = cJSON_Duplicate(data, 1);
        cJSON_Delete(root);
        return payload;
    }
    return root;
}

static cJSON *
settings_parse(void)
{
    static const char *pkeys[] = {
        "theme", "accent", "status_bar", "screenshot",
        "reduce_motion", "ui_sounds", "favorites"
    };
    char ppath[400];
    cJSON *root = settings_read_payload(SETTINGS_PATH);
    cJSON *prof;

    settings_profile_path(ppath, sizeof(ppath));
    prof = settings_read_payload(ppath);
    if (prof) {
        if (!root)
            root = cJSON_CreateObject();
        for (size_t i = 0; i < sizeof(pkeys) / sizeof(pkeys[0]); i++) {
            cJSON *v = cJSON_GetObjectItemCaseSensitive(prof, pkeys[i]);
            if (!v)
                continue;
            if (cJSON_GetObjectItemCaseSensitive(root, pkeys[i])) {
                cJSON *dup = cJSON_Duplicate(v, 1);
                cJSON_ReplaceItemInObjectCaseSensitive(root, pkeys[i], dup);
            } else {
                cJSON_AddItemToObject(root, pkeys[i], cJSON_Duplicate(v, 1));
            }
        }
        cJSON_Delete(prof);
    }
    if (root && !cJSON_GetObjectItemCaseSensitive(root, "v"))
        cJSON_AddNumberToObject(root, "v", 1);
    return root;
}

static int
settings_write_to(const char *path, cJSON *payload)
{
    char *txt = cJSON_PrintUnformatted(payload);
    char tmp[512];
    char *env = NULL;
    if (!txt)
        return -1;
    {
        size_t tlen = strlen(txt);
        uint32_t crc = settings_crc32(txt, tlen);
        size_t cap = tlen + 128;
        env = malloc(cap);
        if (!env) {
            free(txt);
            return -1;
        }
        snprintf(env, cap,
                 "{\"format\":\"playos-store\",\"v\":1,"
                 "\"crc32\":\"%08x\",\"data\":%s}", crc, txt);
        free(txt);
        txt = env;
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        free(txt);
        return -1;
    }
    size_t len = strlen(txt);
    int ok = fwrite(txt, 1, len, f) == len;
    fflush(f);
    fsync(fileno(f));
    ok = (fclose(f) == 0) && ok;
    free(txt);
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int
cmdline_contains(const char *needle)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        char path[300], cmd[1024];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        size_t n = fread(cmd, 1, sizeof(cmd) - 1, f);
        fclose(f);
        if (n == 0)
            continue;
        cmd[n] = '\0';
        for (size_t i = 0; i < n; i++)
            if (cmd[i] == '\0')
                cmd[i] = ' ';
        if (strstr(cmd, needle)) {
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

static void
op_display(client_t *c, int id, cJSON *args)
{
    (void)args;
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    DIR *d = opendir("/sys/class/drm");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strncmp(e->d_name, "card0-", 6) != 0 ||
                strstr(e->d_name, "Writeback"))
                continue;
            const char *name = e->d_name + 6;
            char path[300], status[32] = "unknown";
            snprintf(path, sizeof(path), "/sys/class/drm/%s/status", e->d_name);
            FILE *f = fopen(path, "r");
            if (f) {
                if (fgets(status, sizeof(status), f))
                    status[strcspn(status, "\r\n")] = '\0';
                fclose(f);
            }
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", name);
            cJSON_AddStringToObject(item, "status", status);
            cJSON_AddBoolToObject(item, "internal", strncmp(name, "eDP", 3) == 0);
            cJSON_AddItemToArray(arr, item);
        }
        closedir(d);
    }
    cJSON_AddItemToObject(r, "outputs", arr);
    char mode[16];
    read_policy_mode(mode, sizeof(mode));
    cJSON_AddStringToObject(r, "mode", mode);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_display_set(client_t *c, int id, cJSON *args)
{
    const char *mode = jstr(args, "mode");
    if (!devd_display_mode_valid(mode)) {
        send_error(c, id, "bad_request", "mode must be mirror or external");
        return;
    }
    if (write_policy_mode(mode) != 0) {
        send_error(c, id, "internal", "cannot write hdmi-mode");
        return;
    }
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "mode", mode);
    cJSON_AddBoolToObject(r, "restart_required", 0);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_config(client_t *c, int id, cJSON *args)
{
    (void)args;
    cJSON *root = settings_parse();
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    if (root) {
        const char *keys[] = { "theme", "accent", "hdmi_mode", "status_bar",
                               "screenshot", "reduce_motion", "ui_sounds" };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            cJSON *v = cJSON_GetObjectItemCaseSensitive(root, keys[i]);
            if (v)
                cJSON_AddItemToObject(r, keys[i], cJSON_Duplicate(v, 1));
        }
        cJSON_Delete(root);
    }
    char mode[16];
    read_policy_mode(mode, sizeof(mode));
    if (!cJSON_GetObjectItemCaseSensitive(r, "hdmi_mode"))
        cJSON_AddStringToObject(r, "hdmi_mode", mode);
    {
        char pid[64];
        devd_active_profile_id(pid, sizeof(pid));
        cJSON_AddStringToObject(r, "profile_id", pid);
    }
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_config_set(client_t *c, int id, cJSON *args)
{
    const char *key = jstr(args, "key");
    const char *value = jstr(args, "value");
    if (!devd_config_value_valid(key, value)) {
        send_error(c, id, "bad_request", "unknown key or invalid value");
        return;
    }

    int is_system = strcmp(key, "hdmi_mode") == 0;
    char target[450];
    if (is_system)
        snprintf(target, sizeof(target), "%s", SETTINGS_PATH);
    else
        settings_profile_path(target, sizeof(target));
    cJSON *root = settings_read_payload(target);
    int created = 0;
    if (!root) {
        root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "v", 1);
        created = 1;
    }
    cJSON *v = NULL;
    if (strcmp(key, "screenshot") == 0 || strcmp(key, "reduce_motion") == 0 ||
        strcmp(key, "ui_sounds") == 0)
        v = cJSON_CreateBool(strcmp(value, "true") == 0 || strcmp(value, "1") == 0);
    else
        v = cJSON_CreateString(value);

    if (!v) {
        cJSON_Delete(root);
        send_error(c, id, "internal", "out of memory");
        return;
    }
    if (cJSON_GetObjectItemCaseSensitive(root, key))
        cJSON_ReplaceItemInObjectCaseSensitive(root, key, v);
    else
        cJSON_AddItemToObject(root, key, v);

    if (settings_write_to(target, root) != 0) {
        cJSON_Delete(root);
        send_error(c, id, "internal", "cannot write settings");
        return;
    }
    cJSON_Delete(root);

    int live = strcmp(key, "hdmi_mode") == 0;
    if (live && write_policy_mode(value) != 0) {
        send_error(c, id, "internal", "cannot write hdmi-mode");
        return;
    }

    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "key", key);
    cJSON_AddStringToObject(r, "value", value);
    cJSON_AddBoolToObject(r, "restart_required", !live);
    cJSON_AddBoolToObject(r, "created_store", created);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_games(client_t *c, int id, cJSON *args)
{
    (void)args;
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    DIR *d = opendir("/data/games");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.')
                continue;
            char path[512];
            snprintf(path, sizeof(path), "/data/games/%s/manifest.json", e->d_name);
            FILE *f = fopen(path, "rb");
            if (!f)
                continue;
            char buf[8192];
            size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            buf[n] = '\0';
            cJSON *m = cJSON_Parse(buf);
            if (!m)
                continue;
            const char *gid = jstr(m, "id");
            const char *name = jstr(m, "name");
            const char *ver = jstr(m, "version");
            if (gid && devd_game_id_valid(gid)) {
                cJSON *item = cJSON_CreateObject();
                char needle[300];
                snprintf(needle, sizeof(needle), "/data/games/%s/", gid);
                cJSON_AddStringToObject(item, "id", gid);
                cJSON_AddStringToObject(item, "name", name ? name : gid);
                cJSON_AddStringToObject(item, "version", ver ? ver : "");
                cJSON_AddBoolToObject(item, "running", cmdline_contains(needle));
                cJSON_AddItemToArray(arr, item);
            }
            cJSON_Delete(m);
        }
        closedir(d);
    }
    cJSON_AddItemToObject(r, "games", arr);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_games_launch(client_t *c, int id, cJSON *args)
{
    const char *gid = jstr(args, "id");
    if (!devd_game_id_valid(gid)) {
        send_error(c, id, "bad_request", "invalid game id");
        return;
    }
    char manifest[512];
    snprintf(manifest, sizeof(manifest), "/data/games/%s/manifest.json", gid);
    if (access(manifest, R_OK) != 0) {
        send_error(c, id, "not_found", "manifest not found");
        return;
    }

    cJSON *msg = cJSON_CreateObject();
    cJSON_AddNumberToObject(msg, "v", 1);
    cJSON_AddStringToObject(msg, "type", "LaunchGame");
    cJSON_AddStringToObject(msg, "game_id", gid);
    cJSON_AddStringToObject(msg, "manifest_path", manifest);
    char *body = cJSON_PrintUnformatted(msg);
    cJSON_Delete(msg);
    if (!body) {
        send_error(c, id, "internal", "out of memory");
        return;
    }

    char reply[4096], err[128];
    int rc = ctrl_exchange(body, reply, sizeof(reply), err, sizeof(err));
    free(body);
    if (rc != 0) {
        send_error(c, id, "internal", err);
        return;
    }

    cJSON *root = cJSON_Parse(reply);
    const char *type = root ? jstr(root, "type") : NULL;
    if (type && strcmp(type, "LaunchGameAck") == 0) {
        cJSON *o = response(id);
        cJSON *r = cJSON_CreateObject();
        cJSON *gidv = cJSON_GetObjectItemCaseSensitive(root, "game_id");
        cJSON *pidv = cJSON_GetObjectItemCaseSensitive(root, "pid");
        cJSON_AddBoolToObject(r, "launched", 1);
        if (gidv && cJSON_IsString(gidv))
            cJSON_AddStringToObject(r, "game_id", gidv->valuestring);
        if (pidv && cJSON_IsNumber(pidv))
            cJSON_AddNumberToObject(r, "pid", pidv->valuedouble);
        cJSON_AddItemToObject(o, "result", r);
        send_json(c, o);
    } else {
        const char *reason = root ? jstr(root, "reason") : NULL;
        const char *code = reason && strcmp(reason, "game already running") == 0
            ? "game_running" : "launch_failed";
        send_error(c, id, code, reason ? reason : "launch failed");
    }
    cJSON_Delete(root);
}

static void
op_games_terminate(client_t *c, int id, cJSON *args)
{
    (void)args;
    const char *body = "{\"v\":1,\"type\":\"TerminateGame\"}";
    char reply[4096], err[128];
    if (ctrl_exchange(body, reply, sizeof(reply), err, sizeof(err)) != 0) {
        if (strstr(err, "control closed"))
            send_error(c, id, "not_running", "no game running");
        else
            send_error(c, id, "internal", err);
        return;
    }
    cJSON *root = cJSON_Parse(reply);
    const char *type = root ? jstr(root, "type") : NULL;
    int ok = type && strcmp(type, "TerminateGameAck") == 0;
    cJSON_Delete(root);
    if (!ok) {
        send_error(c, id, "internal", "no terminate ack");
        return;
    }
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "terminated", 1);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static int
game_read_manifest(const char *payload, char **out)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/manifest.json", payload) >=
        (int)sizeof(path))
        return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 256 * 1024) {
        close(fd);
        return -1;
    }
    char *buf = malloc((size_t)st.st_size + 1);
    if (!buf) {
        close(fd);
        return -1;
    }
    ssize_t n = read(fd, buf, (size_t)st.st_size);
    close(fd);
    if (n != st.st_size) {
        free(buf);
        return -1;
    }
    buf[n] = '\0';
    *out = buf;
    return 0;
}

static int
game_installed_version(const char *gid, char *out, size_t outsz)
{
    char path[512];
    snprintf(path, sizeof(path), "/data/games/%s/manifest.json", gid);
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    cJSON *root = cJSON_Parse(buf);
    const char *v = root ? jstr(root, "version") : NULL;
    int ok = 0;
    if (v && outsz) {
        snprintf(out, outsz, "%s", v);
        ok = 1;
    }
    cJSON_Delete(root);
    return ok ? 0 : -1;
}

static int
tree_scan_regular(const char *path, int *files, unsigned long long *bytes)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return -1;
    if (S_ISREG(st.st_mode)) {
        (*files)++;
        *bytes += (unsigned long long)st.st_size;
        return 0;
    }
    if (!S_ISDIR(st.st_mode))
        return -1;
    DIR *d = opendir(path);
    if (!d)
        return -1;
    int rc = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char child[PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", path, e->d_name) >=
            (int)sizeof(child)) {
            rc = -1;
            break;
        }
        if (tree_scan_regular(child, files, bytes) != 0) {
            rc = -1;
            break;
        }
    }
    closedir(d);
    return rc;
}

static int
send_terminate_game(void)
{
    const char *body = "{\"v\":1,\"type\":\"TerminateGame\"}";
    char reply[4096], err[128];
    if (ctrl_exchange(body, reply, sizeof(reply), err, sizeof(err)) != 0)
        return -1;
    cJSON *root = cJSON_Parse(reply);
    const char *type = root ? jstr(root, "type") : NULL;
    int ok = type && strcmp(type, "TerminateGameAck") == 0;
    cJSON_Delete(root);
    return ok ? 0 : -1;
}

static void
op_games_deploy(client_t *c, int id, cJSON *args)
{
    const char *gid = jstr(args, "id");
    const char *path = jstr(args, "path");
    cJSON *rr = cJSON_GetObjectItemCaseSensitive(args, "replace_running");
    int replace_running = cJSON_IsTrue(rr);
    char full[PATH_MAX];

    if (!devd_game_id_valid(gid)) {
        send_error(c, id, "bad_request", "invalid game id");
        return;
    }
    if (!path || devd_path_join("/data/devd", path, full, sizeof(full)) != 0 ||
        strncmp(full, "/data/devd/staging/", 19) != 0) {
        send_error(c, id, "denied", "payload path outside staging");
        return;
    }
    struct stat st;
    if (lstat(full, &st) != 0 || !S_ISDIR(st.st_mode)) {
        send_error(c, id, "not_found", "staged payload not found");
        return;
    }

    char *manifest = NULL;
    if (game_read_manifest(full, &manifest) != 0) {
        (void)devd_stage_cleanup("/data/devd/staging/", full);
        send_error(c, id, "invalid_manifest", "manifest.json missing or unreadable");
        return;
    }
    struct devd_manifest_info mi;
    char merr[160];
    const char *code = devd_manifest_validate(manifest, gid, devd_device_arch(),
                                               PLAYOS_API_VERSION, &mi, merr,
                                               sizeof(merr));
    free(manifest);
    if (code) {
        (void)devd_stage_cleanup("/data/devd/staging/", full);
        send_error(c, id, code, merr);
        return;
    }

    char exepath[PATH_MAX];
    if (devd_path_join(full, mi.executable, exepath, sizeof(exepath)) != 0 ||
        lstat(exepath, &st) != 0 || !S_ISREG(st.st_mode)) {
        (void)devd_stage_cleanup("/data/devd/staging/", full);
        send_error(c, id, "missing_executable",
                   "manifest executable not found in payload");
        return;
    }
    if (mi.icon[0]) {
        char iconpath[PATH_MAX];
        if (devd_path_join(full, mi.icon, iconpath, sizeof(iconpath)) != 0 ||
            lstat(iconpath, &st) != 0 || !S_ISREG(st.st_mode)) {
            (void)devd_stage_cleanup("/data/devd/staging/", full);
            send_error(c, id, "invalid_manifest", "manifest icon not found in payload");
            return;
        }
    }

    int files = 0;
    unsigned long long bytes = 0;
    if (tree_scan_regular(full, &files, &bytes) != 0) {
        (void)devd_stage_cleanup("/data/devd/staging/", full);
        send_error(c, id, "denied", "payload contains unsupported file types");
        return;
    }

    if (find_game_pid(gid) > 0) {
        if (!replace_running) {
            (void)devd_stage_cleanup("/data/devd/staging/", full);
            send_error(c, id, "game_running", "game is running (use replace_running)");
            return;
        }
        (void)send_terminate_game();
        int waited = 0;
        while (find_game_pid(gid) > 0 && waited < 5000) {
            usleep(100 * 1000);
            waited += 100;
        }
        if (find_game_pid(gid) > 0) {
            (void)devd_stage_cleanup("/data/devd/staging/", full);
            send_error(c, id, "game_running", "game did not terminate");
            return;
        }
    }

    if (chmod(exepath, 0755) != 0) {
        (void)devd_stage_cleanup("/data/devd/staging/", full);
        send_error(c, id, "io_error", "cannot mark executable");
        return;
    }

    char prev_version[64] = "";
    int had_prev = game_installed_version(gid, prev_version,
                                          sizeof(prev_version)) == 0;
    int replaced = 0;
    char serr[160] = "";
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", full);
    char *slash = strrchr(parent, '/');
    if (slash)
        *slash = '\0';

    if (devd_game_swap("/data/games", gid, full, &replaced, serr, sizeof(serr)) != 0) {
        if (strncmp(parent, "/data/devd/staging/", 19) != 0)
            parent[0] = '\0';
        if (parent[0])
            (void)devd_remove_tree(parent);
        send_error(c, id, "io_error", serr[0] ? serr : "install failed");
        return;
    }
    if (strncmp(parent, "/data/devd/staging/", 19) == 0)
        (void)devd_remove_tree(parent);

    char installed[512];
    snprintf(installed, sizeof(installed), "/data/games/%s", gid);
    log_line("games_deploy id=%s version=%s replaced=%d files=%d bytes=%llu ok=1",
             gid, mi.version, replaced, files, bytes);

    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "id", mi.id);
    cJSON_AddStringToObject(r, "name", mi.name);
    cJSON_AddStringToObject(r, "version", mi.version);
    cJSON_AddStringToObject(r, "path", installed);
    cJSON_AddBoolToObject(r, "replaced", replaced);
    if (replaced && had_prev)
        cJSON_AddStringToObject(r, "previous_version", prev_version);
    else
        cJSON_AddNullToObject(r, "previous_version");
    cJSON_AddNumberToObject(r, "files", files);
    cJSON_AddNumberToObject(r, "bytes", (double)bytes);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_slots(client_t *c, int id, cJSON *args)
{
    (void)args;
    struct devd_boot_state bs;
    if (devd_boot_state_read(PLAYOS_BOOT_JSON, &bs) != 0) {
        send_error(c, id, "not_found", "boot.json unreadable");
        return;
    }
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    char active[2] = { bs.active_slot, '\0' };
    cJSON_AddStringToObject(r, "active_slot", active);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < 2; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "slot", i == 0 ? "a" : "b");
        cJSON_AddStringToObject(item, "version", bs.version[i]);
        cJSON_AddStringToObject(item, "health", bs.health[i]);
        cJSON_AddNumberToObject(item, "boot_count", bs.boot_count[i]);
        cJSON_AddItemToArray(arr, item);
    }
    cJSON_AddItemToObject(r, "slots", arr);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_slots_rollback(client_t *c, int id, cJSON *args)
{
    (void)args;
    int fd = ctrl_open();
    if (fd < 0) {
        send_error(c, id, "internal", "control socket unavailable");
        return;
    }
    const char *body = "{\"v\":1,\"type\":\"RollbackSlot\"}";
    (void)ctrl_send(fd, body);
    close(fd);   /* init writes the ESP and reboots; the reply may never arrive */
    log_line("slots rollback requested");
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "rollback", "rebooting");
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

/* ── Sprint 43: virtual input (uinput) ────────────────────────────── */

struct input_code {
    const char *name;
    int code;
    int min;
    int max;
};

static const struct input_code k_pad_buttons[] = {
    { "SOUTH", BTN_SOUTH, 0, 1 }, { "EAST", BTN_EAST, 0, 1 },
    { "NORTH", BTN_NORTH, 0, 1 }, { "WEST", BTN_WEST, 0, 1 },
    { "TL", BTN_TL, 0, 1 }, { "TR", BTN_TR, 0, 1 },
    { "TL2", BTN_TL2, 0, 1 }, { "TR2", BTN_TR2, 0, 1 },
    { "SELECT", BTN_SELECT, 0, 1 }, { "START", BTN_START, 0, 1 },
    { "MODE", BTN_MODE, 0, 1 },
    { "THUMBL", BTN_THUMBL, 0, 1 }, { "THUMBR", BTN_THUMBR, 0, 1 },
    { "DPAD_UP", BTN_DPAD_UP, 0, 1 }, { "DPAD_DOWN", BTN_DPAD_DOWN, 0, 1 },
    { "DPAD_LEFT", BTN_DPAD_LEFT, 0, 1 }, { "DPAD_RIGHT", BTN_DPAD_RIGHT, 0, 1 },
};

static const struct input_code k_pad_axes[] = {
    { "LEFT_X", ABS_X, -32768, 32767 }, { "LEFT_Y", ABS_Y, -32768, 32767 },
    { "RIGHT_X", ABS_RX, -32768, 32767 }, { "RIGHT_Y", ABS_RY, -32768, 32767 },
    { "LEFT_TRIGGER", ABS_Z, 0, 255 }, { "RIGHT_TRIGGER", ABS_RZ, 0, 255 },
    { "DPAD_X", ABS_HAT0X, -1, 1 }, { "DPAD_Y", ABS_HAT0Y, -1, 1 },
};

static const struct input_code k_keys[] = {
    { "A", KEY_A, 0, 1 }, { "B", KEY_B, 0, 1 }, { "C", KEY_C, 0, 1 },
    { "D", KEY_D, 0, 1 }, { "E", KEY_E, 0, 1 }, { "F", KEY_F, 0, 1 },
    { "G", KEY_G, 0, 1 }, { "H", KEY_H, 0, 1 }, { "I", KEY_I, 0, 1 },
    { "J", KEY_J, 0, 1 }, { "K", KEY_K, 0, 1 }, { "L", KEY_L, 0, 1 },
    { "M", KEY_M, 0, 1 }, { "N", KEY_N, 0, 1 }, { "O", KEY_O, 0, 1 },
    { "P", KEY_P, 0, 1 }, { "Q", KEY_Q, 0, 1 }, { "R", KEY_R, 0, 1 },
    { "S", KEY_S, 0, 1 }, { "T", KEY_T, 0, 1 }, { "U", KEY_U, 0, 1 },
    { "V", KEY_V, 0, 1 }, { "W", KEY_W, 0, 1 }, { "X", KEY_X, 0, 1 },
    { "Y", KEY_Y, 0, 1 }, { "Z", KEY_Z, 0, 1 },
    { "0", KEY_0, 0, 1 }, { "1", KEY_1, 0, 1 }, { "2", KEY_2, 0, 1 },
    { "3", KEY_3, 0, 1 }, { "4", KEY_4, 0, 1 }, { "5", KEY_5, 0, 1 },
    { "6", KEY_6, 0, 1 }, { "7", KEY_7, 0, 1 }, { "8", KEY_8, 0, 1 },
    { "9", KEY_9, 0, 1 },
    { "ENTER", KEY_ENTER, 0, 1 }, { "ESC", KEY_ESC, 0, 1 },
    { "SPACE", KEY_SPACE, 0, 1 }, { "TAB", KEY_TAB, 0, 1 },
    { "BACKSPACE", KEY_BACKSPACE, 0, 1 },
    { "UP", KEY_UP, 0, 1 }, { "DOWN", KEY_DOWN, 0, 1 },
    { "LEFT", KEY_LEFT, 0, 1 }, { "RIGHT", KEY_RIGHT, 0, 1 },
};

static const unsigned short k_axis_reset[] = {
    ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y,
};

static int k_pressed[64];
static int k_pressed_n;

int
devd_pad_button_code(const char *name)
{
    for (size_t i = 0; i < sizeof(k_pad_buttons) / sizeof(k_pad_buttons[0]); i++)
        if (name && strcmp(name, k_pad_buttons[i].name) == 0)
            return k_pad_buttons[i].code;
    return -1;
}

int
devd_pad_axis_code(const char *name, int *min, int *max)
{
    for (size_t i = 0; i < sizeof(k_pad_axes) / sizeof(k_pad_axes[0]); i++) {
        if (name && strcmp(name, k_pad_axes[i].name) == 0) {
            if (min) *min = k_pad_axes[i].min;
            if (max) *max = k_pad_axes[i].max;
            return k_pad_axes[i].code;
        }
    }
    return -1;
}

int
devd_key_code(const char *name)
{
    for (size_t i = 0; i < sizeof(k_keys) / sizeof(k_keys[0]); i++)
        if (name && strcmp(name, k_keys[i].name) == 0)
            return k_keys[i].code;
    return -1;
}

static int
uinput_emit(int fd, unsigned short type, unsigned short code, int value)
{
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = value;
    if (write(fd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev))
        return -1;
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_SYN;
    ev.code = SYN_REPORT;
    return write(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev) ? 0 : -1;
}

static int
uinput_abs_setup(int fd, int code, int min, int max)
{
    struct uinput_abs_setup abs;
    memset(&abs, 0, sizeof(abs));
    abs.code = (unsigned short)code;
    abs.absinfo.minimum = min;
    abs.absinfo.maximum = max;
    if (ioctl(fd, UI_SET_ABSBIT, code) < 0)
        return -1;
    return ioctl(fd, UI_ABS_SETUP, &abs) < 0 ? -1 : 0;
}

static int
uinput_create_pad(void)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_ABS) < 0)
        goto fail;
    for (size_t i = 0; i < sizeof(k_pad_buttons) / sizeof(k_pad_buttons[0]); i++)
        if (ioctl(fd, UI_SET_KEYBIT, k_pad_buttons[i].code) < 0)
            goto fail;
    for (size_t i = 0; i < sizeof(k_pad_axes) / sizeof(k_pad_axes[0]); i++)
        if (uinput_abs_setup(fd, k_pad_axes[i].code,
                             k_pad_axes[i].min, k_pad_axes[i].max) != 0)
            goto fail;

    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x045e;   /* Xbox 360 pad profile */
    us.id.product = 0x028e;
    us.id.version = 1;
    snprintf(us.name, sizeof(us.name), "PlayOS Virtual Gamepad");
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0)
        goto fail;
    return fd;
fail:
    close(fd);
    return -1;
}

static int
uinput_create_kbd(void)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0)
        goto fail;
    for (size_t i = 0; i < sizeof(k_keys) / sizeof(k_keys[0]); i++)
        if (ioctl(fd, UI_SET_KEYBIT, k_keys[i].code) < 0)
            goto fail;
    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x1209;
    us.id.product = 0x0001;
    us.id.version = 1;
    snprintf(us.name, sizeof(us.name), "PlayOS Virtual Keyboard");
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0)
        goto fail;
    return fd;
fail:
    close(fd);
    return -1;
}

static void
uinput_destroy_fd(int *fd)
{
    if (*fd >= 0) {
        (void)ioctl(*fd, UI_DEV_DESTROY);
        close(*fd);
        *fd = -1;
    }
}

static int
ensure_pad(void)
{
    if (g_uinput_pad < 0)
        g_uinput_pad = uinput_create_pad();
    return g_uinput_pad;
}

static int
ensure_kbd(void)
{
    if (g_uinput_kbd < 0)
        g_uinput_kbd = uinput_create_kbd();
    return g_uinput_kbd;
}

static void
release_all(void)
{
    int fd = g_uinput_pad >= 0 ? g_uinput_pad : g_uinput_kbd;
    if (fd >= 0)
        for (int i = 0; i < k_pressed_n; i++)
            (void)uinput_emit(fd, EV_KEY, (unsigned short)k_pressed[i], 0);
    k_pressed_n = 0;
    if (g_uinput_pad >= 0)
        for (size_t i = 0; i < sizeof(k_axis_reset) / sizeof(k_axis_reset[0]); i++)
            (void)uinput_emit(g_uinput_pad, EV_ABS, k_axis_reset[i], 0);
}

static int
inject_event(const char *kind, const char *event, const char *code,
             int value, int hold_ms)
{
    int is_kbd = kind && strcmp(kind, "keyboard") == 0;
    if (is_kbd) {
        int kc = devd_key_code(code);
        int fd = ensure_kbd();
        if (kc < 0 || fd < 0)
            return -1;
        if (hold_ms > 0) {
            if (uinput_emit(fd, EV_KEY, (unsigned short)kc, 1) != 0)
                return -1;
            usleep((useconds_t)hold_ms * 1000);
            return uinput_emit(fd, EV_KEY, (unsigned short)kc, 0);
        }
        if (value && k_pressed_n < (int)(sizeof(k_pressed) / sizeof(k_pressed[0])))
            k_pressed[k_pressed_n++] = kc;
        return uinput_emit(fd, EV_KEY, (unsigned short)kc, value ? 1 : 0);
    }

    if (event && strcmp(event, "axis") == 0) {
        int min = 0, max = 0;
        int ac = devd_pad_axis_code(code, &min, &max);
        int fd = ensure_pad();
        if (ac < 0 || fd < 0)
            return -1;
        if (value < min) value = min;
        if (value > max) value = max;
        if (uinput_emit(fd, EV_ABS, (unsigned short)ac, value) != 0)
            return -1;
        if (hold_ms > 0) {
            usleep((useconds_t)hold_ms * 1000);
            return uinput_emit(fd, EV_ABS, (unsigned short)ac, 0);
        }
        return 0;
    }

    int bc = devd_pad_button_code(code);
    int fd = ensure_pad();
    if (bc < 0 || fd < 0)
        return -1;
    if (hold_ms > 0) {
        if (uinput_emit(fd, EV_KEY, (unsigned short)bc, 1) != 0)
            return -1;
        usleep((useconds_t)hold_ms * 1000);
        return uinput_emit(fd, EV_KEY, (unsigned short)bc, 0);
    }
    if (value && k_pressed_n < (int)(sizeof(k_pressed) / sizeof(k_pressed[0])))
        k_pressed[k_pressed_n++] = bc;
    return uinput_emit(fd, EV_KEY, (unsigned short)bc, value ? 1 : 0);
}

static void
op_input(client_t *c, int id, cJSON *args)
{
    const char *kind = jstr(args, "kind");
    const char *event = jstr(args, "event");
    const char *code = jstr(args, "code");
    int value = jint(args, "value", 1);
    int hold_ms = jint(args, "hold_ms", 0);
    if (hold_ms < 0) hold_ms = 0;
    if (hold_ms > 5000) hold_ms = 5000;

    if (!code || inject_event(kind, event, code, value, hold_ms) != 0) {
        send_error(c, id, "bad_request", "unknown code or /dev/uinput unavailable");
        return;
    }
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "injected", 1);
    cJSON_AddStringToObject(r, "code", code);
    cJSON *ev = cJSON_GetObjectItemCaseSensitive(args, "event");
    (void)ev;
    cJSON_AddNumberToObject(r, "value", value);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_input_attach(client_t *c, int id, cJSON *args)
{
    (void)args;
    int pad = ensure_pad();
    int kbd = ensure_kbd();
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "gamepad", pad >= 0);
    cJSON_AddBoolToObject(r, "keyboard", kbd >= 0);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_input_destroy(client_t *c, int id, cJSON *args)
{
    (void)args;
    release_all();
    uinput_destroy_fd(&g_uinput_pad);
    uinput_destroy_fd(&g_uinput_kbd);
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "destroyed", 1);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
op_input_seq(client_t *c, int id, cJSON *args)
{
    cJSON *steps = cJSON_GetObjectItemCaseSensitive(args, "steps");
    if (!cJSON_IsArray(steps)) {
        send_error(c, id, "bad_request", "steps must be an array");
        return;
    }
    int index = 0;
    cJSON *step;
    cJSON_ArrayForEach(step, steps) {
        const char *op = jstr(step, "op");
        if (op && strcmp(op, "wait") == 0) {
            int ms = jint(step, "ms", 0);
            if (ms > 0) usleep((useconds_t)(ms > 10000 ? 10000 : ms) * 1000);
            index++;
            continue;
        }
        const char *kind = jstr(step, "kind");
        const char *event = jstr(step, "event");
        const char *code = jstr(step, "code");
        int value = jint(step, "value", 1);
        int hold = jint(step, "hold_ms", 0);
        if (!code || (devd_pad_button_code(code) < 0 &&
                      devd_pad_axis_code(code, NULL, NULL) < 0 &&
                      devd_key_code(code) < 0)) {
            release_all();
            char msg[96];
            snprintf(msg, sizeof(msg), "bad step %d", index);
            send_error(c, id, "bad_request", msg);
            return;
        }
        if (inject_event(kind, event, code, value, hold) != 0) {
            release_all();
            char msg[96];
            snprintf(msg, sizeof(msg), "input failed at step %d", index);
            send_error(c, id, "input_failed", msg);
            return;
        }
        index++;
    }
    release_all();
    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "steps", index);
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

/* ── Sprint 44: crash triage and perf ─────────────────────────────── */

extern int klogctl(int type, char *buf, int len);

static void
json_add_tail_lines(cJSON *arr, const char *path, int max_lines, int context)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long start = size > 200000 ? size - 200000 : 0;
    fseek(f, start, SEEK_SET);
    char *data = malloc(200001);
    if (!data) {
        fclose(f);
        return;
    }
    size_t n = fread(data, 1, 200000, f);
    fclose(f);
    data[n] = '\0';

    char *lines[1024];
    int count = 0;
    char *p = data;
    while (p && *p && count < 1024) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        lines[count++] = p;
        if (!nl) break;
        p = nl + 1;
    }

    int crash = -1;
    if (context)
        for (int i = count - 1; i >= 0; i--)
            if (strstr(lines[i], "Assertion") || strstr(lines[i], "segfault") ||
                strstr(lines[i], "SIGSEGV") || strstr(lines[i], "SIGABRT") ||
                strstr(lines[i], "signal=") || strstr(lines[i], "crashed")) {
                crash = i;
                break;
            }

    int first = 0, last = count;
    if (context && crash >= 0) {
        first = crash - 10 > 0 ? crash - 10 : 0;
        last = crash + 11 < count ? crash + 11 : count;
    } else if (count > max_lines) {
        first = count - max_lines;
    }
    for (int i = first; i < last; i++)
        cJSON_AddItemToArray(arr, cJSON_CreateString(lines[i]));
    free(data);
}

static void
op_crashes(client_t *c, int id, cJSON *args)
{
    int lines = jint(args, "lines", 200);
    if (lines < 10) lines = 10;
    if (lines > 500) lines = 500;

    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON *dmesg = cJSON_CreateArray();
    char *klog = malloc(262144);
    int kn = -1;
    if (klog)
        kn = klogctl(3, klog, 262144 - 1);
    if (kn > 0) {
        klog[kn] = '\0';
        char *lines_arr[1024];
        int count = 0;
        char *p = klog;
        while (p && *p && count < 1024) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            lines_arr[count++] = p;
            if (!nl) break;
            p = nl + 1;
        }
        int first = count > lines ? count - lines : 0;
        for (int i = first; i < count; i++)
            cJSON_AddItemToArray(dmesg, cJSON_CreateString(lines_arr[i]));
    }
    free(klog);
    cJSON_AddItemToObject(r, "dmesg", dmesg);
    cJSON_AddBoolToObject(r, "dmesg_available", kn > 0);

    cJSON *cores = cJSON_CreateArray();
    DIR *d = opendir("/data/cores");
    if (d) {
        struct dirent *e;
        int n = 0;
        while ((e = readdir(d)) != NULL && n < 20) {
            if (e->d_name[0] == '.')
                continue;
            char path[400];
            snprintf(path, sizeof(path), "/data/cores/%s", e->d_name);
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
                continue;
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", e->d_name);
            cJSON_AddNumberToObject(item, "size", (double)st.st_size);
            cJSON_AddNumberToObject(item, "mtime", (double)st.st_mtime);
            cJSON_AddItemToArray(cores, item);
            n++;
        }
        closedir(d);
    }
    cJSON_AddItemToObject(r, "coredumps", cores);

    cJSON *ctx = cJSON_CreateObject();
    const char *sources[] = { "shell", "compositor", "init" };
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        const char *path = log_path_for(sources[i]);
        cJSON *arr = cJSON_CreateArray();
        if (path)
            json_add_tail_lines(arr, path, 10, 1);
        cJSON_AddItemToObject(ctx, sources[i], arr);
    }
    cJSON_AddItemToObject(r, "context", ctx);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static long
read_long_file(const char *path)
{
    char buf[128] = {0};
    if (read_file(path, buf, sizeof(buf)) != 0)
        return -1;
    return strtol(buf, NULL, 10);
}

static int
proc_cpu_rss(pid_t pid, long *ticks, long *rss_kb)
{
    char path[64], buf[4096];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    if (read_file(path, buf, sizeof(buf)) != 0)
        return -1;
    char *rp = strrchr(buf, ')');
    if (!rp)
        return -1;
    rp++;
    long utime = 0, stime = 0;
    int field = 0;
    char *tok = strtok(rp, " ");
    while (tok) {
        /* fields after comm: state=0, ppid=1, ... utime=11, stime=12 */
        if (field == 11) utime = strtol(tok, NULL, 10);
        else if (field == 12) stime = strtol(tok, NULL, 10);
        field++;
        tok = strtok(NULL, " ");
    }
    if (ticks)
        *ticks = utime + stime;
    if (!rss_kb)
        return 0;

    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    *rss_kb = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(buf, sizeof(buf), f))
            if (strncmp(buf, "VmRSS:", 6) == 0) {
                *rss_kb = strtol(buf + 6, NULL, 10);
                break;
            }
        fclose(f);
    }
    return 0;
}

static long
gpu_clock_mhz(void)
{
    FILE *f = fopen("/sys/class/drm/card0/device/pp_dpm_sclk", "r");
    if (!f)
        return -1;
    char buf[256];
    long mhz = -1;
    while (fgets(buf, sizeof(buf), f)) {
        if (strchr(buf, '*')) {
            char *p = strstr(buf, "Mhz");
            if (p) {
                char *q = p;
                while (q > buf && q[-1] == ' ') q--;
                char *start = q;
                while (start > buf && (start[-1] >= '0' && start[-1] <= '9')) start--;
                mhz = strtol(start, NULL, 10);
            }
        }
    }
    fclose(f);
    return mhz;
}

static long
gpu_temp_c(void)
{
    DIR *d = opendir("/sys/class/drm/card0/device/hwmon");
    if (!d)
        return -1;
    struct dirent *e;
    long temp = -1;
    while ((e = readdir(d)) != NULL && temp < 0) {
        if (strncmp(e->d_name, "hwmon", 5) != 0)
            continue;
        char path[400];
        snprintf(path, sizeof(path),
                 "/sys/class/drm/card0/device/hwmon/%s/temp1_input", e->d_name);
        long raw = read_long_file(path);
        if (raw >= 0)
            temp = raw / 1000;
    }
    closedir(d);
    return temp;
}

static double
now_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static long long
read_ll_file(const char *path)
{
    char buf[128] = {0};
    if (read_file(path, buf, sizeof(buf)) != 0)
        return -1;
    char *end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (end == buf)
        return -1;
    return v;
}

static pid_t
find_game_pid(const char *game_id)
{
    if (!game_id || !game_id[0])
        return 0;
    char needle[300];
    snprintf(needle, sizeof(needle), "/data/games/%s/", game_id);
    DIR *d = opendir("/proc");
    if (!d)
        return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        char path[300], cmd[1024];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        size_t n = fread(cmd, 1, sizeof(cmd) - 1, f);
        fclose(f);
        if (n == 0)
            continue;
        cmd[n] = '\0';
        for (size_t i = 0; i < n; i++)
            if (cmd[i] == '\0')
                cmd[i] = ' ';
        if (strstr(cmd, needle)) {
            pid_t pid = (pid_t)atoi(e->d_name);
            closedir(d);
            return pid;
        }
    }
    closedir(d);
    return 0;
}

static int
find_running_game(char *out, size_t outsz)
{
    DIR *d = opendir("/proc");
    if (!d || !out || outsz == 0)
        return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        char path[300], cmd[1024];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        size_t n = fread(cmd, 1, sizeof(cmd) - 1, f);
        fclose(f);
        if (n == 0)
            continue;
        cmd[n] = '\0';
        for (size_t i = 0; i < n; i++)
            if (cmd[i] == '\0')
                cmd[i] = ' ';
        char *p = strstr(cmd, "/data/games/");
        if (p) {
            p += strlen("/data/games/");
            char id[128];
            size_t o = 0;
            while (*p && *p != '/' && *p != ' ' && o + 1 < sizeof(id))
                id[o++] = *p++;
            id[o] = '\0';
            if (*p == '/' && devd_game_id_valid(id)) {
                snprintf(out, outsz, "%s", id);
                closedir(d);
                return 1;
            }
        }
    }
    closedir(d);
    return 0;
}

static void
add_metric_value(cJSON *o, const char *key, const devd_metrics_t *m,
                 unsigned flag, double scale)
{
    if (m && (m->have & flag)) {
        double v = 0.0;
        switch (flag) {
        case DEVD_M_FPS_AVG:    v = m->fps_avg; break;
        case DEVD_M_FPS_1PCT:   v = m->fps_1pct_low; break;
        case DEVD_M_FPS_0_1PCT: v = m->fps_0_1pct_low; break;
        case DEVD_M_FRAME_AVG:  v = m->frame_ms_avg; break;
        case DEVD_M_FRAME_P50:  v = m->frame_ms_p50; break;
        case DEVD_M_FRAME_P95:  v = m->frame_ms_p95; break;
        case DEVD_M_FRAME_P99:  v = m->frame_ms_p99; break;
        case DEVD_M_FRAME_MAX:  v = m->frame_ms_max; break;
        case DEVD_M_WINDOW_MS:  v = (double)m->window_ms; break;
        default: break;
        }
        cJSON_AddNumberToObject(o, key, v * scale);
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

static cJSON *
metrics_summary_json(const devd_metrics_t *m)
{
    if (!m || !m->valid)
        return NULL;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "source", m->source_metrics ? "metrics" : "legacy");
    if (m->scene[0])
        cJSON_AddStringToObject(o, "scene", m->scene);
    if (m->app[0])
        cJSON_AddStringToObject(o, "app", m->app);
    add_metric_value(o, "fps_avg", m, DEVD_M_FPS_AVG, 1.0);
    if ((m->have & DEVD_M_FRAME_MAX) && m->frame_ms_max > 0.0)
        cJSON_AddNumberToObject(o, "fps_min", 1000.0 / m->frame_ms_max);
    else
        cJSON_AddNullToObject(o, "fps_min");
    add_metric_value(o, "fps_1pct_low", m, DEVD_M_FPS_1PCT, 1.0);
    add_metric_value(o, "fps_0_1pct_low", m, DEVD_M_FPS_0_1PCT, 1.0);
    add_metric_value(o, "frame_ms_avg", m, DEVD_M_FRAME_AVG, 1.0);
    add_metric_value(o, "frame_ms_p50", m, DEVD_M_FRAME_P50, 1.0);
    add_metric_value(o, "frame_ms_p95", m, DEVD_M_FRAME_P95, 1.0);
    add_metric_value(o, "frame_ms_p99", m, DEVD_M_FRAME_P99, 1.0);
    add_metric_value(o, "frame_ms_max", m, DEVD_M_FRAME_MAX, 1.0);
    if (m->have & DEVD_M_FRAMES)
        cJSON_AddNumberToObject(o, "frames", m->frames);
    else
        cJSON_AddNullToObject(o, "frames");
    add_metric_value(o, "window_ms", m, DEVD_M_WINDOW_MS, 1.0);
    return o;
}

static long
gpu_mclk_mhz(void)
{
    FILE *f = fopen("/sys/class/drm/card0/device/pp_dpm_mclk", "r");
    if (!f)
        return -1;
    char buf[256];
    long mhz = -1;
    while (fgets(buf, sizeof(buf), f)) {
        if (strchr(buf, '*')) {
            char *p = strstr(buf, "Mhz");
            if (p) {
                char *q = p;
                while (q > buf && q[-1] == ' ') q--;
                char *start = q;
                while (start > buf && start[-1] >= '0' && start[-1] <= '9') start--;
                mhz = strtol(start, NULL, 10);
            }
        }
    }
    fclose(f);
    return mhz;
}

static cJSON *
build_gpu_json(void)
{
    cJSON *gpu = cJSON_CreateObject();
    long busy = read_long_file("/sys/class/drm/card0/device/gpu_busy_percent");
    long sclk = gpu_clock_mhz();
    long mclk = gpu_mclk_mhz();
    long temp = gpu_temp_c();
    long long vram_used = read_ll_file("/sys/class/drm/card0/device/mem_info_vram_used");
    long long vram_total = read_ll_file("/sys/class/drm/card0/device/mem_info_vram_total");

    if (busy >= 0) cJSON_AddNumberToObject(gpu, "busy_percent", busy);
    else cJSON_AddNullToObject(gpu, "busy_percent");
    if (sclk >= 0) cJSON_AddNumberToObject(gpu, "clock_mhz", sclk);
    else cJSON_AddNullToObject(gpu, "clock_mhz");
    if (mclk >= 0) cJSON_AddNumberToObject(gpu, "mclk_mhz", mclk);
    else cJSON_AddNullToObject(gpu, "mclk_mhz");
    if (vram_used >= 0) cJSON_AddNumberToObject(gpu, "vram_used_kb", (double)(vram_used / 1024));
    else cJSON_AddNullToObject(gpu, "vram_used_kb");
    if (vram_total >= 0) cJSON_AddNumberToObject(gpu, "vram_total_kb", (double)(vram_total / 1024));
    else cJSON_AddNullToObject(gpu, "vram_total_kb");
    if (temp >= 0) cJSON_AddNumberToObject(gpu, "temp_c", temp);
    else cJSON_AddNullToObject(gpu, "temp_c");

    const char *gm_path = "/sys/class/drm/card0/device/gpu_metrics";
    FILE *gf = fopen(gm_path, "rb");
    if (gf) {
        unsigned char b[64];
        size_t n = fread(b, 1, sizeof(b), gf);
        fclose(gf);
        if (n >= 4) {
            cJSON *gm = cJSON_CreateObject();
            cJSON_AddNumberToObject(gm, "structure_size",
                                    (double)((unsigned)b[0] | ((unsigned)b[1] << 8)));
            cJSON_AddNumberToObject(gm, "format_revision", (double)b[2]);
            cJSON_AddNumberToObject(gm, "content_revision", (double)b[3]);
            cJSON_AddNumberToObject(gm, "bytes", (double)n);
            cJSON_AddItemToObject(gpu, "gpu_metrics", gm);
        } else {
            cJSON_AddNullToObject(gpu, "gpu_metrics");
        }
    } else {
        cJSON_AddNullToObject(gpu, "gpu_metrics");
    }
    return gpu;
}

static cJSON *
build_thermal_zones_json(void)
{
    DIR *d = opendir("/sys/class/thermal");
    if (!d)
        return NULL;
    cJSON *arr = cJSON_CreateArray();
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "thermal_zone", 12) != 0)
            continue;
        char tpath[512], type[128] = "";
        snprintf(tpath, sizeof(tpath), "/sys/class/thermal/%s/type", e->d_name);
        (void)read_file(tpath, type, sizeof(type));
        type[strcspn(type, "\r\n")] = '\0';
        snprintf(tpath, sizeof(tpath), "/sys/class/thermal/%s/temp", e->d_name);
        long long raw = read_ll_file(tpath);
        if (raw < 0)
            continue;
        cJSON *z = cJSON_CreateObject();
        cJSON_AddStringToObject(z, "type", type[0] ? type : "unknown");
        cJSON_AddNumberToObject(z, "temp_c", (double)raw / 1000.0);
        cJSON_AddItemToArray(arr, z);
    }
    closedir(d);
    if (cJSON_GetArraySize(arr) == 0) {
        cJSON_Delete(arr);
        return NULL;
    }
    return arr;
}

static void
get_perf_profile_name(char *out, size_t outsz)
{
    char buf[64] = "";
    snprintf(out, outsz, "balanced");
    if (read_file("/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference",
                  buf, sizeof(buf)) != 0)
        return;
    buf[strcspn(buf, "\r\n")] = '\0';
    if (strcmp(buf, "power") == 0 || strcmp(buf, "balance_power") == 0)
        snprintf(out, outsz, "power_save");
    else if (strcmp(buf, "performance") == 0)
        snprintf(out, outsz, "performance");
}

static cJSON *
build_power_json(char *profile_out, size_t profile_outsz)
{
    char prof[32];
    get_perf_profile_name(prof, sizeof(prof));
    if (profile_out && profile_outsz)
        snprintf(profile_out, profile_outsz, "%s", prof);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "performance_profile", prof);

    char chosen[256] = "";
    DIR *d = opendir("/sys/class/power_supply");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.')
                continue;
            char p[512], type[64] = "";
            snprintf(p, sizeof(p), "/sys/class/power_supply/%s/type", e->d_name);
            (void)read_file(p, type, sizeof(type));
            type[strcspn(type, "\r\n")] = '\0';
            if (!chosen[0] || strcmp(type, "Battery") == 0) {
                snprintf(chosen, sizeof(chosen), "%s", e->d_name);
                if (strcmp(type, "Battery") == 0)
                    break;
            }
        }
        closedir(d);
    }
    if (!chosen[0]) {
        cJSON_AddNullToObject(o, "status");
        cJSON_AddNullToObject(o, "capacity_percent");
        cJSON_AddNullToObject(o, "power_now_uw");
        cJSON_AddNullToObject(o, "current_now_ua");
        cJSON_AddNullToObject(o, "voltage_now_uv");
        return o;
    }
    char p[512], buf[128] = "";
    snprintf(p, sizeof(p), "/sys/class/power_supply/%s/status", chosen);
    if (read_file(p, buf, sizeof(buf)) == 0) {
        buf[strcspn(buf, "\r\n")] = '\0';
        cJSON_AddStringToObject(o, "status", buf);
    } else {
        cJSON_AddNullToObject(o, "status");
    }
    struct { const char *file; const char *key; } fields[] = {
        { "capacity", "capacity_percent" },
        { "power_now", "power_now_uw" },
        { "current_now", "current_now_ua" },
        { "voltage_now", "voltage_now_uv" },
    };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        snprintf(p, sizeof(p), "/sys/class/power_supply/%s/%s", chosen, fields[i].file);
        long long v = read_ll_file(p);
        if (v >= 0)
            cJSON_AddNumberToObject(o, fields[i].key, (double)v);
        else
            cJSON_AddNullToObject(o, fields[i].key);
    }
    return o;
}

static void
parse_alsa_params(const char *path, int *rate, int *period, int *buffer)
{
    FILE *f = fopen(path, "r");
    char line[256];
    *rate = *period = *buffer = -1;
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "rate:", 5) == 0)
            *rate = atoi(line + 5);
        else if (strncmp(line, "period_size:", 12) == 0)
            *period = atoi(line + 12);
        else if (strncmp(line, "buffer_size:", 12) == 0)
            *buffer = atoi(line + 12);
    }
    fclose(f);
}

static cJSON *
build_audio_json(void)
{
    DIR *as = opendir("/proc/asound");
    if (!as)
        return NULL;
    cJSON *o = cJSON_CreateObject();
    cJSON *pcms = cJSON_CreateArray();
    int xruns = 0;
    struct dirent *ce;
    while ((ce = readdir(as)) != NULL && cJSON_GetArraySize(pcms) < 32) {
        if (strncmp(ce->d_name, "card", 4) != 0)
            continue;
        char cdir[520];
        snprintf(cdir, sizeof(cdir), "/proc/asound/%.*s", 255, ce->d_name);
        DIR *cd = opendir(cdir);
        if (!cd)
            continue;
        struct dirent *pe;
        while ((pe = readdir(cd)) != NULL && cJSON_GetArraySize(pcms) < 32) {
            if (strncmp(pe->d_name, "pcm", 3) != 0)
                continue;
            char pdir[800];
            snprintf(pdir, sizeof(pdir), "%s/%.*s", cdir, 255, pe->d_name);
            DIR *pd = opendir(pdir);
            if (!pd)
                continue;
            struct dirent *se;
            while ((se = readdir(pd)) != NULL && cJSON_GetArraySize(pcms) < 32) {
                if (strncmp(se->d_name, "sub", 3) != 0)
                    continue;
                char spath[1400], state[64] = "";
                snprintf(spath, sizeof(spath), "%s/%.*s/%.*s/status",
                         pdir, 255, pe->d_name, 255, se->d_name);
                FILE *sf = fopen(spath, "r");
                if (sf) {
                    char line[256];
                    while (fgets(line, sizeof(line), sf)) {
                        if (strncmp(line, "state:", 6) == 0) {
                            char *v = line + 6;
                            while (*v == ' ' || *v == '\t') v++;
                            snprintf(state, sizeof(state), "%s", v);
                            state[strcspn(state, "\r\n")] = '\0';
                        }
                    }
                    fclose(sf);
                }
                int rate = -1, period = -1, buffer = -1;
                snprintf(spath, sizeof(spath), "%s/%.*s/%.*s/hw_params",
                         pdir, 255, pe->d_name, 255, se->d_name);
                parse_alsa_params(spath, &rate, &period, &buffer);
                int is_xrun = state[0] &&
                    (strstr(state, "XRUN") || strstr(state, "xrun"));
                if (is_xrun)
                    xruns++;
                cJSON *pcm = cJSON_CreateObject();
                cJSON_AddStringToObject(pcm, "card", ce->d_name);
                cJSON_AddStringToObject(pcm, "pcm", pe->d_name);
                cJSON_AddStringToObject(pcm, "sub", se->d_name);
                cJSON_AddStringToObject(pcm, "state", state);
                if (rate >= 0) cJSON_AddNumberToObject(pcm, "rate", rate);
                else cJSON_AddNullToObject(pcm, "rate");
                if (period >= 0) cJSON_AddNumberToObject(pcm, "period_size", period);
                else cJSON_AddNullToObject(pcm, "period_size");
                if (buffer >= 0) cJSON_AddNumberToObject(pcm, "buffer_size", buffer);
                else cJSON_AddNullToObject(pcm, "buffer_size");
                cJSON_AddItemToArray(pcms, pcm);
            }
            closedir(pd);
        }
        closedir(cd);
    }
    closedir(as);
    cJSON_AddNumberToObject(o, "xruns", xruns);
    cJSON_AddItemToObject(o, "pcms", pcms);
    return o;
}

static int
write_text_atomic(const char *path, const char *text)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
        return -1;
    FILE *f = fopen(tmp, "w");
    if (!f)
        return -1;
    size_t len = strlen(text);
    int ok = fwrite(text, 1, len, f) == len;
    fflush(f);
    fsync(fileno(f));
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

struct perf_game_slot {
    char  id[128];
    char  name[128];
    char  version[64];
    pid_t pid;
    long  t0;
    int   have_t0;
};

static int
scan_perf_games(struct perf_game_slot *arr, int max)
{
    int count = 0;
    DIR *d = opendir("/data/games");
    if (!d)
        return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && count < max) {
        if (e->d_name[0] == '.')
            continue;
        char path[512];
        snprintf(path, sizeof(path), "/data/games/%s/manifest.json", e->d_name);
        FILE *f = fopen(path, "rb");
        if (!f)
            continue;
        char buf[8192];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        cJSON *m = cJSON_Parse(buf);
        if (!m)
            continue;
        const char *gid = jstr(m, "id");
        const char *name = jstr(m, "name");
        const char *ver = jstr(m, "version");
        if (gid && devd_game_id_valid(gid)) {
            memset(&arr[count], 0, sizeof(arr[count]));
            snprintf(arr[count].id, sizeof(arr[count].id), "%s", gid);
            snprintf(arr[count].name, sizeof(arr[count].name), "%s",
                     name ? name : gid);
            snprintf(arr[count].version, sizeof(arr[count].version), "%s",
                     ver ? ver : "");
            arr[count].pid = find_game_pid(gid);
            count++;
        }
        cJSON_Delete(m);
    }
    closedir(d);
    return count;
}

static void
op_perf(client_t *c, int id, cJSON *args)
{
    (void)args;
    devd_metrics_t shell_m;
    int have_shell = devd_metrics_latest("/data/log/shell-stderr.log",
                                          "shell", "shell", 1, &shell_m) == 0;

    const char *names[3] = { "playos-shell", "playos-compositor", "playos-overlay" };
    pid_t pids[3];
    long t0[3] = {0}, rss[3] = {0};
    for (int i = 0; i < 3; i++) {
        pids[i] = find_process(names[i]);
        if (pids[i] > 0)
            (void)proc_cpu_rss(pids[i], &t0[i], &rss[i]);
    }

    struct perf_game_slot games_s[16];
    int ngames = scan_perf_games(games_s, 16);
    for (int i = 0; i < ngames; i++) {
        if (games_s[i].pid > 0 &&
            proc_cpu_rss(games_s[i].pid, &games_s[i].t0, NULL) == 0)
            games_s[i].have_t0 = 1;
    }

    usleep(250 * 1000);
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0)
        hz = 100;

    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    if (have_shell) {
        add_metric_value(r, "fps_avg", &shell_m, DEVD_M_FPS_AVG, 1.0);
        if ((shell_m.have & DEVD_M_FRAME_MAX) && shell_m.frame_ms_max > 0.0)
            cJSON_AddNumberToObject(r, "fps_min", 1000.0 / shell_m.frame_ms_max);
        else
            cJSON_AddNullToObject(r, "fps_min");
        add_metric_value(r, "fps_1pct_low", &shell_m, DEVD_M_FPS_1PCT, 1.0);
        add_metric_value(r, "fps_0_1pct_low", &shell_m, DEVD_M_FPS_0_1PCT, 1.0);
        add_metric_value(r, "frame_ms_avg", &shell_m, DEVD_M_FRAME_AVG, 1.0);
        add_metric_value(r, "frame_ms_p50", &shell_m, DEVD_M_FRAME_P50, 1.0);
        add_metric_value(r, "frame_ms_p95", &shell_m, DEVD_M_FRAME_P95, 1.0);
        add_metric_value(r, "frame_ms_p99", &shell_m, DEVD_M_FRAME_P99, 1.0);
        add_metric_value(r, "frame_ms_max", &shell_m, DEVD_M_FRAME_MAX, 1.0);
        cJSON_AddStringToObject(r, "source",
                                shell_m.source_metrics ? "metrics" : "legacy");
        if (shell_m.scene[0])
            cJSON_AddStringToObject(r, "scene", shell_m.scene);
    } else {
        const char *keys[] = { "fps_avg", "fps_min", "fps_1pct_low",
                               "fps_0_1pct_low", "frame_ms_avg", "frame_ms_p50",
                               "frame_ms_p95", "frame_ms_p99", "frame_ms_max" };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
            cJSON_AddNullToObject(r, keys[i]);
        cJSON_AddNullToObject(r, "source");
    }

    cJSON *services = cJSON_CreateArray();
    for (int i = 0; i < 3; i++) {
        if (pids[i] <= 0)
            continue;
        long t1 = 0, rss1 = 0;
        if (proc_cpu_rss(pids[i], &t1, &rss1) != 0)
            continue;
        cJSON *svc = cJSON_CreateObject();
        cJSON_AddStringToObject(svc, "name", names[i] + 7);
        cJSON_AddNumberToObject(svc, "pid", pids[i]);
        cJSON_AddNumberToObject(svc, "cpu_percent",
            (double)(t1 - t0[i]) / (double)hz / 0.25 * 100.0);
        cJSON_AddNumberToObject(svc, "rss_kb", rss1);
        cJSON_AddItemToArray(services, svc);
    }
    cJSON_AddItemToObject(r, "services", services);

    cJSON *games = cJSON_CreateArray();
    for (int i = 0; i < ngames; i++) {
        cJSON *g = cJSON_CreateObject();
        cJSON_AddStringToObject(g, "id", games_s[i].id);
        cJSON_AddStringToObject(g, "name", games_s[i].name);
        cJSON_AddStringToObject(g, "version", games_s[i].version);
        int running = games_s[i].pid > 0;
        cJSON_AddBoolToObject(g, "running", running);
        cJSON_AddNumberToObject(g, "pid", running ? games_s[i].pid : 0);
        if (running && games_s[i].have_t0) {
            long t1 = 0, rss1 = 0;
            if (proc_cpu_rss(games_s[i].pid, &t1, &rss1) == 0) {
                cJSON_AddNumberToObject(g, "cpu_percent",
                    (double)(t1 - games_s[i].t0) / (double)hz / 0.25 * 100.0);
                cJSON_AddNumberToObject(g, "rss_kb", rss1);
            } else {
                cJSON_AddNullToObject(g, "cpu_percent");
                cJSON_AddNullToObject(g, "rss_kb");
            }
        } else {
            cJSON_AddNullToObject(g, "cpu_percent");
            cJSON_AddNullToObject(g, "rss_kb");
        }
        devd_metrics_t gm;
        int have_gm = 0;
        char glog[512];
        snprintf(glog, sizeof(glog), "/data/log/game-%s-stderr.log", games_s[i].id);
        if (devd_metrics_latest(glog, "game", "game", 0, &gm) == 0)
            have_gm = 1;
        else if (running &&
                 devd_metrics_latest("/data/log/compositor-stderr.log",
                                     "compositor", "game", 1, &gm) == 0)
            have_gm = 1;
        cJSON *gmj = have_gm ? metrics_summary_json(&gm) : NULL;
        if (gmj) cJSON_AddItemToObject(g, "metrics", gmj);
        else cJSON_AddNullToObject(g, "metrics");
        cJSON_AddItemToArray(games, g);
    }
    cJSON_AddItemToObject(r, "games", games);

    cJSON *gpu = build_gpu_json();
    cJSON_AddItemToObject(r, "gpu", gpu);

    cJSON *zones = build_thermal_zones_json();
    if (zones) cJSON_AddItemToObject(r, "thermal_zones", zones);
    else cJSON_AddNullToObject(r, "thermal_zones");

    char prof[32];
    cJSON *power = build_power_json(prof, sizeof(prof));
    cJSON_AddItemToObject(r, "power", power);
    cJSON_AddStringToObject(r, "performance_profile", prof);

    cJSON *audio = build_audio_json();
    if (audio) cJSON_AddItemToObject(r, "audio", audio);
    else cJSON_AddNullToObject(r, "audio");

    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

/* ── Sprint 63: profile report capture ────────────────────────────── */

static cJSON *
build_sensors_json(void)
{
    cJSON *s = cJSON_CreateObject();
    cJSON_AddItemToObject(s, "gpu", build_gpu_json());
    cJSON *zones = build_thermal_zones_json();
    if (zones) cJSON_AddItemToObject(s, "thermal_zones", zones);
    else cJSON_AddNullToObject(s, "thermal_zones");
    char prof[32];
    cJSON_AddItemToObject(s, "power", build_power_json(prof, sizeof(prof)));
    cJSON *audio = build_audio_json();
    if (audio) cJSON_AddItemToObject(s, "audio", audio);
    else cJSON_AddNullToObject(s, "audio");
    return s;
}

static cJSON *
build_profile_context(const char *perf_profile)
{
    cJSON *ctx = cJSON_CreateObject();
    if (g_device_id[0])
        cJSON_AddStringToObject(ctx, "device_id", g_device_id);
    else
        cJSON_AddNullToObject(ctx, "device_id");

    char model[128] = "unknown";
    if (read_file("/sys/class/dmi/id/product_name", model, sizeof(model)) == 0)
        model[strcspn(model, "\r\n")] = '\0';
    cJSON_AddStringToObject(ctx, "model", model);

    if (access("/etc/playos/build-info", R_OK) == 0) {
        char ver[64] = "unknown", spec[64] = "unknown", shellv[64] = "unknown";
        read_key("/etc/playos/build-info", "PLAYOS_VERSION", ver, sizeof(ver));
        read_key("/etc/playos/build-info", "PLAYOS_SPEC_COMMIT", spec, sizeof(spec));
        read_key("/etc/playos/build-info", "PLAYOS_SHELL_COMMIT", shellv, sizeof(shellv));
        cJSON *bi = cJSON_CreateObject();
        cJSON_AddStringToObject(bi, "version", ver);
        cJSON_AddStringToObject(bi, "spec", spec);
        cJSON_AddStringToObject(bi, "shell", shellv);
        cJSON_AddItemToObject(ctx, "image", bi);
    } else {
        cJSON_AddNullToObject(ctx, "image");
    }

    {
        char pid[64], pname[128] = "", pcolor[32] = "";
        int guest;
        devd_active_profile_id(pid, sizeof(pid));
        guest = strcmp(pid, "guest") == 0;
        if (!guest)
            (void)devd_profile_lookup(pid, pname, sizeof(pname), pcolor, sizeof(pcolor));
        cJSON *prof = cJSON_CreateObject();
        cJSON_AddStringToObject(prof, "id", pid);
        cJSON_AddStringToObject(prof, "name",
                                guest ? "Guest" : (pname[0] ? pname : pid));
        cJSON_AddStringToObject(prof, "color",
                                guest ? "slate" : (pcolor[0] ? pcolor : "blue"));
        cJSON_AddBoolToObject(prof, "guest", guest);
        cJSON_AddItemToObject(ctx, "profile", prof);
    }
    cJSON_AddStringToObject(ctx, "performance_profile", perf_profile);
    char pp[32];
    cJSON_AddItemToObject(ctx, "power", build_power_json(pp, sizeof(pp)));
    return ctx;
}

#define PROFILE_MAX_SCENES 16

struct profile_scene_obs {
    char scene[33];
    devd_metrics_t metrics;
};

static cJSON *
build_profile_summary(devd_metrics_t latest[3], int have[3],
                      double max_temp, double peak_cpu,
                      const struct profile_scene_obs *scene_obs,
                      int scene_count)
{
    cJSON *sum = cJSON_CreateObject();
    static const char *const roles[3] = { "shell", "game", "overlay" };
    for (int i = 0; i < 3; i++) {
        if (!have[i])
            continue;
        cJSON *m = metrics_summary_json(&latest[i]);
        if (m)
            cJSON_AddItemToObject(sum, roles[i], m);
    }
    if (scene_obs && scene_count > 0) {
        const struct profile_scene_obs *order[PROFILE_MAX_SCENES];
        cJSON *scenes_obj = cJSON_CreateObject();

        if (scene_count > PROFILE_MAX_SCENES)
            scene_count = PROFILE_MAX_SCENES;
        for (int i = 0; i < scene_count; i++)
            order[i] = &scene_obs[i];
        for (int i = 0; i < scene_count; i++) {
            for (int j = i + 1; j < scene_count; j++) {
                if (strcmp(order[j]->scene, order[i]->scene) < 0) {
                    const struct profile_scene_obs *tmp = order[i];
                    order[i] = order[j];
                    order[j] = tmp;
                }
            }
        }
        for (int i = 0; i < scene_count; i++) {
            cJSON *sm = metrics_summary_json(&order[i]->metrics);
            if (sm)
                cJSON_AddItemToObject(scenes_obj, order[i]->scene, sm);
        }
        if (cJSON_GetArraySize(scenes_obj) > 0)
            cJSON_AddItemToObject(sum, "scenes", scenes_obj);
        else
            cJSON_Delete(scenes_obj);
    }
    if (max_temp >= 0.0)
        cJSON_AddNumberToObject(sum, "max_gpu_temp_c", max_temp);
    else
        cJSON_AddNullToObject(sum, "max_gpu_temp_c");
    if (peak_cpu >= 0.0)
        cJSON_AddNumberToObject(sum, "cpu_percent", peak_cpu);
    else
        cJSON_AddNullToObject(sum, "cpu_percent");
    return sum;
}

static void
profile_retention_prune(void)
{
    DIR *d = opendir(DEVD_REPORTS);
    if (!d)
        return;
    struct ent { char name[128]; time_t mt; } ents[256];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < 256) {
        if (strncmp(e->d_name, "p-", 2) != 0 || strstr(e->d_name, ".json") == NULL)
            continue;
        char p[512];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", DEVD_REPORTS, e->d_name);
        if (stat(p, &st) != 0)
            continue;
        snprintf(ents[n].name, sizeof(ents[n].name), "%.*s", 127, e->d_name);
        ents[n].mt = st.st_mtime;
        n++;
    }
    closedir(d);
    /* Simple selection sort descending by mtime. */
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (ents[j].mt > ents[i].mt) {
                struct ent tmp = ents[i];
                ents[i] = ents[j];
                ents[j] = tmp;
            }
        }
    }
    for (int i = 20; i < n; i++) {
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", DEVD_REPORTS, ents[i].name);
        unlink(p);
        char csv[512];
        snprintf(csv, sizeof(csv), "%s/%.*s.csv",
                 DEVD_REPORTS,
                 (int)(strlen(ents[i].name) - 5), ents[i].name);
        unlink(csv);
    }
}

static void
op_profile(client_t *c, int id, cJSON *args)
{
    int duration = jint(args, "duration_ms", 10000);
    if (duration < 1000)
        duration = 1000;
    if (duration > 300000)
        duration = 300000;
    const char *label_in = jstr(args, "label");
    char label[128] = "";
    if (label_in)
        snprintf(label, sizeof(label), "%.127s", label_in);

    int want[3] = { 1, 1, 1 };
    cJSON *targets = cJSON_GetObjectItemCaseSensitive(args, "targets");
    if (targets) {
        if (!cJSON_IsArray(targets)) {
            send_error(c, id, "bad_request", "targets must be an array");
            return;
        }
        want[0] = want[1] = want[2] = 0;
        cJSON *it;
        cJSON_ArrayForEach(it, targets) {
            if (!cJSON_IsString(it) || !it->valuestring) {
                send_error(c, id, "bad_request", "invalid targets entry");
                return;
            }
            if (strcmp(it->valuestring, "shell") == 0) want[0] = 1;
            else if (strcmp(it->valuestring, "game") == 0) want[1] = 1;
            else if (strcmp(it->valuestring, "overlay") == 0) want[2] = 1;
            else {
                send_error(c, id, "bad_request", "invalid targets entry");
                return;
            }
        }
    }

    if (mkdir_p(DEVD_REPORTS) != 0) {
        send_error(c, id, "internal", "cannot create reports dir");
        return;
    }

    char report_id[64];
    time_t now_epoch = time(NULL);
    snprintf(report_id, sizeof(report_id), "p-%ld-%u", (long)now_epoch,
             ++g_report_seq);
    char json_path[256], csv_path[256], json_tmp[300], csv_tmp[300];
    snprintf(json_path, sizeof(json_path), "%s/%s.json", DEVD_REPORTS, report_id);
    snprintf(csv_path, sizeof(csv_path), "%s/%s.csv", DEVD_REPORTS, report_id);
    snprintf(json_tmp, sizeof(json_tmp), "%s.tmp", json_path);
    snprintf(csv_tmp, sizeof(csv_tmp), "%s.tmp", csv_path);

    FILE *csv = fopen(csv_tmp, "w");
    if (!csv) {
        send_error(c, id, "internal", "cannot open CSV report");
        return;
    }
    fputs("t_ms,role,fps_avg,fps_1pct_low,frame_ms_p95,cpu_percent,gpu_busy,gpu_temp_c\n", csv);

    cJSON *sensors_before = build_sensors_json();
    cJSON *series = cJSON_CreateArray();

    devd_metrics_t latest[3];
    int have[3] = { 0, 0, 0 };
    memset(latest, 0, sizeof(latest));
    static const char *const roles[3] = { "shell", "game", "overlay" };

    char running_gid[128] = "";
    int have_running_game = find_running_game(running_gid, sizeof(running_gid));

    pid_t sample_pids[4] = { 0, 0, 0, 0 };
    const char *cpu_names[4] = { "shell", "compositor", "overlay", "game" };
    sample_pids[0] = find_process("playos-shell");
    sample_pids[1] = find_process("playos-compositor");
    sample_pids[2] = find_process("playos-overlay");
    sample_pids[3] = have_running_game ? find_game_pid(running_gid) : 0;
    long cpu_prev[4] = { 0, 0, 0, 0 };
    int cpu_have_prev[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < 4; i++) {
        if (sample_pids[i] > 0 &&
            proc_cpu_rss(sample_pids[i], &cpu_prev[i], NULL) == 0)
            cpu_have_prev[i] = 1;
    }
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0)
        hz = 100;

    double start_ms = now_monotonic_ms();
    double prev_ms = start_ms;
    double max_temp = -1.0;
    double peak_cpu = -1.0;
    int sample_count = 0;
    struct profile_scene_obs scene_obs[PROFILE_MAX_SCENES];
    int scene_count = 0;

    memset(scene_obs, 0, sizeof(scene_obs));

    for (;;) {
        double now_ms = now_monotonic_ms();
        long long t_ms = (long long)(now_ms - start_ms);
        double dt_s = (now_ms - prev_ms) / 1000.0;

        devd_metrics_t m;
        if (want[0] && devd_metrics_latest("/data/log/shell-stderr.log",
                                           "shell", "shell", 1, &m) == 0) {
            latest[0] = m; have[0] = 1;
        }
        if (want[1] && have_running_game) {
            char glog[512];
            snprintf(glog, sizeof(glog), "/data/log/game-%s-stderr.log", running_gid);
            int got = 0;
            if (devd_metrics_latest(glog, "game", "game", 0, &m) == 0) {
                latest[1] = m; have[1] = 1; got = 1;
            }
            if (!got && devd_metrics_latest("/data/log/compositor-stderr.log",
                                            "compositor", "game", 1, &m) == 0) {
                latest[1] = m; have[1] = 1;
            }
        }
        if (want[2] && devd_metrics_latest("/data/log/compositor-stderr.log",
                                           "compositor", "overlay", 0, &m) == 0) {
            latest[2] = m; have[2] = 1;
        }
        if (want[0] && have[0] && latest[0].scene[0]) {
            int si = -1;
            for (int i = 0; i < scene_count; i++) {
                if (strcmp(scene_obs[i].scene, latest[0].scene) == 0) {
                    si = i;
                    break;
                }
            }
            if (si < 0 && scene_count < PROFILE_MAX_SCENES) {
                si = scene_count++;
                snprintf(scene_obs[si].scene, sizeof(scene_obs[si].scene),
                         "%s", latest[0].scene);
            }
            if (si >= 0)
                scene_obs[si].metrics = latest[0];
        }

        cJSON *sample = cJSON_CreateObject();
        cJSON_AddNumberToObject(sample, "t_ms", (double)t_ms);
        cJSON *sroles = cJSON_CreateObject();
        for (int i = 0; i < 3; i++) {
            if (!have[i])
                continue;
            cJSON *sm = metrics_summary_json(&latest[i]);
            if (sm)
                cJSON_AddItemToObject(sroles, roles[i], sm);
        }
        cJSON_AddItemToObject(sample, "roles", sroles);

        cJSON *cpu = cJSON_CreateObject();
        for (int i = 0; i < 4; i++) {
            int have_cpu = 0;
            double pct = 0.0;
            if (sample_pids[i] > 0 && cpu_have_prev[i]) {
                long t1 = 0;
                if (proc_cpu_rss(sample_pids[i], &t1, NULL) == 0) {
                    if (dt_s > 0.0) {
                        pct = (double)(t1 - cpu_prev[i]) / (double)hz / dt_s * 100.0;
                        if (pct < 0.0) pct = 0.0;
                        have_cpu = 1;
                        if (pct > peak_cpu)
                            peak_cpu = pct;
                    }
                    cpu_prev[i] = t1;
                }
            }
            if (have_cpu) cJSON_AddNumberToObject(cpu, cpu_names[i], pct);
            else cJSON_AddNullToObject(cpu, cpu_names[i]);
        }
        cJSON_AddItemToObject(sample, "cpu", cpu);

        cJSON *gpu = build_gpu_json();
        double temp = -1.0;
        cJSON *temp_v = cJSON_GetObjectItemCaseSensitive(gpu, "temp_c");
        if (cJSON_IsNumber(temp_v)) {
            temp = temp_v->valuedouble;
            if (temp > max_temp) max_temp = temp;
        }
        cJSON *sample_temp = NULL;
        if (temp >= 0.0) sample_temp = cJSON_CreateNumber(temp);
        else sample_temp = cJSON_CreateNull();
        cJSON_AddItemToObject(sample, "temp_c", sample_temp);
        cJSON_AddItemToObject(sample, "gpu", gpu);
        cJSON_AddItemToArray(series, sample);

        /* CSV rows for each role present in the sample. */
        for (int i = 0; i < 3; i++) {
            if (!have[i])
                continue;
            double fps = latest[i].have & DEVD_M_FPS_AVG ? latest[i].fps_avg : NAN;
            double low = latest[i].have & DEVD_M_FPS_1PCT ? latest[i].fps_1pct_low : NAN;
            double p95 = latest[i].have & DEVD_M_FRAME_P95 ? latest[i].frame_ms_p95 : NAN;
            cJSON *cv = cJSON_GetObjectItemCaseSensitive(cpu, roles[i]);
            double cpuv = cJSON_IsNumber(cv) ? cv->valuedouble : NAN;
            cJSON *gb = cJSON_GetObjectItemCaseSensitive(gpu, "busy_percent");
            double gbv = cJSON_IsNumber(gb) ? gb->valuedouble : NAN;
            fprintf(csv, "%lld,%s,", t_ms, roles[i]);
            if (fps == fps) fprintf(csv, "%.2f", fps);
            fputc(',', csv);
            if (low == low) fprintf(csv, "%.2f", low);
            fputc(',', csv);
            if (p95 == p95) fprintf(csv, "%.2f", p95);
            fputc(',', csv);
            if (cpuv == cpuv) fprintf(csv, "%.2f", cpuv);
            fputc(',', csv);
            if (gbv == gbv) fprintf(csv, "%.0f", gbv);
            fputc(',', csv);
            if (temp >= 0.0) fprintf(csv, "%.0f", temp);
            fputc('\n', csv);
        }
        sample_count++;
        prev_ms = now_ms;

        double elapsed = now_ms - start_ms;
        if (elapsed >= (double)duration)
            break;
        double remain = (double)duration - elapsed;
        if (remain > 1000.0)
            remain = 1000.0;
        usleep((useconds_t)(remain * 1000.0));
    }

    fflush(csv);
    fsync(fileno(csv));
    if (fclose(csv) != 0 || rename(csv_tmp, csv_path) != 0) {
        unlink(csv_tmp);
        send_error(c, id, "internal", "cannot write CSV report");
        cJSON_Delete(series);
        cJSON_Delete(sensors_before);
        return;
    }

    char profile_name[32];
    (void)build_power_json(profile_name, sizeof(profile_name));
    cJSON *sensors_after = build_sensors_json();
    cJSON *summary = build_profile_summary(latest, have, max_temp, peak_cpu,
                                            scene_obs, scene_count);

    cJSON *report = cJSON_CreateObject();
    cJSON_AddNumberToObject(report, "v", 1);
    cJSON_AddStringToObject(report, "kind", "profile_report");
    cJSON_AddStringToObject(report, "report_id", report_id);
    {
        time_t now = time(NULL);
        struct tm tm;
        char stamp[64] = "";
        gmtime_r(&now, &tm);
        strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tm);
        cJSON_AddStringToObject(report, "created_utc", stamp);
    }
    cJSON_AddItemToObject(report, "context", build_profile_context(profile_name));
    cJSON_AddStringToObject(report, "label", label);
    cJSON_AddNumberToObject(report, "duration_ms", duration);
    cJSON_AddItemToObject(report, "summary", cJSON_Duplicate(summary, 1));
    cJSON_AddItemToObject(report, "series", series);
    cJSON_AddItemToObject(report, "sensors_before", sensors_before);
    cJSON_AddItemToObject(report, "sensors_after", sensors_after);
    cJSON *meth = cJSON_CreateObject();
    cJSON_AddNumberToObject(meth, "window_ms", duration);
    cJSON_AddNumberToObject(meth, "samples", sample_count);
    cJSON_AddNumberToObject(meth, "warmup_ms", 0);
    cJSON_AddNumberToObject(meth, "repeats", 1);
    cJSON_AddItemToObject(report, "methodology", meth);

    char *json_text = cJSON_PrintUnformatted(report);
    cJSON_Delete(report);
    if (!json_text) {
        unlink(csv_path);
        cJSON_Delete(summary);
        send_error(c, id, "internal", "cannot serialize report");
        return;
    }
    int wr = write_text_atomic(json_path, json_text);
    cJSON_free(json_text);
    if (wr != 0) {
        unlink(csv_path);
        cJSON_Delete(summary);
        send_error(c, id, "internal", "cannot write report");
        return;
    }
    profile_retention_prune();

    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "report_id", report_id);
    {
        char rel[128];
        snprintf(rel, sizeof(rel), "reports/%s.json", report_id);
        cJSON_AddStringToObject(r, "path", rel);
        snprintf(rel, sizeof(rel), "reports/%s.csv", report_id);
        cJSON_AddStringToObject(r, "csv_path", rel);
    }
    cJSON_AddNumberToObject(r, "duration_ms", duration);
    cJSON_AddItemToObject(r, "summary", summary);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
    log_line("profile report=%s duration=%d samples=%d", report_id, duration, sample_count);
}

/* ── Sprint 44: screen stream ─────────────────────────────────────── */

static double
mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void
op_screen_stream(client_t *c, int id, cJSON *args)
{
    int fps = jint(args, "fps", 2);
    int seconds = jint(args, "seconds", 10);
    if (fps < 1) fps = 1;
    if (fps > 2) fps = 2;
    if (seconds < 1) seconds = 1;
    if (seconds > 60) seconds = 60;

    stream_stop(c);
    c->stream_screen = 1;
    c->screen_fps = fps;
    c->screen_until = mono_now() + seconds;
    c->screen_next = mono_now();
    c->screen_frames = 0;
    c->screen_dropped = 0;
    snprintf(c->stream_id, sizeof(c->stream_id), "s-%u", ++g_stream_seq);

    cJSON *o = response(id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "stream_id", c->stream_id);
    cJSON_AddNumberToObject(r, "fps", fps);
    cJSON_AddNumberToObject(r, "seconds", seconds);
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
}

static void
screen_stream_pump(client_t *c)
{
    if (!c->stream_screen)
        return;
    double now = mono_now();
    if (now >= c->screen_until) {
        cJSON *ev = cJSON_CreateObject();
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(ev, "v", 1);
        cJSON_AddStringToObject(ev, "event", "screen_end");
        cJSON_AddStringToObject(d, "stream_id", c->stream_id);
        cJSON_AddNumberToObject(d, "frames", c->screen_frames);
        cJSON_AddNumberToObject(d, "dropped", c->screen_dropped);
        cJSON_AddItemToObject(ev, "data", d);
        send_json(c, ev);
        stream_stop(c);
        return;
    }
    if (now < c->screen_next)
        return;

    char rel[300], hash[65] = "";
    int w = 0, h = 0;
    long size = 0;
    if (screenshot_one(1000, rel, sizeof(rel), hash, sizeof(hash),
                       &w, &h, &size) != 0) {
        c->screen_dropped++;
        c->screen_next = now + 1.0 / (double)c->screen_fps;
        return;
    }

    char full[512];
    if (devd_find_screenshot(strrchr(rel, '/') + 1, full, sizeof(full)) != 0)
        return;
    int fd = open(full, O_RDONLY | O_CLOEXEC);
    unsigned char *png = NULL;
    if (fd >= 0 && size > 0 && size <= 2 * 1024 * 1024) {
        png = malloc((size_t)size);
        if (png && read(fd, png, (size_t)size) != size) {
            free(png);
            png = NULL;
        }
        close(fd);
    } else if (fd >= 0) {
        close(fd);
    }
    unlink(full);

    if (!png) {
        c->screen_dropped++;
        c->screen_next = now + 1.0 / (double)c->screen_fps;
        return;
    }

    char *b64 = devd_base64_encode(png, (size_t)size);
    free(png);
    if (!b64) {
        c->screen_dropped++;
        c->screen_next = now + 1.0 / (double)c->screen_fps;
        return;
    }

    cJSON *ev = cJSON_CreateObject();
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(ev, "v", 1);
    cJSON_AddStringToObject(ev, "event", "screen_frame");
    cJSON_AddStringToObject(d, "stream_id", c->stream_id);
    cJSON_AddNumberToObject(d, "index", c->screen_frames);
    cJSON_AddNumberToObject(d, "width", w);
    cJSON_AddNumberToObject(d, "height", h);
    cJSON_AddStringToObject(d, "sha256", hash);
    cJSON_AddStringToObject(d, "image", b64);
    cJSON_AddItemToObject(ev, "data", d);
    send_json(c, ev);
    free(b64);

    c->screen_frames++;
    c->screen_next = now + 1.0 / (double)c->screen_fps;
}

/* ── request dispatch ──────────────────────────────────────────────── */

/* ── Sprint 48: Wi-Fi profiles ──────────────────────────────────────
 * status  — relay NetworkStatus to playos-net
 * saved   — list stored SSIDs straight from /data/config/network (root-only,
 *           and the PSK is never read out)
 * forget  — relay ForgetNetwork so the daemon also updates its own state */
static void
op_wifi(client_t *c, int id, cJSON *args)
{
    const char *action = jstr(args, "action");
    cJSON *o, *r;

    if (!action || strcmp(action, "status") == 0) {
        char *reply = NULL;
        int fd = ctrl_open();
        if (fd < 0) {
            send_error(c, id, "internal", "control socket unavailable");
            return;
        }
        if (ctrl_send(fd, "{\"v\":1,\"type\":\"NetworkStatus\"}") != 0 ||
            ctrl_recv(fd, &reply) <= 0) {
            close(fd);
            free(reply);
            send_error(c, id, "internal", "network status failed");
            return;
        }
        close(fd);

        cJSON *root = cJSON_Parse(reply);
        free(reply);
        if (!root) {
            send_error(c, id, "internal", "bad network reply");
            return;
        }
        o = response(id);
        r = cJSON_CreateObject();
        {
            const char *v;
            v = jstr(root, "state");
            cJSON_AddStringToObject(r, "state", v ? v : "");
            v = jstr(root, "ssid");
            cJSON_AddStringToObject(r, "ssid", v ? v : "");
            v = jstr(root, "ip");
            cJSON_AddStringToObject(r, "ip", v ? v : "");
        }
        cJSON_AddNumberToObject(r, "signal_dbm", jint(root, "signal_dbm", 0));
        cJSON_AddItemToObject(o, "result", r);
        send_json(c, o);
        cJSON_Delete(root);
        return;
    }

    if (strcmp(action, "saved") == 0) {
        const char *dir = "/data/config/network";
        DIR *d = opendir(dir);
        struct dirent *e;
        cJSON *arr = cJSON_CreateArray();

        if (!arr) {
            send_error(c, id, "internal", "out of memory");
            return;
        }
        if (d) {
            while ((e = readdir(d)) != NULL) {
                char path[512];
                FILE *f;
                char body[1024];
                size_t n;
                cJSON *p, *ssid;

                if (e->d_name[0] == '.' || !strstr(e->d_name, ".json"))
                    continue;
                snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
                f = fopen(path, "r");
                if (!f)
                    continue;
                n = fread(body, 1, sizeof(body) - 1, f);
                fclose(f);
                body[n] = '\0';
                p = cJSON_Parse(body);
                if (!p)
                    continue;
                ssid = cJSON_GetObjectItemCaseSensitive(p, "ssid");
                if (cJSON_IsString(ssid) && ssid->valuestring)
                    cJSON_AddItemToArray(arr, cJSON_CreateString(ssid->valuestring));
                cJSON_Delete(p);
            }
            closedir(d);
        }
        o = response(id);
        r = cJSON_CreateObject();
        cJSON_AddItemToObject(r, "saved", arr);
        cJSON_AddItemToObject(o, "result", r);
        send_json(c, o);
        return;
    }

    if (strcmp(action, "forget") == 0) {
        const char *ssid = jstr(args, "ssid");
        char body[256];
        char *reply = NULL;

        if (!ssid || !ssid[0]) {
            send_error(c, id, "bad_request", "ssid required");
            return;
        }
        snprintf(body, sizeof(body),
                 "{\"v\":1,\"type\":\"ForgetNetwork\",\"ssid\":\"%s\"}", ssid);

        int fd = ctrl_open();
        if (fd < 0) {
            send_error(c, id, "internal", "control socket unavailable");
            return;
        }
        if (ctrl_send(fd, body) != 0 || ctrl_recv(fd, &reply) <= 0) {
            close(fd);
            free(reply);
            send_error(c, id, "internal", "forget failed");
            return;
        }
        close(fd);

        int failed = (reply && strstr(reply, "ForgetNetworkError") != NULL);
        free(reply);
        o = response(id);
        r = cJSON_CreateObject();
        cJSON_AddStringToObject(r, "ssid", ssid);
        cJSON_AddBoolToObject(r, "forgot", !failed);
        cJSON_AddItemToObject(o, "result", r);
        send_json(c, o);
        return;
    }

    send_error(c, id, "bad_request", "unknown wifi action");
}

/* ── Sprint 47: system time (ADR-0017) ──────────────────────────────
 * Thin wrapper over init's TimeStatus/SyncClock/SetClock. The device clock is
 * init's, and devd must not reimplement the contract. `set` takes
 * args.epoch; `sync` forces a round and waits for the result. */
static void
op_time(client_t *c, int id, const char *action, cJSON *args)
{
    char body[160];
    char *reply = NULL;
    cJSON *root = NULL;
    cJSON *o, *r;

    if (action && strcmp(action, "sync") == 0) {
        snprintf(body, sizeof(body), "{\"v\":1,\"type\":\"SyncClock\",\"force\":1}");
    } else if (action && strcmp(action, "set") == 0) {
        cJSON *a = cJSON_GetObjectItemCaseSensitive(args, "epoch");
        if (!cJSON_IsNumber(a)) {
            send_error(c, id, "bad_request", "epoch required");
            return;
        }
        snprintf(body, sizeof(body),
                 "{\"v\":1,\"type\":\"SetClock\",\"epoch\":%lld}",
                 (long long)a->valuedouble);
    } else {
        snprintf(body, sizeof(body), "{\"v\":1,\"type\":\"TimeStatus\"}");
    }

    int fd = ctrl_open();
    if (fd < 0) {
        send_error(c, id, "internal", "control socket unavailable");
        return;
    }
    if (ctrl_send(fd, body) != 0 || ctrl_recv(fd, &reply) <= 0) {
        close(fd);
        free(reply);
        send_error(c, id, "internal", "control request failed");
        return;
    }
    close(fd);

    root = cJSON_Parse(reply);
    free(reply);
    if (!root) {
        send_error(c, id, "internal", "bad control reply");
        return;
    }

    o = response(id);
    r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "synced", jbool(root, "synced", 0));
    cJSON_AddBoolToObject(r, "pending", jbool(root, "pending", 0));
    {
        const char *src = jstr(root, "source");
        cJSON_AddStringToObject(r, "source", src ? src : "none");
    }
    cJSON_AddNumberToObject(r, "at", (double)jint(root, "at", 0));
    cJSON_AddNumberToObject(r, "last_sync", (double)jint(root, "last_sync", 0));
    {
        /* May exceed 2^31 after a large correction (e.g. a dead firmware
         * clock); cJSON holds it as a double, which is exact below 2^53. */
        cJSON *off = cJSON_GetObjectItemCaseSensitive(root, "offset_ms");
        cJSON_AddNumberToObject(r, "offset_ms",
                                cJSON_IsNumber(off) ? off->valuedouble : 0);
    }
    {
        const char *reason = jstr(root, "reason");
        if (reason)
            cJSON_AddStringToObject(r, "reason", reason);
        else
            cJSON_AddNullToObject(r, "reason");
    }
    cJSON_AddItemToObject(o, "result", r);
    send_json(c, o);
    cJSON_Delete(root);
}

static void
process_line(client_t *c, char *line)
{
    cJSON *root = cJSON_ParseWithLength(line, strlen(line));
    cJSON *args;
    int id = 0;
    const char *op;

    if (!cJSON_IsObject(root)) {
        send_error(c, 0, "bad_request", "frame must be an object");
        cJSON_Delete(root);
        return;
    }
    id = jint(root, "id", 0);
    if (jint(root, "v", 0) != 1) {
        send_error(c, id, "unsupported", "envelope version must be 1");
        cJSON_Delete(root);
        return;
    }
    op = jstr(root, "op");
    args = cJSON_GetObjectItemCaseSensitive(root, "args");
    if (!cJSON_IsObject(args))
        args = NULL;

    if (!op) {
        send_error(c, id, "bad_request", "missing op");
    } else if (strcmp(op, "hello") == 0) {
        op_hello(c, id, args);
    } else if (!c->authed) {
        send_error(c, id, "unauthorized", "hello required");
    } else if (strcmp(op, "doctor") == 0) {
        op_doctor(c, id);
    } else if (strcmp(op, "device_profile") == 0) {
        op_device_profile(c, id);
    } else if (strcmp(op, "status") == 0) {
        op_status(c, id);
    } else if (strncmp(op, "push_", 5) == 0) {
        if (!args) { send_error(c, id, "bad_request", "missing args"); }
        else op_push(c, id, op, args);
    } else if (strcmp(op, "hotswap") == 0) {
        op_hotswap(c, id, args);
    } else if (strcmp(op, "rollback") == 0) {
        op_rollback(c, id, args);
    } else if (strcmp(op, "restart") == 0) {
        op_restart(c, id, args);
    } else if (strcmp(op, "screenshot") == 0) {
        op_screenshot(c, id, args);
    } else if (strcmp(op, "download") == 0) {
        op_download(c, id, args);
    } else if (strcmp(op, "logs") == 0) {
        op_logs(c, id, args);
    } else if (strcmp(op, "logs_stop") == 0) {
        op_logs_stop(c, id, args);
    } else if (strcmp(op, "bench") == 0) {
        op_bench(c, id, args);
    } else if (strcmp(op, "update") == 0) {
        if (!args) { send_error(c, id, "bad_request", "missing args"); }
        else op_update(c, id, args);
    } else if (strcmp(op, "reboot") == 0) {
        op_reboot(c, id, args);
    } else if (strcmp(op, "display") == 0) {
        op_display(c, id, args);
    } else if (strcmp(op, "display_set") == 0) {
        op_display_set(c, id, args);
    } else if (strcmp(op, "config") == 0) {
        op_config(c, id, args);
    } else if (strcmp(op, "config_set") == 0) {
        op_config_set(c, id, args);
    } else if (strcmp(op, "games") == 0) {
        op_games(c, id, args);
    } else if (strcmp(op, "games_launch") == 0) {
        if (!args) { send_error(c, id, "bad_request", "missing args"); }
        else op_games_launch(c, id, args);
    } else if (strcmp(op, "games_terminate") == 0) {
        op_games_terminate(c, id, args);
    } else if (strcmp(op, "games_deploy") == 0) {
        if (!args) { send_error(c, id, "bad_request", "missing args"); }
        else op_games_deploy(c, id, args);
    } else if (strcmp(op, "slots") == 0) {
        op_slots(c, id, args);
    } else if (strcmp(op, "slots_rollback") == 0) {
        op_slots_rollback(c, id, args);
    } else if (strcmp(op, "input_attach") == 0) {
        op_input_attach(c, id, args);
    } else if (strcmp(op, "input_destroy") == 0) {
        op_input_destroy(c, id, args);
    } else if (strcmp(op, "input") == 0) {
        if (!args) { send_error(c, id, "bad_request", "missing args"); }
        else op_input(c, id, args);
    } else if (strcmp(op, "input_seq") == 0) {
        if (!args) { send_error(c, id, "bad_request", "missing args"); }
        else op_input_seq(c, id, args);
    } else if (strcmp(op, "crashes") == 0) {
        op_crashes(c, id, args);
    } else if (strcmp(op, "perf") == 0) {
        op_perf(c, id, args);
    } else if (strcmp(op, "profile") == 0) {
        if (!args) { send_error(c, id, "bad_request", "missing args"); }
        else op_profile(c, id, args);
    } else if (strcmp(op, "screen_stream") == 0) {
        if (!args) { send_error(c, id, "bad_request", "missing args"); }
        else op_screen_stream(c, id, args);
    } else if (strcmp(op, "time") == 0) {
        op_time(c, id, NULL, args);
    } else if (strcmp(op, "time_sync") == 0) {
        op_time(c, id, "sync", args);
    } else if (strcmp(op, "time_set") == 0) {
        if (!args) { send_error(c, id, "bad_request", "missing args"); }
        else op_time(c, id, "set", args);
    } else if (strcmp(op, "wifi") == 0) {
        if (!args) { send_error(c, id, "bad_request", "missing args"); }
        else op_wifi(c, id, args);
    } else {
        send_error(c, id, "unsupported", "unknown op");
    }
    cJSON_Delete(root);
}

/* ── client I/O ────────────────────────────────────────────────────── */

static void
client_close(client_t *c)
{
    if (c->fd >= 0)
        upload_detach(c->fd);
    stream_stop(c);
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
    c->authed = 0;
    c->close_after = 0;
    c->len = 0;
    c->auth_failures = 0;
}

static void
client_read_raw(client_t *c)
{
    ssize_t n = recv(c->fd, c->buf + c->len, sizeof(c->buf) - c->len, 0);
    if (n <= 0) {
        client_close(c);
        return;
    }
    c->len += (size_t)n;

    for (;;) {
        if (c->len < 12)
            break;
        uint32_t len;
        uint64_t off;
        memcpy(&len, c->buf, 4);
        memcpy(&off, c->buf + 4, 8);
        if (len > DEVD_MAX_RAW) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "v", 1);
            cJSON_AddBoolToObject(o, "ok", 0);
            cJSON_AddStringToObject(o, "error", "frame_too_large");
            send_json(c, o);
            c->raw_upload = 0;
            client_close(c);
            return;
        }
        if (c->len < 12 + (size_t)len)
            break;

        if (len == 0) {
            c->raw_upload = 0;
            cJSON *resp = cJSON_CreateObject();
            int rc = upload_finish(resp);
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "v", 1);
            if (rc == 0) {
                cJSON_AddBoolToObject(o, "raw_end", 1);
                cJSON_AddItemToObject(o, "result", resp);
            } else {
                cJSON_Delete(resp);
                cJSON_AddBoolToObject(o, "raw_end", 1);
                cJSON_AddBoolToObject(o, "ok", 0);
                cJSON_AddStringToObject(o, "error",
                                        rc == -3 ? "verify_failed" : "bad_request");
            }
            send_json(c, o);
            memmove(c->buf, c->buf + 12, c->len - 12);
            c->len -= 12;
            continue;
        }

        int rc = upload_write_chunk_data(c->buf + 12, len, (off_t)off);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "v", 1);
        cJSON_AddBoolToObject(o, "raw_ack", 1);
        if (rc == 0) {
            cJSON_AddNumberToObject(o, "received", (double)len);
        } else {
            cJSON_AddBoolToObject(o, "ok", 0);
            cJSON_AddStringToObject(o, "error", rc == -2 ? "conflict" : "bad_chunk");
        }
        send_json(c, o);
        memmove(c->buf, c->buf + 12 + len, c->len - 12 - len);
        c->len -= 12 + len;
        if (rc != 0) {
            c->raw_upload = 0;
            client_close(c);
            return;
        }
    }
    if (c->len == sizeof(c->buf))
        client_close(c);
}

static void
client_read(client_t *c)
{
    if (c->raw_upload) {
        client_read_raw(c);
        return;
    }
    ssize_t n = recv(c->fd, c->buf + c->len, sizeof(c->buf) - c->len, 0);
    if (n <= 0) {
        client_close(c);
        return;
    }
    c->len += (size_t)n;
    for (;;) {
        char *nl = memchr(c->buf, '\n', c->len);
        if (!nl)
            break;
        *nl = '\0';
        process_line(c, c->buf);
        if (c->close_after) {
            client_close(c);
            return;
        }
        size_t used = (size_t)(nl - c->buf) + 1;
        memmove(c->buf, c->buf + used, c->len - used);
        c->len -= used;
    }
    if (c->len == sizeof(c->buf))
        client_close(c);
}

static int
setup_unix(void)
{
    struct sockaddr_un addr;
    int fd;
    mkdir("/run/playos", 0755);
    unlink(DEVD_UNIX);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", DEVD_UNIX);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        chmod(DEVD_UNIX, 0600) != 0 || listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int
setup_tcp(const char *addr_arg)
{
    struct sockaddr_in addr;
    int fd;
    const char *host = "127.0.0.1";
    int port = 7788;
    char hostbuf[64];

    if (addr_arg && *addr_arg) {
        const char *colon = strrchr(addr_arg, ':');
        if (colon) {
            snprintf(hostbuf, sizeof(hostbuf), "%.*s",
                     (int)(colon - addr_arg), addr_arg);
            host = hostbuf;
            port = atoi(colon + 1);
        }
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1 ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void
write_token(void)
{
    hex_random(g_token);
    int fd = open(DEVD_TOKEN_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        write_all(fd, g_token, 64);
        write_all(fd, "\n", 1);
        close(fd);
    }
}

static void
write_ready(void)
{
    char buf[256];
    FILE *f = fopen(DEVD_READY_PATH, "w");
    if (!f)
        return;
    snprintf(buf, sizeof(buf), "{\"pid\":%ld,\"protocol\":1}\n", (long)getpid());
    fputs(buf, f);
    fclose(f);
}

static int
device_id_valid(const char *s)
{
    if (!s || strlen(s) != 16)
        return 0;
    for (int i = 0; i < 16; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
            return 0;
    return 1;
}

int
devd_device_id_ensure(const char *path, char *out, size_t outsz)
{
    char buf[64];
    if (!path || !out || outsz < 17)
        return -1;

    FILE *f = fopen(path, "r");
    if (f) {
        if (fgets(buf, sizeof(buf), f)) {
            buf[strcspn(buf, "\r\n")] = '\0';
            if (device_id_valid(buf)) {
                snprintf(out, outsz, "%s", buf);
                fclose(f);
                return 0;
            }
        }
        fclose(f);
    }

    unsigned char rnd[8];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t got = read(fd, rnd, sizeof(rnd));
    close(fd);
    if (got != (ssize_t)sizeof(rnd))
        return -1;

    snprintf(buf, sizeof(buf), "%02x%02x%02x%02x%02x%02x%02x%02x",
             rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7]);

    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        if (mkdir(dir, 0755) != 0 && errno != EEXIST)
            return -1;
    }

    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f)
        return -1;
    fprintf(f, "%s\n", buf);
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    snprintf(out, outsz, "%s", buf);
    return 0;
}

static void
caps_add(cJSON *caps)
{
    cJSON_AddBoolToObject(caps, "input", access("/dev/uinput", F_OK) == 0);

    int drm = 0;
    DIR *d = opendir("/dev/dri");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
            if (strncmp(e->d_name, "card", 4) == 0) { drm = 1; break; }
        closedir(d);
    }
    cJSON_AddBoolToObject(caps, "drm", drm);

    int audio = 0;
    d = opendir("/dev/snd");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
            if (strncmp(e->d_name, "controlC", 8) == 0) { audio = 1; break; }
        closedir(d);
    }
    cJSON_AddBoolToObject(caps, "audio", audio);

    int net = 0;
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) == 0) {
        for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
            if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET &&
                (p->ifa_flags & IFF_UP) && !(p->ifa_flags & IFF_LOOPBACK)) {
                net = 1;
                break;
            }
        }
        freeifaddrs(ifa);
    }
    cJSON_AddBoolToObject(caps, "network", net);
}

#ifndef DEVD_NO_MAIN
static void
beacon_send(void)
{
    if (g_beacon_fd < 0)
        return;

    char model[128] = "PlayOS";
    read_file("/sys/class/dmi/id/product_name", model, sizeof(model));
    for (size_t i = 0; i < sizeof(model) && model[i]; i++)
        if (model[i] == '\n' || model[i] == '\r')
            model[i] = '\0';
    if (!model[0])
        snprintf(model, sizeof(model), "PlayOS");

    char ver[64] = "unknown", spec[64] = "unknown", shellv[64] = "unknown";
    read_key("/etc/playos/build-info", "PLAYOS_VERSION", ver, sizeof(ver));
    read_key("/etc/playos/build-info", "PLAYOS_SPEC_COMMIT", spec, sizeof(spec));
    read_key("/etc/playos/build-info", "PLAYOS_SHELL_COMMIT", shellv, sizeof(shellv));

    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) != 0)
        return;

    for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET)
            continue;
        if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK))
            continue;

        struct sockaddr_in bcast;
        memset(&bcast, 0, sizeof(bcast));
        bcast.sin_family = AF_INET;
        bcast.sin_port = htons(7789);
        if ((p->ifa_flags & IFF_BROADCAST) && p->ifa_broadaddr &&
            p->ifa_broadaddr->sa_family == AF_INET)
            bcast.sin_addr = ((struct sockaddr_in *)p->ifa_broadaddr)->sin_addr;
        else
            bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);

        char ip[64] = "";
        struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
        if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip)))
            continue;

        cJSON *root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "v", 1);
        cJSON_AddStringToObject(root, "device", "PlayOS");
        cJSON_AddStringToObject(root, "model", model);
        cJSON *build = cJSON_CreateObject();
        cJSON_AddStringToObject(build, "version", ver);
        cJSON_AddStringToObject(build, "spec", spec);
        cJSON_AddStringToObject(build, "shell", shellv);
        cJSON_AddItemToObject(root, "build", build);
        cJSON_AddStringToObject(root, "ip", ip);
        cJSON_AddNumberToObject(root, "port", g_beacon_port);
        cJSON_AddStringToObject(root, "ifname", p->ifa_name);
        if (g_device_id[0])
            cJSON_AddStringToObject(root, "id", g_device_id);
        cJSON *caps = cJSON_CreateObject();
        caps_add(caps);
        cJSON_AddItemToObject(root, "caps", caps);
        char *txt = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (txt) {
            (void)sendto(g_beacon_fd, txt, strlen(txt), MSG_NOSIGNAL,
                         (struct sockaddr *)&bcast, sizeof(bcast));
            free(txt);
        }
    }
    freeifaddrs(ifa);
}

int
main(int argc, char **argv)
{
    const char *listen_arg = "127.0.0.1:7788";
    int no_tcp = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-tcp") == 0)
            no_tcp = 1;
        else if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc)
            listen_arg = argv[++i];
    }

    if (listen_arg) {
        const char *colon = strrchr(listen_arg, ':');
        if (colon && colon[1])
            g_beacon_port = atoi(colon + 1);
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    srand((unsigned)time(NULL));

    /* Static storage zeroes fd 0 (stdin), which init points at /dev/console.
     * Empty client slots must be -1 or poll/read treats the console as a
     * client and blocks the whole service. */
    for (int i = 0; i < DEVD_MAX_CLIENTS; i++) {
        g_clients[i].fd = -1;
        g_clients[i].stream_fd = -1;
    }
    g_upload.fd = -1;

    mkdir_p("/data/devd/staging");
    mkdir_p("/data/shell-hotswap");
    if (devd_device_id_ensure(DEVD_DEVICE_ID, g_device_id,
                              sizeof(g_device_id)) != 0) {
        g_device_id[0] = '\0';
        log_line("warn: device id unavailable");
    }
    write_token();
    log_line("playos-devd starting pid=%ld", (long)getpid());

    g_beacon_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_beacon_fd >= 0) {
        int yes = 1;
        setsockopt(g_beacon_fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
        int flags = fcntl(g_beacon_fd, F_GETFL, 0);
        if (flags >= 0)
            fcntl(g_beacon_fd, F_SETFL, flags | O_NONBLOCK);
    } else {
        log_line("warn: discovery socket unavailable: %s", strerror(errno));
    }

    g_unix_fd = setup_unix();
    if (g_unix_fd < 0) {
        log_line("fatal: unix socket setup failed: %s", strerror(errno));
        return 1;
    }
    double next_tcp_try = 0;
    if (!no_tcp) {
        g_tcp_fd = setup_tcp(listen_arg);
        if (g_tcp_fd < 0) {
            log_line("warn: tcp listener %s unavailable: %s (will retry)",
                     listen_arg, strerror(errno));
            next_tcp_try = (double)time(NULL) + 2.0;
        } else {
            log_line("tcp listener %s ready", listen_arg);
        }
    }
    write_ready();

    double next_beacon = 0.0;
    while (g_running) {
        double now_b = (double)time(NULL);
        if (now_b >= next_beacon) {
            beacon_send();
            next_beacon = now_b + 2.0;
        }

        /* The loopback interface can appear after init starts us. Retry the
         * optional TCP listener instead of failing for the whole boot. */
        if (!no_tcp && g_tcp_fd < 0 && (double)time(NULL) >= next_tcp_try) {
            g_tcp_fd = setup_tcp(listen_arg);
            if (g_tcp_fd >= 0)
                log_line("tcp listener %s ready", listen_arg);
            else
                next_tcp_try = (double)time(NULL) + 2.0;
        }

        struct pollfd pfds[2 + DEVD_MAX_CLIENTS];
        int map[2 + DEVD_MAX_CLIENTS];
        int n = 0;
        for (int i = 0; i < 2 + DEVD_MAX_CLIENTS; i++) map[i] = -1;

        pfds[n].fd = g_unix_fd; pfds[n].events = POLLIN; map[n++] = -1;
        if (g_tcp_fd >= 0) {
            pfds[n].fd = g_tcp_fd; pfds[n].events = POLLIN; map[n++] = -1;
        }
        for (int i = 0; i < DEVD_MAX_CLIENTS; i++) {
            if (g_clients[i].fd >= 0) {
                pfds[n].fd = g_clients[i].fd; pfds[n].events = POLLIN;
                map[n++] = i;
            }
        }

        int rc = poll(pfds, (nfds_t)n, 100);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        for (int i = 0; i < n; i++) {
            if (!(pfds[i].revents & POLLIN))
                continue;
            if (map[i] < 0) {
                int cfd = accept(pfds[i].fd, NULL, NULL);
                if (cfd < 0)
                    continue;
                int slot = -1;
                for (int j = 0; j < DEVD_MAX_CLIENTS; j++)
                    if (g_clients[j].fd < 0) { slot = j; break; }
                if (slot < 0) {
                    close(cfd);
                    continue;
                }
                memset(&g_clients[slot], 0, sizeof(g_clients[slot]));
                g_clients[slot].fd = cfd;
                g_clients[slot].stream_fd = -1;
            } else {
                client_read(&g_clients[map[i]]);
            }
        }
        for (int i = 0; i < DEVD_MAX_CLIENTS; i++)
            if (g_clients[i].fd >= 0) {
                stream_pump(&g_clients[i]);
                screen_stream_pump(&g_clients[i]);
            }
    }

    for (int i = 0; i < DEVD_MAX_CLIENTS; i++)
        if (g_clients[i].fd >= 0)
            client_close(&g_clients[i]);
    if (g_unix_fd >= 0) close(g_unix_fd);
    if (g_tcp_fd >= 0) close(g_tcp_fd);
    if (g_beacon_fd >= 0) close(g_beacon_fd);
    upload_reset();
    unlink(DEVD_READY_PATH);
    log_line("playos-devd exiting");
    return 0;
}
#endif /* DEVD_NO_MAIN */
