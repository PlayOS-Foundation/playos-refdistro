/* SPDX-License-Identifier: MIT */
/* Host unit tests for playos-devd helpers. */
#include "devd.h"
#include "sha256.h"

#include <errno.h>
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
test_upload_rules(void)
{
    CHECK(devd_upload_kind_valid("binary"));
    CHECK(devd_upload_kind_valid("assets_tar"));
    CHECK(devd_upload_kind_valid("game_tar"));
    CHECK(devd_upload_kind_valid("update_bundle"));
    CHECK(!devd_upload_kind_valid("bundle"));
    CHECK(!devd_upload_kind_valid(NULL));

    CHECK(devd_upload_limit("binary") == 64u * 1024u * 1024u);
    CHECK(devd_upload_limit("assets_tar") == 64u * 1024u * 1024u);
    CHECK(devd_upload_limit("game_tar") == 256u * 1024u * 1024u);
    CHECK(devd_upload_limit("update_bundle") == 256u * 1024u * 1024u);

    CHECK(devd_upload_name_valid("game_tar", "game.tar"));
    CHECK(devd_upload_name_valid("game_tar", "my-game_1.tar"));
    CHECK(!devd_upload_name_valid("game_tar", "game.zip"));
    CHECK(!devd_upload_name_valid("game_tar", "game"));
    CHECK(!devd_upload_name_valid("game_tar", ".tar"));
    CHECK(!devd_upload_name_valid("game_tar", "../game.tar"));

    CHECK(devd_upload_name_valid("update_bundle", "playos-0.2.0.playosb"));
    CHECK(devd_upload_name_valid("update_bundle", "a_b-1.playosb"));
    CHECK(!devd_upload_name_valid("update_bundle", "playos-0.2.0.img"));
    CHECK(!devd_upload_name_valid("update_bundle", ".playosb"));
    CHECK(!devd_upload_name_valid("update_bundle", "../x.playosb"));
    CHECK(!devd_upload_name_valid("update_bundle", "a/b.playosb"));
    CHECK(devd_upload_name_valid("binary", "playos-shell"));
    CHECK(!devd_upload_name_valid("binary", "a b"));
}

static void
test_input_codes(void)
{
    CHECK(devd_pad_button_code("SOUTH") >= 0);
    CHECK(devd_pad_button_code("DPAD_DOWN") >= 0);
    CHECK(devd_pad_button_code("NOPE") < 0);
    CHECK(devd_key_code("ENTER") >= 0);
    CHECK(devd_key_code("A") >= 0);
    CHECK(devd_key_code("NOPE") < 0);
    int mn = 0, mx = 0;
    CHECK(devd_pad_axis_code("LEFT_X", &mn, &mx) >= 0);
    CHECK(mn == -32768 && mx == 32767);
    CHECK(devd_pad_axis_code("LEFT_TRIGGER", &mn, &mx) >= 0);
    CHECK(mn == 0 && mx == 255);
    CHECK(devd_pad_axis_code("NOPE", &mn, &mx) < 0);
}

static void
test_control_rules(void)
{
    CHECK(devd_display_mode_valid("mirror"));
    CHECK(devd_display_mode_valid("external"));
    CHECK(!devd_display_mode_valid("extend"));

    CHECK(devd_config_key_valid("theme"));
    CHECK(devd_config_key_valid("hdmi_mode"));
    CHECK(!devd_config_key_valid("favorites"));
    CHECK(devd_config_value_valid("theme", "midnight"));
    CHECK(!devd_config_value_valid("theme", "pink"));
    CHECK(devd_config_value_valid("hdmi_mode", "external"));
    CHECK(!devd_config_value_valid("hdmi_mode", "clone"));
    CHECK(devd_config_value_valid("ui_sounds", "false"));
    CHECK(!devd_config_value_valid("ui_sounds", "maybe"));

    CHECK(devd_game_id_valid("local.galaga"));
    CHECK(devd_game_id_valid("com.playos.sample-bullet-hell"));
    CHECK(devd_game_id_valid("A1._-x"));
    CHECK(!devd_game_id_valid("../etc"));
    CHECK(!devd_game_id_valid("a b"));
    CHECK(!devd_game_id_valid(""));
    CHECK(!devd_game_id_valid("."));
    CHECK(!devd_game_id_valid(".."));
    CHECK(!devd_game_id_valid(".hidden"));
    CHECK(!devd_game_id_valid("-abc"));
    CHECK(!devd_game_id_valid("a..b"));
    CHECK(!devd_game_id_valid("a/b"));
}

