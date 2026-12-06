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

/* Strict ustar extraction: regular files and directories only. */
int devd_tar_extract(const char *tar_path, const char *dst_dir);

/* Sprint 45: stable device identity for the discovery beacon.
 * Reads 16 lowercase hex characters from `path`, creating the file (and its
 * parent directory) from /dev/urandom on first use or when invalid. Returns 0
 * and writes a NUL-terminated id into `out` on success. */
int devd_device_id_ensure(const char *path, char *out, size_t outsz);

#endif /* PLAYOS_DEVD_H */
