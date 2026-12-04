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

/* Strict ustar extraction: regular files and directories only. */
int devd_tar_extract(const char *tar_path, const char *dst_dir);

#endif /* PLAYOS_DEVD_H */