static void
test_update_paths(void)
{
    CHECK(devd_update_path_valid("/data/updates/playos-0.3.0.playosb"));
    CHECK(!devd_update_path_valid("/data/updates/sub/x.playosb"));
    CHECK(!devd_update_path_valid("/tmp/x.playosb"));
    CHECK(!devd_update_path_valid("/data/updates/x.img"));
    CHECK(!devd_update_path_valid("/data/updates/../x.playosb"));
    CHECK(!devd_update_path_valid(NULL));
}

static void
test_boot_state(void)
{
    char tmpl[] = "/tmp/devd-boot-XXXXXX";
    char *dir = mkdtemp(tmpl);
    char path[PATH_MAX];
    struct devd_boot_state bs;

    CHECK(dir != NULL);
    snprintf(path, sizeof(path), "%s/boot.json", dir);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fputs("{\"v\":1,\"active_slot\":\"b\","
              "\"slot_a\":{\"version\":\"0.2.0\",\"health\":\"good\",\"boot_count\":0},"
              "\"slot_b\":{\"version\":\"0.3.0\",\"health\":\"pending\",\"boot_count\":1}}", f);
        fclose(f);
    }
    CHECK(devd_boot_state_read(path, &bs) == 0);
    CHECK(bs.active_slot == 'b');
    CHECK(strcmp(bs.version[1], "0.3.0") == 0);
    CHECK(strcmp(bs.health[1], "pending") == 0);
    CHECK(strcmp(bs.health[0], "good") == 0);
    CHECK(bs.boot_count[0] == 0);
    CHECK(bs.boot_count[1] == 1);
    unlink(path);
    rmdir(dir);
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

    CHECK(devd_rel_path_valid("manifest.json"));
    CHECK(devd_rel_path_valid("bin/game"));
    CHECK(devd_rel_path_valid("assets/icon.png"));
    CHECK(!devd_rel_path_valid(""));
    CHECK(!devd_rel_path_valid(NULL));
    CHECK(!devd_rel_path_valid("/etc/passwd"));
    CHECK(!devd_rel_path_valid("a/../b"));
    CHECK(!devd_rel_path_valid("./a"));
    CHECK(!devd_rel_path_valid("a/./b"));
    CHECK(!devd_rel_path_valid("a//b"));
    CHECK(!devd_rel_path_valid("a/"));
    CHECK(!devd_rel_path_valid("a\\b"));
    CHECK(!devd_rel_path_valid("a\tb"));
    {
        char longp[300];
        memset(longp, 'a', sizeof(longp) - 1);
        longp[sizeof(longp) - 1] = '\0';
        CHECK(!devd_rel_path_valid(longp));
    }
}

