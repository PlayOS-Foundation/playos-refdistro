/**
 * efi.c — PlayOS installer EFI system partition writer
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/mount.h>
#include <sys/stat.h>

#include "efi.h"
#include "format.h"

static int
copy_file(const char *src, const char *dst, char *err, size_t errlen)
{
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) {
        snprintf(err, errlen, "open %s: %s", src, strerror(errno));
        return -1;
    }

    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) {
        snprintf(err, errlen, "open %s: %s", dst, strerror(errno));
        close(in);
        return -1;
    }

    char buf[65536];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                snprintf(err, errlen, "write %s: %s", dst, strerror(errno));
                close(in);
                close(out);
                return -1;
            }
            off += w;
        }
    }
    if (n < 0) {
        snprintf(err, errlen, "read %s: %s", src, strerror(errno));
        close(in);
        close(out);
        return -1;
    }

    fsync(out);
    close(in);
    close(out);
    return 0;
}

static int
write_text(const char *path, const char *text, char *err, size_t errlen)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        snprintf(err, errlen, "open %s: %s", path, strerror(errno));
        return -1;
    }
    size_t len = strlen(text);
    if (write(fd, text, len) != (ssize_t)len) {
        snprintf(err, errlen, "write %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    fsync(fd);
    close(fd);
    return 0;
}

static void
efibootmgr_best_effort(const char *device)
{
    char devpath[128];
    snprintf(devpath, sizeof(devpath), "/dev/%s", device);

    pid_t pid = fork();
    if (pid < 0)
        return;
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        setenv("PATH", "/sbin:/usr/sbin:/bin:/usr/bin", 1);
        char *argv[] = {
            "efibootmgr", "--create", "--disk", devpath, "--part", "1",
            "--label", "PlayOS", "--loader", "\\EFI\\BOOT\\BOOTX64.EFI", NULL
        };
        execvp(argv[0], argv);
        _exit(127);
    }

    int status;
    (void)waitpid(pid, &status, 0);
}

int
playos_efi_write(const char *device, const char *payload_mount,
                 char *err, size_t errlen)
{
    char part[128];
    playos_format_partition_path(device, 1, part, sizeof(part));

    /* Create the mountpoint ourselves, the way format.c does for its own
     * (/mnt/data-target): a front-end must not have to set up the engine's
     * mounts. Missing /mnt/efi made this fail with "mount <dev>: No such file or
     * directory", which reads like a missing device but is a missing directory. */
    (void)mkdir("/mnt/efi", 0755);

    if (mount(part, "/mnt/efi", "vfat", 0, NULL) != 0) {
        snprintf(err, errlen, "mount %s: %s", part, strerror(errno));
        return -1;
    }

    (void)mkdir("/mnt/efi/EFI", 0755);
    (void)mkdir("/mnt/efi/EFI/BOOT", 0755);
    (void)mkdir("/mnt/efi/EFI/playos", 0755);
    (void)mkdir("/mnt/efi/playos", 0755);

    char src[512];
    char dst[512];

    /* Sprint 46 / ADR-0016: the installed ESP is a boot manager plus an A/B
     * payload pair. The live ESP keeps its single-kernel layout. */
    snprintf(src, sizeof(src), "%s/BOOTX64-MANAGER.EFI", payload_mount);
    if (access(src, R_OK) != 0)
        snprintf(src, sizeof(src), "/usr/lib/playos/bootx64.efi");
    if (access(src, R_OK) != 0) {
        snprintf(err, errlen, "boot manager not found");
        (void)umount("/mnt/efi");
        return -1;
    }
    snprintf(dst, sizeof(dst), "/mnt/efi/EFI/BOOT/BOOTX64.EFI");
    if (copy_file(src, dst, err, errlen) != 0) {
        (void)umount("/mnt/efi");
        return -1;
    }

    /* The installed-path kernel becomes slot A. The live kernel (BOOTX64.EFI)
     * is only a fallback for payloads staged by older tooling. */
    snprintf(src, sizeof(src), "%s/BOOTX64-INSTALL.EFI", payload_mount);
    if (access(src, R_OK) != 0)
        snprintf(src, sizeof(src), "%s/BOOTX64.EFI", payload_mount);
    snprintf(dst, sizeof(dst), "/mnt/efi/EFI/playos/boot-a.efi");
    if (copy_file(src, dst, err, errlen) != 0) {
        (void)umount("/mnt/efi");
        return -1;
    }

    if (write_text("/mnt/efi/playos/boot-slot", "a\n", err, errlen) != 0 ||
        write_text("/mnt/efi/playos/boot-attempts", "0\n", err, errlen) != 0 ||
        write_text("/mnt/efi/playos/manager", "1\n", err, errlen) != 0) {
        (void)umount("/mnt/efi");
        return -1;
    }

    sync();
    (void)umount("/mnt/efi");

    /* A removable-media boot entry may not be wanted here, but recording one
     * is harmless and helps UEFI implementations that do not scan the
     * removable fallback path. Failure is non-fatal. */
    efibootmgr_best_effort(device);

    return 0;
}
