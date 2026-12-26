/*
 * bt_json.c — playos-bt JSON, validation and device-filter helpers (Sprint 99)
 *
 * No D-Bus dependency: this is the layer the host tests exercise.
 *
 * SPDX-License-Identifier: MIT
 */
#include "playos_bt.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *
find_key(const char *json, const char *key, size_t *key_len)
{
    char pat[64];
    const char *p;

    if (!json || !key || !key[0])
        return NULL;
    if (snprintf(pat, sizeof(pat), "\"%s\"", key) >= (int)sizeof(pat))
        return NULL;
    p = strstr(json, pat);
    if (!p)
        return NULL;
    p = strchr(p + strlen(pat), ':');
    if (!p)
        return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if (key_len)
        *key_len = (size_t)(p - json);
    return p;
}

int
bt_json_str(const char *json, const char *key, char *out, size_t out_sz)
{
    const char *p;
    size_t j = 0;

    if (!out || out_sz == 0)
        return -1;
    out[0] = '\0';
    p = find_key(json, key, NULL);
    if (!p || *p != '"')
        return -1;
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1])
            p++;
        if (j + 1 < out_sz)
            out[j++] = *p;
        p++;
    }
    if (*p != '"')
        return -1;
    out[j] = '\0';
    return 0;
}

int
bt_json_int(const char *json, const char *key, int *out)
{
    const char *p;
    char *end = NULL;
    long v;

    if (!out)
        return -1;
    p = find_key(json, key, NULL);
    if (!p || (!isdigit((unsigned char)*p) && *p != '-'))
        return -1;
    v = strtol(p, &end, 10);
    if (end == p)
        return -1;
    *out = (int)v;
    return 0;
}

int
bt_json_bool(const char *json, const char *key, int *out)
{
    const char *p;

    if (!out)
        return -1;
    p = find_key(json, key, NULL);
    if (!p)
        return -1;
    if (strncmp(p, "true", 4) == 0) {
        *out = 1;
        return 0;
    }
    if (strncmp(p, "false", 5) == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

int
bt_valid_address(const char *addr)
{
    static const char hex[] = "0123456789abcdefABCDEF";

    if (!addr || strlen(addr) != 17)
        return 0;
    for (int i = 0; i < 17; i++) {
        if ((i % 3) == 2) {
            if (addr[i] != ':')
                return 0;
        } else if (!strchr(hex, addr[i])) {
            return 0;
        }
    }
    return 1;
}

int
bt_class_is_input(unsigned int cls)
{
    unsigned int major = (cls >> 8) & 0x1fu;

    /* Peripheral (0x05) covers gamepads, keyboards, pointing devices. */
    return major == 0x05u;
}

int
bt_uuid_is_hid(const char *uuid)
{
    static const char *const hid_uuids[] = {
        "00001124-0000-1000-8000-00805f9b34fb", /* HID (classic) */
        "00001812-0000-1000-8000-00805f9b34fb", /* HID over GATT */
    };

    if (!uuid)
        return 0;
    for (size_t i = 0; i < sizeof(hid_uuids) / sizeof(hid_uuids[0]); i++) {
        if (strncasecmp(uuid, hid_uuids[i], strlen(hid_uuids[i])) == 0)
            return 1;
    }
    return 0;
}

int
bt_device_is_listed(int paired, unsigned int cls, int has_hid_uuid)
{
    /* Paired devices stay listed so they can be connected or forgotten. */
    if (paired)
        return 1;
    if (has_hid_uuid)
        return 1;
    if (cls == 0)
        return 0; /* unresolved and no HID advertising data yet */
    return bt_class_is_input(cls);
}

int
bt_json_escape(const char *in, char *out, size_t out_sz)
{
    size_t j = 0;

    if (!out || out_sz == 0)
        return -1;
    out[0] = '\0';
    if (!in)
        return 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        char tmp[8];
        const char *src = tmp;

        if (*p == '"' || *p == '\\') {
            snprintf(tmp, sizeof(tmp), "\\%c", *p);
        } else if (*p < 0x20) {
            snprintf(tmp, sizeof(tmp), "\\u%04x", *p);
        } else {
            tmp[0] = (char)*p;
            tmp[1] = '\0';
        }
        size_t n = strlen(src);
        if (j + n + 1 > out_sz)
            break;
        memcpy(out + j, src, n);
        j += n;
    }
    out[j] = '\0';
    return 0;
}

const char *
bt_reason_from_dbus_error(const char *error_name)
{
    if (!error_name || !error_name[0])
        return "failed";
    if (strstr(error_name, "InProgress") != NULL)
        return "busy";
    if (strstr(error_name, "NotReady") != NULL)
        return "not_ready";
    if (strstr(error_name, "NotAvailable") != NULL ||
        strstr(error_name, "DoesNotExist") != NULL ||
        strstr(error_name, "UnknownObject") != NULL)
        return "not_found";
    if (strstr(error_name, "Authentication") != NULL ||
        strstr(error_name, "Rejected") != NULL ||
        strstr(error_name, "Canceled") != NULL)
        return "auth_failed";
    if (strstr(error_name, "AlreadyExists") != NULL)
        return "already_exists";
    return "failed";
}
