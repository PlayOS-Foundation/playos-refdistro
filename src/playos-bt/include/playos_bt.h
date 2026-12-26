/*
 * playos_bt.h — playos-bt protocol helpers (Sprint 99)
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef PLAYOS_BT_H
#define PLAYOS_BT_H

#include <stddef.h>

#define PLAYOS_BT_SOCKET_DEFAULT    "/run/playos/bt/bridge.sock"
#define PLAYOS_BT_TRUSTED_GROUP     "playos-trusted"
#define PLAYOS_BT_POWER_FILE        "/data/config/bluetooth-power"
#define PLAYOS_BT_DISCOVERY_DEFAULT 25
#define PLAYOS_BT_DISCOVERY_MIN     10
#define PLAYOS_BT_DISCOVERY_MAX     30
#define PLAYOS_BT_ADDR_LEN          18

/* Request JSON parsing (request bodies are our own small documents). */
int bt_json_str(const char *json, const char *key, char *out, size_t out_sz);
int bt_json_int(const char *json, const char *key, int *out);
int bt_json_bool(const char *json, const char *key, int *out);

/* Validation and classification. */
int bt_valid_address(const char *addr);
int bt_class_is_input(unsigned int cls);
int bt_uuid_is_hid(const char *uuid);
int bt_device_is_listed(int paired, unsigned int cls, int has_hid_uuid);
int bt_json_escape(const char *in, char *out, size_t out_sz);
const char *bt_reason_from_dbus_error(const char *error_name);

#endif