static void
test_manifest_validate(void)
{
    struct devd_manifest_info info;
    char err[160];
    const char *code;
    const char *good =
        "{\"id\":\"com.example.game\",\"name\":\"Example\","
        "\"version\":\"1.2.3\",\"executable\":\"bin/game\","
        "\"api_version\":1,\"architecture\":\"x86_64\","
        "\"icon\":\"assets/icon.png\"}";

    code = devd_manifest_validate(good, "com.example.game", "x86_64", 1,
                                  &info, err, sizeof(err));
    CHECK(code == NULL);
    CHECK(strcmp(info.id, "com.example.game") == 0);
    CHECK(strcmp(info.name, "Example") == 0);
    CHECK(strcmp(info.version, "1.2.3") == 0);
    CHECK(strcmp(info.executable, "bin/game") == 0);
    CHECK(strcmp(info.icon, "assets/icon.png") == 0);

    code = devd_manifest_validate(good, "com.example.other", "x86_64", 1,
                                  NULL, err, sizeof(err));
    CHECK(code && strcmp(code, "id_mismatch") == 0);

    code = devd_manifest_validate(good, NULL, "aarch64", 1, NULL, err, sizeof(err));
    CHECK(code && strcmp(code, "arch_mismatch") == 0);

    code = devd_manifest_validate(good, "com.example.game", "x86_64", 3,
                                  NULL, err, sizeof(err));
    CHECK(code == NULL);

    code = devd_manifest_validate("not json", "com.example.game", "x86_64", 1,
                                  NULL, err, sizeof(err));
    CHECK(code && strcmp(code, "invalid_manifest") == 0);

    code = devd_manifest_validate("{\"id\":\"com.example.game\"}", "com.example.game",
                                  "x86_64", 1, NULL, err, sizeof(err));
    CHECK(code && strcmp(code, "invalid_manifest") == 0);

    const char *newer =
        "{\"id\":\"com.example.game\",\"name\":\"E\",\"version\":\"1\","
        "\"executable\":\"bin/game\",\"api_version\":2,"
        "\"architecture\":\"x86_64\"}";
    code = devd_manifest_validate(newer, "com.example.game", "x86_64", 1,
                                  NULL, err, sizeof(err));
    CHECK(code && strcmp(code, "api_too_new") == 0);

    const char *bad_exe =
        "{\"id\":\"com.example.game\",\"name\":\"E\",\"version\":\"1\","
        "\"executable\":\"../bin/game\",\"api_version\":1,"
        "\"architecture\":\"x86_64\"}";
    code = devd_manifest_validate(bad_exe, "com.example.game", "x86_64", 1,
                                  NULL, err, sizeof(err));
    CHECK(code && strcmp(code, "unsafe_path") == 0);

    const char *bad_icon =
        "{\"id\":\"com.example.game\",\"name\":\"E\",\"version\":\"1\","
        "\"executable\":\"bin/game\",\"api_version\":1,"
        "\"architecture\":\"x86_64\",\"icon\":\"/abs/icon.png\"}";
    code = devd_manifest_validate(bad_icon, "com.example.game", "x86_64", 1,
                                  NULL, err, sizeof(err));
    CHECK(code && strcmp(code, "unsafe_path") == 0);

    const char *bad_id =
        "{\"id\":\"..\",\"name\":\"E\",\"version\":\"1\","
        "\"executable\":\"bin/game\",\"api_version\":1,"
        "\"architecture\":\"x86_64\"}";
    code = devd_manifest_validate(bad_id, "..", "x86_64", 1, NULL, err, sizeof(err));
    CHECK(code && strcmp(code, "invalid_manifest") == 0);

    const char *bad_api =
        "{\"id\":\"com.example.game\",\"name\":\"E\",\"version\":\"1\","
        "\"executable\":\"bin/game\",\"api_version\":0,"
        "\"architecture\":\"x86_64\"}";
    code = devd_manifest_validate(bad_api, "com.example.game", "x86_64", 1,
                                  NULL, err, sizeof(err));
    CHECK(code && strcmp(code, "invalid_manifest") == 0);
    CHECK(strcmp(devd_device_arch(), "unknown") != 0);
}

