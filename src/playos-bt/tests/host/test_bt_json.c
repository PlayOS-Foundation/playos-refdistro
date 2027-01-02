/* SPDX-License-Identifier: MIT */
/*
 * test_bt_json.c — host tests for playos-bt protocol helpers (Sprint 99)
 */
#include "playos_bt.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond, what)                                                     \
    do {                                                                      \
        if (cond)                                                             \
            printf("PASS: %s\n", (what));                                     \
        else {                                                                \
            printf("FAIL: %s\n", (what));                                     \
            failures++;                                                       \
        }                                                                     \
    } while (0)

int
main(void)
{
    char buf[64];
    int v;

    printf("== playos-bt protocol tests ==\n");

    CHECK(bt_json_str("{\"address\":\"AA:BB:CC:DD:EE:FF\"}", "address",
                      buf, sizeof(buf)) == 0 &&
          strcmp(buf, "AA:BB:CC:DD:EE:FF") == 0, "json string parse");
    CHECK(bt_json_int("{\"seconds\":25}", "seconds", &v) == 0 && v == 25,
          "json int parse");
    CHECK(bt_json_int("{\"seconds\":\"x\"}", "seconds", &v) != 0,
          "json int rejects string");
    CHECK(bt_json_bool("{\"enabled\":true}", "enabled", &v) == 0 && v == 1,
          "json bool true");
    CHECK(bt_json_bool("{\"enabled\":false}", "enabled", &v) == 0 && v == 0,
          "json bool false");
    CHECK(bt_json_bool("{\"enabled\":1}", "enabled", &v) != 0,
          "json bool rejects number");
    CHECK(bt_json_str("{\"name\":\"a\\\"b\"}", "name", buf, sizeof(buf)) == 0 &&
          strcmp(buf, "a\"b") == 0, "json string unescape");

    CHECK(bt_valid_address("AA:BB:CC:DD:EE:FF"), "valid address");
    CHECK(bt_valid_address("aa:bb:cc:dd:ee:ff"), "valid lowercase address");
    CHECK(!bt_valid_address("AA:BB:CC:DD:EE"), "short address rejected");
    CHECK(!bt_valid_address("AA:BB:CC:DD:EE:GG"), "non-hex address rejected");
    CHECK(!bt_valid_address(NULL), "null address rejected");

    CHECK(bt_class_is_input(0x000540), "peripheral joystick class is input");
    CHECK(bt_class_is_input(0x002580), "peripheral major is input");
    CHECK(!bt_class_is_input(0x000100), "computer major is not input");
    CHECK(!bt_class_is_input(0), "unresolved class is not input");

    CHECK(bt_uuid_is_hid("00001124-0000-1000-8000-00805f9b34fb"),
          "HID UUID detected");
    CHECK(bt_uuid_is_hid("00001812-0000-1000-8000-00805f9b34fb"),
          "HoG UUID detected");
    CHECK(!bt_uuid_is_hid("00001800-0000-1000-8000-00805f9b34fb"),
          "other UUID not HID");

    CHECK(bt_device_is_listed(1, 0x000100, 0),
          "paired device always listed");
    CHECK(bt_device_is_listed(0, 0x000540, 0), "input class listed");
    CHECK(bt_device_is_listed(0, 0, 1), "BLE HID UUID listed with class 0");
    CHECK(!bt_device_is_listed(0, 0, 0), "unresolved non-HID hidden");
    CHECK(!bt_device_is_listed(0, 0x000100, 0), "computer class hidden");

    CHECK(bt_json_escape("a\"b\\c", buf, sizeof(buf)) == 0 &&
          strcmp(buf, "a\\\"b\\\\c") == 0, "json escape");
    CHECK(bt_json_escape("PlayStation 5", buf, 8) == 0 &&
          strlen(buf) < 8, "json escape truncates safely");

    CHECK(strcmp(bt_reason_from_dbus_error("org.bluez.Error.NotReady"),
                 "not_ready") == 0, "NotReady reason");
    CHECK(strcmp(bt_reason_from_dbus_error("org.bluez.Error.AuthenticationFailed"),
                 "auth_failed") == 0, "AuthenticationFailed reason");
    CHECK(strcmp(bt_reason_from_dbus_error("org.bluez.Error.InProgress"),
                 "busy") == 0, "InProgress reason");
    CHECK(strcmp(bt_reason_from_dbus_error(NULL), "failed") == 0,
          "unknown reason fallback");

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("all playos-bt protocol tests passed\n");
    return 0;
}
