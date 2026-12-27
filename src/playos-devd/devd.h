/*
 * playos-devd — shared declarations for host tests.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PLAYOS_DEVD_H
#define PLAYOS_DEVD_H

#include <limits.h>
#include <stddef.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

char *devd_base64_encode(const unsigned char *data, size_t len);
int   devd_base64_decode(const char *in, unsigned char **out, size_t *out_len);

/* Joins `rel` under `root`, rejecting absolute paths and `..` components.
 * Returns 0 and writes the resolved path on success. */
int devd_path_join(const char *root, const char *rel, char *out, size_t outsz);

/* Sprint 31: display update path policy and boot.json reader. */
struct devd_boot_state {
    char active_slot;          /* 'a' or 'b' */
    char version[2][64];       /* [0]=slot a, [1]=slot b */
    char health[2][16];
    int  boot_count[2];
};

int devd_update_path_valid(const char *path);
int devd_boot_state_read(const char *path, struct devd_boot_state *out);

/* Sprint 41: config/display value policy. */
int devd_config_key_valid(const char *key);
int devd_config_value_valid(const char *key, const char *value);
int devd_display_mode_valid(const char *mode);
int devd_game_id_valid(const char *id);

/* Sprint 43: uinput code names (host-testable). */
int devd_pad_button_code(const char *name);
int devd_pad_axis_code(const char *name, int *min, int *max);
int devd_key_code(const char *name);

/* Upload kind/cap policy (Sprint 31). */
int    devd_upload_kind_valid(const char *kind);
int    devd_upload_name_valid(const char *kind, const char *name);
size_t devd_upload_limit(const char *kind);

/* Strict ustar extraction: regular files and directories only.
 * Preserves executable bits (0755 if any x bit, else 0644; directories 0755)
 * and rejects empty, '.', '..' and leading './' path segments. */
int devd_tar_extract(const char *tar_path, const char *dst_dir);

/* Sprint 94: dev game deploy helpers. */
struct devd_manifest_info {
    char id[128];
    char name[128];
    char version[64];
    char executable[256];
    char icon[256];
};

/* Relative safe file path: non-empty, length <= 255, no leading '/', no '\\',
 * no control characters, and no empty, '.' or '..' path segments. */
int devd_rel_path_valid(const char *rel);

/* Validates a game manifest JSON for deployment. Returns NULL on success and
 * fills out (pointer may be NULL); on failure returns a stable error code
 * ("invalid_manifest", "id_mismatch", "unsafe_path", "arch_mismatch",
 * "api_too_new") and writes a message into err. */
const char *devd_manifest_validate(const char *json, const char *expected_id,
                                   const char *device_arch, int max_api,
                                   struct devd_manifest_info *out,
                                   char *err, size_t errsz);

/* Device architecture string for manifest checks ("x86_64" or "aarch64"). */
const char *devd_device_arch(void);

/* Removes a file or directory tree without following symlinks. Returns 0 on
 * success or when the path does not exist. */
int devd_remove_tree(const char *path);

/* Atomically installs `stage_dir` as `<root>/<id>` using `.new`/`.old` swaps
 * under `root` (same filesystem required). Never touches paths outside
 * `<root>/<id>{,.new,.old}`. Returns 0 on success and sets *replaced when a
 * previous install was swapped out; on failure returns -1 and writes a short
 * message into err. */
int devd_game_swap(const char *root, const char *id, const char *stage_dir,
                   int *replaced, char *err, size_t errsz);

/* Removes the per-upload staging parent directory for a validated payload
 * path (`<staging_root><upload>/game` -> `<staging_root><upload>`). Paths
 * outside `staging_root` (which ends in '/') are left untouched and return -1.
 * Missing directories count as success. */
int devd_stage_cleanup(const char *staging_root, const char *payload_path);

/* Sprint 45: stable device identity for the discovery beacon.
 * Reads 16 lowercase hex characters from `path`, creating the file (and its
 * parent directory) from /dev/urandom on first use or when invalid. Returns 0
 * and writes a NUL-terminated id into `out` on success. */
int devd_device_id_ensure(const char *path, char *out, size_t outsz);


/* Sprint 63: performance metrics parsed from PERF lines or legacy logs. */
#define DEVD_M_FPS_AVG     (1u << 0)
#define DEVD_M_FPS_1PCT    (1u << 1)
#define DEVD_M_FPS_0_1PCT  (1u << 2)
#define DEVD_M_FRAME_AVG   (1u << 3)
#define DEVD_M_FRAME_P50   (1u << 4)
#define DEVD_M_FRAME_P95   (1u << 5)
#define DEVD_M_FRAME_P99   (1u << 6)
#define DEVD_M_FRAME_MAX   (1u << 7)
#define DEVD_M_FRAMES      (1u << 8)
#define DEVD_M_WINDOW_MS   (1u << 9)

typedef struct {
    int    valid;
    int    source_metrics;      /* 1 = PERF JSON line, 0 = legacy line */
    char   origin[16];
    char   role[16];
    char   app[128];
    char   scene[33];           /* shell scene identifier (Sprint 73) */
    long long ts_ms;
    long long window_ms;
    int    frames;
    unsigned have;              /* DEVD_M_* bits */
    double fps_avg;
    double fps_1pct_low;
    double fps_0_1pct_low;
    double frame_ms_avg;
    double frame_ms_p50;
    double frame_ms_p95;
    double frame_ms_p99;
    double frame_ms_max;
} devd_metrics_t;

int devd_scene_valid(const char *scene);
int devd_parse_perf_line(const char *line, devd_metrics_t *out);
int devd_parse_legacy_shell_line(const char *line, devd_metrics_t *out);
int devd_parse_legacy_compositor_line(const char *line, const char *role,
                                      devd_metrics_t *out);
/* Reads the last matching metrics record from `path`. Structured PERF lines
 * are preferred; with allow_legacy, shell/compositor legacy lines are used
 * only when no PERF record matched. Returns 0 on success. */
int devd_metrics_latest(const char *path, const char *origin, const char *role,
                        int allow_legacy, devd_metrics_t *out);

#endif /* PLAYOS_DEVD_H */