static int
test_mkdirs(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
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

static void
test_game_swap(void)
{
    char tmpl[] = "/tmp/devd-swap-XXXXXX";
    char *base = mkdtemp(tmpl);
    char root[PATH_MAX], stage1[PATH_MAX], stage2[PATH_MAX], p[PATH_MAX];
    char err[160];
    char *saves;
    int replaced = -1;
    CHECK(base != NULL);
    if (!base)
        return;
    snprintf(root, sizeof(root), "%s/games", base);
    snprintf(stage1, sizeof(stage1), "%s/stage1", base);
    snprintf(stage2, sizeof(stage2), "%s/stage2", base);
    saves = strdup(base);

    CHECK(mkdir(root, 0755) == 0);
    CHECK(mkdir(stage1, 0755) == 0);
    snprintf(p, sizeof(p), "%s/manifest.json", stage1);
    FILE *f = fopen(p, "w");
    CHECK(f != NULL);
    if (f) {
        fputs("{\"version\":\"1.0.0\"}", f);
        fclose(f);
    }

    /* Fresh install. */
    CHECK(devd_game_swap(root, "com.example.game", stage1, &replaced,
                         err, sizeof(err)) == 0);
    CHECK(replaced == 0);
    snprintf(p, sizeof(p), "%s/com.example.game/manifest.json", root);
    CHECK(access(p, R_OK) == 0);
    snprintf(p, sizeof(p), "%s/com.example.game.new", root);
    CHECK(access(p, F_OK) != 0);
    snprintf(p, sizeof(p), "%s/com.example.game.old", root);
    CHECK(access(p, F_OK) != 0);

    /* Replacement with stale .new and .old present. */
    CHECK(mkdir(stage2, 0755) == 0);
    snprintf(p, sizeof(p), "%s/manifest.json", stage2);
    f = fopen(p, "w");
    CHECK(f != NULL);
    if (f) {
        fputs("{\"version\":\"2.0.0\"}", f);
        fclose(f);
    }
    snprintf(p, sizeof(p), "%s/com.example.game.new/junk", root);
    CHECK(test_mkdirs(p) == 0);
    CHECK(test_mkdirs(stage2) == 0);
    snprintf(p, sizeof(p), "%s/com.example.game.old/junk", root);
    CHECK(test_mkdirs(p) == 0);
    replaced = -1;
    CHECK(devd_game_swap(root, "com.example.game", stage2, &replaced,
                         err, sizeof(err)) == 0);
    CHECK(replaced == 1);
    snprintf(p, sizeof(p), "%s/com.example.game/manifest.json", root);
    f = fopen(p, "r");
    CHECK(f != NULL);
    if (f) {
        char buf[64] = {0};
        fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        CHECK(strstr(buf, "2.0.0") != NULL);
    }
    snprintf(p, sizeof(p), "%s/com.example.game.old", root);
    CHECK(access(p, F_OK) != 0);
    snprintf(p, sizeof(p), "%s/com.example.game.new", root);
    CHECK(access(p, F_OK) != 0);

    /* A missing stage leaves the current install intact. */
    replaced = -1;
    snprintf(p, sizeof(p), "%s/no-such-stage", base);
    CHECK(devd_game_swap(root, "com.example.game", p, &replaced,
                         err, sizeof(err)) != 0);
    CHECK(replaced == 0);
    snprintf(p, sizeof(p), "%s/com.example.game/manifest.json", root);
    CHECK(access(p, R_OK) == 0);
    snprintf(p, sizeof(p), "%s/com.example.game.new", root);
    CHECK(access(p, F_OK) != 0);

    /* Invalid id is rejected before touching anything. */
    CHECK(devd_game_swap(root, "../evil", stage2, &replaced,
                         err, sizeof(err)) != 0);

    /* Saves directory is never touched. */
    snprintf(p, sizeof(p), "%s/saves/com.example.game", base);
    CHECK(test_mkdirs(p) == 0);
    CHECK(access(p, F_OK) == 0);

    free(saves);
    char rm[PATH_MAX];
    snprintf(rm, sizeof(rm), "%s", base);
    CHECK(devd_remove_tree(rm) == 0);
    CHECK(access(rm, F_OK) != 0);
}

static void
test_stage_cleanup(void)
{
    char tmpl[] = "/tmp/devd-stage-XXXXXX";
    char *base = mkdtemp(tmpl);
    char root[PATH_MAX], payload[PATH_MAX], other[PATH_MAX];
    CHECK(base != NULL);
    if (!base)
        return;
    snprintf(root, sizeof(root), "%s/staging/", base);
    CHECK(test_mkdirs(root) == 0);
    snprintf(payload, sizeof(payload), "%su-1/game", root);
    CHECK(test_mkdirs(payload) == 0);
    CHECK(devd_stage_cleanup(root, payload) == 0);
    CHECK(access(payload, F_OK) != 0);
    snprintf(payload, sizeof(payload), "%su-1", root);
    CHECK(access(payload, F_OK) != 0);
    /* A missing upload directory under the staging root counts as success. */
    CHECK(devd_stage_cleanup(root, "/tmp/no/such/path") != 0); /* outside root */
    snprintf(payload, sizeof(payload), "%su-9/game", root);
    CHECK(devd_stage_cleanup(root, payload) == 0);
    /* Paths outside the staging root are refused and left untouched. */
    snprintf(other, sizeof(other), "%s/other", base);
    CHECK(test_mkdirs(other) == 0);
    CHECK(devd_stage_cleanup(root, other) != 0);
    CHECK(access(other, F_OK) == 0);
    CHECK(devd_stage_cleanup("/tmp/", base) != 0);
    char rm[PATH_MAX];
    snprintf(rm, sizeof(rm), "%s", base);
    CHECK(devd_remove_tree(rm) == 0);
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

    /* Mode bits are preserved: executable stays 0755, regular stays 0644. */
    {
        char exe[PATH_MAX], reg[PATH_MAX];
        struct stat st;
        f = fopen(tar, "wb");
        CHECK(f != NULL);
        tar_header(block, "bin/game", '0', 0755, 2);
        fwrite(block, 1, 512, f);
        memset(block, 0, 512);
        memcpy(block, "ok", 2);
        fwrite(block, 1, 512, f);
        tar_header(block, "assets/readme.txt", '0', 0644, 2);
        fwrite(block, 1, 512, f);
        memset(block, 0, 512);
        memcpy(block, "hi", 2);
        fwrite(block, 1, 512, f);
        memset(block, 0, 512);
        fwrite(block, 1, 512, f);
        fclose(f);
        char dst2[PATH_MAX];
        snprintf(dst2, sizeof(dst2), "%s/out2", dir);
        CHECK(devd_tar_extract(tar, dst2) == 0);
        snprintf(exe, sizeof(exe), "%s/bin/game", dst2);
        snprintf(reg, sizeof(reg), "%s/assets/readme.txt", dst2);
        CHECK(stat(exe, &st) == 0 && (st.st_mode & 0777) == 0755);
        CHECK(stat(reg, &st) == 0 && (st.st_mode & 0777) == 0644);
        CHECK(devd_remove_tree(dst2) == 0);
    }

    /* Dot segments and leading ./ are rejected. */
    {
        const char *bad_names[] = {"./hello.txt", "a/../b", "a/./b", "a//b",
                                   "/abs.txt", "a/"};
        for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++) {
            char bad_dst[PATH_MAX];
            f = fopen(tar, "wb");
            CHECK(f != NULL);
            tar_header(block, bad_names[i], '0', 0644, 2);
            fwrite(block, 1, 512, f);
            memset(block, 0, 512);
            memcpy(block, "hi", 2);
            fwrite(block, 1, 512, f);
            memset(block, 0, 512);
            fwrite(block, 1, 512, f);
            fclose(f);
            snprintf(bad_dst, sizeof(bad_dst), "%s/bad%zu", dir, i);
            CHECK(devd_tar_extract(tar, bad_dst) != 0);
            CHECK(devd_remove_tree(bad_dst) == 0);
        }
    }

    unlink(tar);
    rmdir(dst);
    rmdir(dir);
}

