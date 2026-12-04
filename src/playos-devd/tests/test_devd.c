/* Host unit tests for playos-devd helpers. */
#include "devd.h"
#include "sha256.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

static void
tar_header(char *h, const char *name, char type, unsigned mode, unsigned size)
{
    memset(h, 0, 512);
    snprintf(h, 100, "%s", name);
    snprintf(h + 100, 8, "%07o", mode);
    snprintf(h + 108, 8, "%07o", 0);
    snprintf(h + 116, 8, "%07o", 0);
    snprintf(h + 124, 12, "%011o", size);
    snprintf(h + 136, 12, "%011o", 0);
    h[156] = type;
    memset(h + 148, ' ', 8); /* checksum field; parser does not validate it */
}

static void
test_base64(void)
{
    const unsigned char in[] = {0, 1, 2, 250, 251, 252};
    char *enc = devd_base64_encode(in, sizeof(in));
    unsigned char *dec = NULL;
    size_t n = 0;
    CHECK(enc != NULL);
    CHECK(devd_base64_decode(enc, &dec, &n) == 0);
    CHECK(n == sizeof(in));
    CHECK(dec && memcmp(dec, in, sizeof(in)) == 0);
    free(enc);
    free(dec);
}

static void
test_sha(void)
{
    sha256_ctx c;
    unsigned char d[32];
    char hex[65];
    sha256_init(&c);
    sha256_update(&c, (const unsigned char *)"abc", 3);
    sha256_final(&c, d);
    sha256_hex(d, 32, hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
}

static void
test_paths(void)
{
    char tmpl[] = "/tmp/devd-test-XXXXXX";
    char *root = mkdtemp(tmpl);
    char out[PATH_MAX];
    CHECK(root != NULL);
    CHECK(devd_path_join(root, "a", out, sizeof(out)) == 0); /* write target */
    CHECK(strncmp(out, root, strlen(root)) == 0);
    CHECK(devd_path_join(root, "../etc/passwd", out, sizeof(out)) != 0);
    CHECK(devd_path_join(root, "/etc/passwd", out, sizeof(out)) != 0);
    rmdir(root);
}

static void
test_tar(void)
{
    char tmpl[] = "/tmp/devd-tar-XXXXXX";
    char *dir = mkdtemp(tmpl);
    char tar[PATH_MAX], dst[PATH_MAX];
    char block[1024];
    FILE *f;

    CHECK(dir != NULL);
    snprintf(tar, sizeof(tar), "%s/test.tar", dir);
    snprintf(dst, sizeof(dst), "%s/out", dir);

    f = fopen(tar, "wb");
    CHECK(f != NULL);
    tar_header(block, "hello.txt", '0', 0644, 3);
    fwrite(block, 1, 512, f);
    memset(block, 0, 512);
    memcpy(block, "hi\n", 3);
    fwrite(block, 1, 512, f);
    memset(block, 0, 512);
    fwrite(block, 1, 512, f);
    fclose(f);
    CHECK(devd_tar_extract(tar, dst) == 0);
    {
        char p[PATH_MAX], buf[8] = {0};
        int fd;
        snprintf(p, sizeof(p), "%s/hello.txt", dst);
        fd = open(p, O_RDONLY);
        CHECK(fd >= 0);
        if (fd >= 0) { CHECK(read(fd, buf, 3) == 3); close(fd); }
        CHECK(memcmp(buf, "hi\n", 3) == 0);
    }

    /* Symlink entry must be rejected. */
    f = fopen(tar, "wb");
    CHECK(f != NULL);
    tar_header(block, "link", '2', 0777, 0);
    fwrite(block, 1, 512, f);
    memset(block, 0, 512);
    fwrite(block, 1, 512, f);
    fclose(f);
    CHECK(devd_tar_extract(tar, dst) != 0);

    unlink(tar);
    rmdir(dst);
    rmdir(dir);
}

int
main(void)
{
    test_base64();
    test_sha();
    test_paths();
    test_tar();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    puts("devd host tests: ok");
    return 0;
}