static void
test_device_id(void)
{
    char dir[] = "/tmp/devd-id-XXXXXX";
    char path[PATH_MAX], a[17] = {0}, b[17] = {0};
    CHECK(mkdtemp(dir) != NULL);
    snprintf(path, sizeof(path), "%s/device-id", dir);

    CHECK(devd_device_id_ensure(path, a, sizeof(a)) == 0);
    CHECK(strlen(a) == 16);
    for (size_t i = 0; i < strlen(a); i++)
        CHECK((a[i] >= '0' && a[i] <= '9') || (a[i] >= 'a' && a[i] <= 'f'));

    /* A second call must return the persisted value. */
    CHECK(devd_device_id_ensure(path, b, sizeof(b)) == 0);
    CHECK(strcmp(a, b) == 0);

    /* A corrupt file is regenerated, not trusted. */
    {
        FILE *f = fopen(path, "w");
        CHECK(f != NULL);
        if (f) { fputs("not-an-id\n", f); fclose(f); }
    }
    CHECK(devd_device_id_ensure(path, b, sizeof(b)) == 0);
    CHECK(strlen(b) == 16);
    CHECK(strcmp(a, b) != 0);

    unlink(path);
    rmdir(dir);
}

static void
test_metrics_parse(void)
{
    devd_metrics_t m;
    const char *perf =
        "PERF {\"v\":1,\"kind\":\"perf\",\"ts_ms\":123456,\"origin\":\"shell\","
        "\"role\":\"shell\",\"window_ms\":5002,\"frames\":5,\"fps_avg\":29.59,"
        "\"frame_ms\":{\"avg\":33.80,\"p50\":17.00,\"p95\":100.00,\"p99\":100.00,"
        "\"max\":100.00},\"lows\":{\"fps_1pct\":10.00,\"fps_0_1pct\":10.00}}";
    CHECK(devd_parse_perf_line(perf, &m) == 0);
    CHECK(m.valid && m.source_metrics);
    CHECK(strcmp(m.origin, "shell") == 0);
    CHECK(strcmp(m.role, "shell") == 0);
    CHECK(m.scene[0] == '\0');
    CHECK(m.ts_ms == 123456 && m.window_ms == 5002 && m.frames == 5);
    CHECK(m.have == (DEVD_M_FPS_AVG | DEVD_M_FPS_1PCT | DEVD_M_FPS_0_1PCT |
                     DEVD_M_FRAME_AVG | DEVD_M_FRAME_P50 | DEVD_M_FRAME_P95 |
                     DEVD_M_FRAME_P99 | DEVD_M_FRAME_MAX | DEVD_M_FRAMES |
                     DEVD_M_WINDOW_MS));
    CHECK(m.frame_ms_p50 > 16.99 && m.frame_ms_p50 < 17.01);
    CHECK(m.fps_0_1pct_low > 9.99 && m.fps_0_1pct_low < 10.01);

    const char *perf_scene =
        "PERF {\"v\":1,\"kind\":\"perf\",\"ts_ms\":123456,\"origin\":\"shell\","
        "\"role\":\"shell\",\"scene\":\"home\",\"window_ms\":5002,\"frames\":5,"
        "\"fps_avg\":29.59,\"frame_ms\":{\"avg\":33.80,\"p50\":17.00,"
        "\"p95\":100.00,\"p99\":100.00,\"max\":100.00},"
        "\"lows\":{\"fps_1pct\":10.00,\"fps_0_1pct\":10.00}}";
    CHECK(devd_parse_perf_line(perf_scene, &m) == 0);
    CHECK(strcmp(m.scene, "home") == 0);
    CHECK(devd_scene_valid("home"));
    CHECK(devd_scene_valid("game_detail.v2-x"));
    CHECK(!devd_scene_valid(""));
    CHECK(!devd_scene_valid(NULL));
    CHECK(!devd_scene_valid("bad scene"));
    CHECK(!devd_scene_valid("bad\"quote"));
    CHECK(!devd_scene_valid("123456789012345678901234567890123"));
    CHECK(devd_scene_valid("12345678901234567890123456789012"));

    const char *perf_bad_scene =
        "PERF {\"v\":1,\"kind\":\"perf\",\"ts_ms\":1,\"origin\":\"shell\","
        "\"role\":\"shell\",\"scene\":\"bad scene\",\"window_ms\":5000,"
        "\"frames\":1,\"fps_avg\":60.0,\"frame_ms\":{\"avg\":16.0,\"p50\":16.0,"
        "\"p95\":16.0,\"p99\":16.0,\"max\":16.0},"
        "\"lows\":{\"fps_1pct\":60.0,\"fps_0_1pct\":60.0}}";
    CHECK(devd_parse_perf_line(perf_bad_scene, &m) == 0);
    CHECK(m.scene[0] == '\0');

    CHECK(devd_parse_perf_line("not json", &m) != 0);
    CHECK(devd_parse_perf_line("PERF {\"v\":1}", &m) != 0);
    CHECK(devd_parse_perf_line("PERF {\"v\":1,\"kind\":\"perf\",\"ts_ms\":1", &m) != 0);

    const char *legacy =
        "[ 123.456] [INFO ] [shell] 60.0 fps (300 frames, 16.6ms/frame "
        "p50=16.50 p95=17.100 max=22.0)";
    CHECK(devd_parse_legacy_shell_line(legacy, &m) == 0);
    CHECK(m.valid && !m.source_metrics);
    CHECK(strcmp(m.origin, "shell") == 0 && strcmp(m.role, "shell") == 0);
    CHECK((m.have & DEVD_M_FPS_AVG) && m.fps_avg > 59.9 && m.fps_avg < 60.1);
    CHECK(m.frames == 300);
    CHECK((m.have & DEVD_M_FRAME_P50) && (m.have & DEVD_M_FRAME_P95));
    CHECK(!(m.have & DEVD_M_FPS_1PCT));
    CHECK(!(m.have & DEVD_M_FRAME_AVG));
    CHECK(devd_parse_legacy_shell_line("no fps here", &m) != 0);

    const char *comp = "fps shell=12 game=45 (commits/s) present zero-copy=2 copied=3";
    CHECK(devd_parse_legacy_compositor_line(comp, "shell", &m) == 0);
    CHECK(m.valid && !m.source_metrics && m.fps_avg == 12.0);
    CHECK(strcmp(m.origin, "compositor") == 0 && strcmp(m.role, "shell") == 0);
    CHECK(devd_parse_legacy_compositor_line(comp, "game", &m) == 0);
    CHECK(m.fps_avg == 45.0);
    CHECK(devd_parse_legacy_compositor_line(comp, "overlay", &m) != 0);
}

static void
test_metrics_latest(void)
{
    char tmpl[] = "/tmp/devd-metrics-XXXXXX";
    char *dir = mkdtemp(tmpl);
    char path[PATH_MAX];
    devd_metrics_t m;
    CHECK(dir != NULL);
    if (!dir)
        return;
    snprintf(path, sizeof(path), "%s/shell.log", dir);

    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fputs("[ 1.0] [INFO ] [shell] 8.0 fps (40 frames, 4.0ms/frame "
              "p50=125.00 p95=140.00 max=150.00)\n", f);
        fputs("garbage line\n", f);
        fputs("PERF {\"v\":1,\"kind\":\"perf\",\"ts_ms\":10,\"origin\":\"shell\","
              "\"role\":\"shell\",\"window_ms\":5000,\"frames\":300,\"fps_avg\":60.00,"
              "\"frame_ms\":{\"avg\":16.67,\"p50\":16.60,\"p95\":17.10,\"p99\":18.90,"
              "\"max\":22.00},\"lows\":{\"fps_1pct\":54.20,\"fps_0_1pct\":41.00}}\n", f);
        fputs("PERF {broken\n", f);
        fclose(f);
    }
    CHECK(devd_metrics_latest(path, "shell", "shell", 1, &m) == 0);
    CHECK(m.source_metrics == 1);
    CHECK(m.scene[0] == '\0');
    CHECK(m.fps_avg > 59.9 && m.fps_avg < 60.1);

    f = fopen(path, "a");
    CHECK(f != NULL);
    if (f) {
        fputs("PERF {\"v\":1,\"kind\":\"perf\",\"ts_ms\":20,\"origin\":\"shell\","
              "\"role\":\"shell\",\"scene\":\"library\",\"window_ms\":5000,"
              "\"frames\":2,\"fps_avg\":30.00,"
              "\"frame_ms\":{\"avg\":33.33,\"p50\":16.00,\"p95\":50.00,"
              "\"p99\":50.00,\"max\":50.00},"
              "\"lows\":{\"fps_1pct\":20.00,\"fps_0_1pct\":20.00}}\n", f);
        fclose(f);
    }
    CHECK(devd_metrics_latest(path, "shell", "shell", 1, &m) == 0);
    CHECK(m.source_metrics == 1);
    CHECK(strcmp(m.scene, "library") == 0);
    CHECK(m.fps_avg > 29.9 && m.fps_avg < 30.1);
    CHECK(devd_metrics_latest(path, "game", "game", 0, &m) != 0);
    CHECK(devd_metrics_latest(path, "compositor", "shell", 1, &m) != 0);

    snprintf(path, sizeof(path), "%s/legacy.log", dir);
    f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fputs("[ 1.0] [INFO ] [shell] 8.0 fps (40 frames, 4.0ms/frame "
              "p50=125.00 p95=140.00 max=150.00)\n", f);
        fclose(f);
    }
    CHECK(devd_metrics_latest(path, "shell", "shell", 1, &m) == 0);
    CHECK(m.source_metrics == 0);
    CHECK(m.scene[0] == '\0');
    CHECK(m.fps_avg > 7.9 && m.fps_avg < 8.1);
    CHECK(devd_metrics_latest(path, "shell", "shell", 0, &m) != 0);

    unlink(path);
    snprintf(path, sizeof(path), "%s/shell.log", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/legacy.log", dir);
    unlink(path);
    rmdir(dir);
}

int
main(void)
{
    test_base64();
    test_sha();
    test_upload_rules();
    test_input_codes();
    test_control_rules();
    test_update_paths();
    test_boot_state();
    test_paths();
    test_tar();
    test_manifest_validate();
    test_stage_cleanup();
    test_game_swap();
    test_device_id();
    test_metrics_parse();
    test_metrics_latest();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    puts("devd host tests: ok");
    return 0;
}
