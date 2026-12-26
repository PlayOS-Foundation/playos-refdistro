/*
 * main.c — playos-bt: the Bluetooth bridge daemon (Sprint 99, ADR-0025)
 *
 * Owns the trusted side of Bluetooth on top of BlueZ:
 *
 *   shell/init ──JSON──▶ /run/playos/bt/bridge.sock ──▶ playos-bt
 *                                                          │ (libdbus)
 *                                                          ▼
 *                                         private dbus-daemon ─▶ bluetoothd
 *
 * The bridge socket is the same JSON-over-SOCK_SEQPACKET protocol as
 * /run/playos/control.sock (playos-init/ipc/ipc.h); every peer is checked with
 * SO_PEERCRED (root or playos-trusted only, so a game gets EACCES). init relays
 * Bt* requests from control.sock.
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include "playos_bt.h"
#include "ipc.h"

#include <dbus/dbus.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS   8
#define FRAME_MAX     (sizeof(struct playos_ipc_frame) + PLAYOS_IPC_MAX_BODY)
#define TRUSTED_GID   1000
#define MAX_DEVICES   16
#define AGENT_PATH    "/org/playos/bt/agent"
#define BLUEZ_DEST    "org.bluez"
#define BLUEZ_ROOT    "/"
#define ADAPTER_IFACE "org.bluez.Adapter1"
#define DEVICE_IFACE  "org.bluez.Device1"
#define PROPS_IFACE   "org.freedesktop.DBus.Properties"
#define OM_IFACE      "org.freedesktop.DBus.ObjectManager"
#define AGENT_IFACE   "org.bluez.Agent1"
#define AGENT_MGR     "org.bluez.AgentManager1"
#define BUS_PATH      "/run/playos/dbus/system_bus_socket"

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void bt_log(const char *lvl, const char *fmt, ...)
{
    va_list ap;

    fprintf(stderr, "[playos-bt] %s: ", lvl);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static long long
now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000L;
}

static void
appf(char *buf, size_t cap, size_t *off, const char *fmt, ...)
{
    if (*off >= cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *off, cap - *off, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n >= cap - *off)
        *off = cap;
    else
        *off += (size_t)n;
}

/* ── Wire helpers ─────────────────────────────────────────────────────── */

static void
send_fields(int fd, const char *type, const char *fields)
{
    struct playos_ipc_message msg;

    if (playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION, type,
                                     fields, &msg) != 0)
        return;
    if (playos_ipc_frame_write(fd, &msg) != 0)
        bt_log("WARN", "frame_write failed for %s", type);
    playos_ipc_message_free(&msg);
}

static void
reply_accepted(int fd, const char *type, int accepted, const char *reason)
{
    char fields[128];

    if (accepted)
        snprintf(fields, sizeof(fields), "\"accepted\":true");
    else
        snprintf(fields, sizeof(fields),
                 "\"accepted\":false,\"reason\":\"%s\"",
                 (reason && reason[0]) ? reason : "failed");
    send_fields(fd, type, fields);
}

/* ── Sysfs helpers ────────────────────────────────────────────────────── */

static int
read_int_file(const char *path, int *out)
{
    FILE *f = fopen(path, "r");
    int v;

    if (!f)
        return -1;
    if (fscanf(f, "%d", &v) != 1) {
        fclose(f);
        return -1;
    }
    fclose(f);
    *out = v;
    return 0;
}

static int
write_str_file(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = write(fd, s, strlen(s));
    close(fd);
    return n == (ssize_t)strlen(s) ? 0 : -1;
}

/* Returns 1 when a bluetooth rfkill node is soft- or hard-blocked. */
static int
rfkill_blocked(int *soft_out, int *hard_out)
{
    DIR *d = opendir("/sys/class/rfkill");
    struct dirent *e;
    int any = 0, soft = 0, hard = 0;

    if (soft_out)
        *soft_out = 0;
    if (hard_out)
        *hard_out = 0;
    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        char path[512], type[32] = {0};
        FILE *f;
        int sv = 0, hv = 0;

        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), "/sys/class/rfkill/%s/type", e->d_name);
        f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(type, sizeof(type), f) == NULL) {
            fclose(f);
            continue;
        }
        fclose(f);
        if (strncmp(type, "bluetooth", 9) != 0)
            continue;
        any = 1;
        snprintf(path, sizeof(path), "/sys/class/rfkill/%s/soft", e->d_name);
        if (read_int_file(path, &sv) == 0 && sv)
            soft = 1;
        snprintf(path, sizeof(path), "/sys/class/rfkill/%s/hard", e->d_name);
        if (read_int_file(path, &hv) == 0 && hv)
            hard = 1;
    }
    closedir(d);
    if (soft_out)
        *soft_out = soft;
    if (hard_out)
        *hard_out = hard;
    return any ? (soft || hard) : 0;
}

/* Clear any soft bluetooth rfkill block (hard blocks cannot be cleared). */
static void
rfkill_unblock_soft(void)
{
    DIR *d = opendir("/sys/class/rfkill");
    struct dirent *e;

    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        char path[512], type[32] = {0};
        FILE *f;
        int sv = 0;

        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), "/sys/class/rfkill/%s/type", e->d_name);
        f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(type, sizeof(type), f) == NULL) {
            fclose(f);
            continue;
        }
        fclose(f);
        if (strncmp(type, "bluetooth", 9) != 0)
            continue;
        snprintf(path, sizeof(path), "/sys/class/rfkill/%s/soft", e->d_name);
        if (read_int_file(path, &sv) == 0 && sv)
            (void)write_str_file(path, "0");
    }
    closedir(d);
}

static int
sysfs_hci_name(char *out, size_t out_sz)
{
    DIR *d = opendir("/sys/class/bluetooth");
    struct dirent *e;
    int found = 0;

    if (out && out_sz)
        out[0] = '\0';
    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "hci", 3) != 0)
            continue;
        if (out && out_sz) {
            size_t n = strlen(e->d_name);

            if (n >= out_sz)
                n = out_sz - 1;
            memcpy(out, e->d_name, n);
            out[n] = '\0';
        }
        found = 1;
        break;
    }
    closedir(d);
    return found;
}

/* ── Persisted adapter power (default on) ─────────────────────────────── */

static int
read_power_file(void)
{
    FILE *f = fopen(PLAYOS_BT_POWER_FILE, "r");
    int v = 1;

    if (!f)
        return 1;
    if (fscanf(f, "%d", &v) != 1)
        v = 1;
    fclose(f);
    return v ? 1 : 0;
}

static void
write_power_file(int on)
{
    char tmp[256];
    int fd;

    snprintf(tmp, sizeof(tmp), "%s.tmp", PLAYOS_BT_POWER_FILE);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;
    {
        const char *s = on ? "1\n" : "0\n";
        (void)!write(fd, s, strlen(s));
        fsync(fd);
    }
    close(fd);
    if (rename(tmp, PLAYOS_BT_POWER_FILE) != 0)
        unlink(tmp);
}

/* ── Daemon state ─────────────────────────────────────────────────────── */

struct bt_device {
    char address[PLAYOS_BT_ADDR_LEN];
    char name[96];
    int  paired;
    int  connected;
    int  input;
    int  rssi;
    int  rssi_valid;
};

struct bt_objects {
    char adapter_path[128];
    char adapter_name[32];
    int  adapter_found;
    int  adapter_powered;
    struct bt_device devs[MAX_DEVICES];
    int  ndev;
};

struct bt_state {
    DBusConnection *bus;
    int      bus_ready;
    int      agent_registered;
    long long next_bus_retry;
    long long next_agent_retry;
    long long next_adapter_refresh;
    long long next_power_try;

    char     adapter_path[128];
    char     adapter_name[32];
    int      adapter_found;
    int      powered;

    int      discovering;
    long long discovery_until;

    int      pairing;
    char     pair_addr[PLAYOS_BT_ADDR_LEN];
    char     pair_path[160];
    char     pair_result[16];
    char     pair_reason[32];
    char     agent_reject[32];
    DBusPendingCall *pair_call;

    DBusPendingCall *connect_call;
    char     connect_addr[PLAYOS_BT_ADDR_LEN];

    char     last_addr[PLAYOS_BT_ADDR_LEN];
    char     last_result[16];
    char     last_reason[32];

    int      power_applied;
};

static void
device_uppercase_addr(const char *in, char *out, size_t out_sz)
{
    size_t i = 0;

    for (; in[i] && i + 1 < out_sz; i++)
        out[i] = (char)(in[i] >= 'a' && in[i] <= 'z'
                        ? in[i] - 'a' + 'A' : in[i]);
    out[i] = '\0';
}

/* BlueZ names device objects /org/bluez/hciX/dev_AA_BB_CC_DD_EE_FF. */
static void
device_path_for(const char *adapter_path, const char *addr, char *out,
                size_t out_sz)
{
    char up[PLAYOS_BT_ADDR_LEN], under[PLAYOS_BT_ADDR_LEN];
    size_t i;

    device_uppercase_addr(addr, up, sizeof(up));
    for (i = 0; up[i] && i + 1 < sizeof(under); i++)
        under[i] = up[i] == ':' ? '_' : up[i];
    under[i] = '\0';
    snprintf(out, out_sz, "%s/dev_%s", adapter_path, under);
}

/* ── D-Bus calls ──────────────────────────────────────────────────────── */

static void
error_name_from_reply(DBusMessage *reply, char *out, size_t out_sz)
{
    const char *name;

    if (out && out_sz)
        out[0] = '\0';
    if (!reply || !out || out_sz == 0)
        return;
    name = dbus_message_get_error_name(reply);
    if (!name)
        name = dbus_message_get_member(reply);
    if (name)
        snprintf(out, out_sz, "%s", name);
}

static DBusMessage *
call_sync(struct bt_state *st, const char *path, const char *iface,
          const char *method, int timeout_ms, char *reason,
          size_t reason_sz, DBusMessage **reply_out)
{
    DBusMessage *msg, *reply;
    DBusError err;
    char errname[128] = {0};

    if (reply_out)
        *reply_out = NULL;
    if (!st->bus_ready || !st->bus)
        return NULL;
    msg = dbus_message_new_method_call(BLUEZ_DEST, path, iface, method);
    if (!msg)
        return NULL;
    dbus_error_init(&err);
    reply = dbus_connection_send_with_reply_and_block(st->bus, msg,
                                                      timeout_ms, &err);
    dbus_message_unref(msg);
    if (!reply) {
        if (dbus_error_is_set(&err)) {
            snprintf(errname, sizeof(errname), "%s", err.name);
            dbus_error_free(&err);
        }
        if (reason && reason_sz) {
            reason[0] = '\0';
            snprintf(reason, reason_sz, "%s",
                     bt_reason_from_dbus_error(errname));
        }
        return NULL;
    }
    if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
        error_name_from_reply(reply, errname, sizeof(errname));
        dbus_message_unref(reply);
        if (reason && reason_sz) {
            reason[0] = '\0';
            snprintf(reason, reason_sz, "%s",
                     bt_reason_from_dbus_error(errname));
        }
        return NULL;
    }
    if (reply_out) {
        *reply_out = reply;
        return reply;
    }
    dbus_message_unref(reply);
    return (DBusMessage *)1; /* non-NULL success sentinel */
}

static int
set_property_bool(struct bt_state *st, const char *path, const char *iface,
                  const char *prop, int value, char *reason,
                  size_t reason_sz)
{
    DBusMessage *msg, *reply;
    DBusMessageIter it, var;
    const char *iface_s = iface, *prop_s = prop;
    dbus_bool_t b = value ? TRUE : FALSE;
    DBusError err;
    char errname[128] = {0};

    if (!st->bus_ready || !st->bus)
        return -1;
    msg = dbus_message_new_method_call(BLUEZ_DEST, path, PROPS_IFACE, "Set");
    if (!msg)
        return -1;
    dbus_message_iter_init_append(msg, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &iface_s);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &prop_s);
    dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "b", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &b);
    dbus_message_iter_close_container(&it, &var);

    dbus_error_init(&err);
    reply = dbus_connection_send_with_reply_and_block(st->bus, msg, 2000, &err);
    dbus_message_unref(msg);
    if (!reply) {
        if (dbus_error_is_set(&err)) {
            snprintf(errname, sizeof(errname), "%s", err.name);
            dbus_error_free(&err);
        }
        if (reason && reason_sz)
            snprintf(reason, reason_sz, "%s",
                     bt_reason_from_dbus_error(errname));
        return -1;
    }
    if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
        error_name_from_reply(reply, errname, sizeof(errname));
        dbus_message_unref(reply);
        if (reason && reason_sz)
            snprintf(reason, reason_sz, "%s",
                     bt_reason_from_dbus_error(errname));
        return -1;
    }
    dbus_message_unref(reply);
    return 0;
}

/* Parse GetManagedObjects into adapter + filtered device list. */
static void
parse_device_props(struct bt_device *d, DBusMessageIter *props_arr, int *cls,
                   int *has_hid, int *list_ok)
{
    while (dbus_message_iter_get_arg_type(props_arr) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry, var;
        const char *key;

        dbus_message_iter_recurse(props_arr, &entry);
        if (dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_STRING) {
            dbus_message_iter_next(props_arr);
            continue;
        }
        dbus_message_iter_get_basic(&entry, &key);
        if (!dbus_message_iter_next(&entry) ||
            dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_VARIANT) {
            dbus_message_iter_next(props_arr);
            continue;
        }
        dbus_message_iter_recurse(&entry, &var);
        {
            int t = dbus_message_iter_get_arg_type(&var);

            if (strcmp(key, "Address") == 0 && t == DBUS_TYPE_STRING) {
                const char *s = NULL;
                dbus_message_iter_get_basic(&var, &s);
                if (s)
                    snprintf(d->address, sizeof(d->address), "%s", s);
            } else if ((strcmp(key, "Name") == 0 ||
                        strcmp(key, "Alias") == 0) &&
                       t == DBUS_TYPE_STRING) {
                const char *s = NULL;
                dbus_message_iter_get_basic(&var, &s);
                if (s && s[0] && (d->name[0] == '\0' ||
                                  strcmp(key, "Name") == 0))
                    snprintf(d->name, sizeof(d->name), "%s", s);
            } else if (strcmp(key, "Paired") == 0 &&
                       t == DBUS_TYPE_BOOLEAN) {
                dbus_bool_t b = FALSE;
                dbus_message_iter_get_basic(&var, &b);
                d->paired = b ? 1 : 0;
            } else if (strcmp(key, "Connected") == 0 &&
                       t == DBUS_TYPE_BOOLEAN) {
                dbus_bool_t b = FALSE;
                dbus_message_iter_get_basic(&var, &b);
                d->connected = b ? 1 : 0;
            } else if (strcmp(key, "Class") == 0 &&
                       t == DBUS_TYPE_UINT32) {
                dbus_uint32_t u = 0;
                dbus_message_iter_get_basic(&var, &u);
                *cls = (int)u;
            } else if (strcmp(key, "RSSI") == 0 &&
                       t == DBUS_TYPE_INT16) {
                dbus_int16_t r = 0;
                dbus_message_iter_get_basic(&var, &r);
                d->rssi = (int)r;
                d->rssi_valid = 1;
            } else if (strcmp(key, "UUIDs") == 0 &&
                       t == DBUS_TYPE_ARRAY) {
                DBusMessageIter ua;
                dbus_message_iter_recurse(&var, &ua);
                while (dbus_message_iter_get_arg_type(&ua) ==
                       DBUS_TYPE_STRING) {
                    const char *u = NULL;
                    dbus_message_iter_get_basic(&ua, &u);
                    if (u && bt_uuid_is_hid(u))
                        *has_hid = 1;
                    dbus_message_iter_next(&ua);
                }
            } else if (strcmp(key, "Icon") == 0 &&
                       t == DBUS_TYPE_STRING) {
                const char *s = NULL;
                dbus_message_iter_get_basic(&var, &s);
                if (s && strncmp(s, "input-", 6) == 0)
                    *has_hid = 1;
            }
        }
        dbus_message_iter_next(props_arr);
    }
    (void)list_ok;
}

static int
fetch_objects(struct bt_state *st, struct bt_objects *out)
{
    DBusMessage *reply = NULL;
    DBusMessageIter it, arr;

    memset(out, 0, sizeof(*out));
    if (!call_sync(st, BLUEZ_ROOT, OM_IFACE, "GetManagedObjects", 2000, NULL,
                   0, &reply))
        return -1;
    if (!dbus_message_iter_init(reply, &it) ||
        dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) {
        dbus_message_unref(reply);
        return -1;
    }
    dbus_message_iter_recurse(&it, &arr);
    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry, ifaces;
        const char *path = NULL;
        int is_adapter = 0, adapter_powered = 0;
        struct bt_device dev;
        int cls = 0, has_hid = 0, is_device = 0;
        int list_ok = 0;

        memset(&dev, 0, sizeof(dev));
        dbus_message_iter_recurse(&arr, &entry);
        if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_OBJECT_PATH ||
            dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
            dbus_message_iter_get_basic(&entry, &path);
        }
        if (!dbus_message_iter_next(&entry) ||
            dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_ARRAY) {
            dbus_message_iter_next(&arr);
            continue;
        }
        dbus_message_iter_recurse(&entry, &ifaces);
        while (dbus_message_iter_get_arg_type(&ifaces) ==
               DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter ientry, props;
            const char *iface = NULL;

            dbus_message_iter_recurse(&ifaces, &ientry);
            if (dbus_message_iter_get_arg_type(&ientry) == DBUS_TYPE_STRING)
                dbus_message_iter_get_basic(&ientry, &iface);
            if (iface && dbus_message_iter_next(&ientry) &&
                dbus_message_iter_get_arg_type(&ientry) == DBUS_TYPE_ARRAY) {
                dbus_message_iter_recurse(&ientry, &props);
                if (strcmp(iface, ADAPTER_IFACE) == 0) {
                    is_adapter = 1;
                    while (dbus_message_iter_get_arg_type(&props) ==
                           DBUS_TYPE_DICT_ENTRY) {
                        DBusMessageIter pentry, var;
                        const char *key = NULL;

                        dbus_message_iter_recurse(&props, &pentry);
                        if (dbus_message_iter_get_arg_type(&pentry) ==
                            DBUS_TYPE_STRING)
                            dbus_message_iter_get_basic(&pentry, &key);
                        if (key && dbus_message_iter_next(&pentry) &&
                            dbus_message_iter_get_arg_type(&pentry) ==
                                DBUS_TYPE_VARIANT) {
                            dbus_message_iter_recurse(&pentry, &var);
                            if (strcmp(key, "Powered") == 0 &&
                                dbus_message_iter_get_arg_type(&var) ==
                                    DBUS_TYPE_BOOLEAN) {
                                dbus_bool_t b = FALSE;
                                dbus_message_iter_get_basic(&var, &b);
                                adapter_powered = b ? 1 : 0;
                            }
                        }
                        dbus_message_iter_next(&props);
                    }
                } else if (strcmp(iface, DEVICE_IFACE) == 0) {
                    is_device = 1;
                    parse_device_props(&dev, &props, &cls, &has_hid,
                                       &list_ok);
                }
            }
            dbus_message_iter_next(&ifaces);
        }
        if (is_adapter && path && !out->adapter_found) {
            const char *base = strrchr(path, '/');

            out->adapter_found = 1;
            out->adapter_powered = adapter_powered;
            snprintf(out->adapter_path, sizeof(out->adapter_path), "%s",
                     path);
            snprintf(out->adapter_name, sizeof(out->adapter_name), "%s",
                     base ? base + 1 : path);
            if (st) {
                st->adapter_found = 1;
                st->powered = adapter_powered;
                snprintf(st->adapter_path, sizeof(st->adapter_path), "%s",
                         path);
                snprintf(st->adapter_name, sizeof(st->adapter_name), "%s",
                         base ? base + 1 : path);
            }
        } else if (is_device && dev.address[0] &&
                   out->ndev < MAX_DEVICES) {
            dev.input = dev.paired || has_hid || bt_class_is_input((unsigned)cls);
            if (bt_device_is_listed(dev.paired, (unsigned)cls, has_hid)) {
                if (dev.name[0] == '\0')
                    snprintf(dev.name, sizeof(dev.name), "%s", dev.address);
                out->devs[out->ndev++] = dev;
            }
        }
        dbus_message_iter_next(&arr);
    }
    dbus_message_unref(reply);
    return 0;
}

static int
build_status_fields(struct bt_state *st, char *out, size_t cap)
{
    struct bt_objects obj;
    char hci[32] = {0};
    int present, rfkill, soft = 0, hard = 0;
    size_t off = 0;

    memset(&obj, 0, sizeof(obj));
    if (st->bus_ready)
        (void)fetch_objects(st, &obj);
    if (!obj.adapter_found) {
        /* The bus or bluetoothd may still be coming up; sysfs tells the truth
         * about the radio itself. */
        st->adapter_found = 0;
        st->powered = 0;
    }
    present = obj.adapter_found || sysfs_hci_name(hci, sizeof(hci));
    rfkill = rfkill_blocked(&soft, &hard);

    appf(out, cap, &off,
         "\"supported\":true,\"present\":%s,\"adapter\":\"",
         present ? "true" : "false");
    appf(out, cap, &off, "%s",
         obj.adapter_found ? obj.adapter_name : hci);
    appf(out, cap, &off,
         "\",\"powered\":%s,\"discovering\":%s,\"rfkill_blocked\":%s,",
         (st->powered && !rfkill) ? "true" : "false",
         st->discovering ? "true" : "false",
         rfkill ? "true" : "false");
    appf(out, cap, &off,
         "\"pairing\":%s,\"pair_address\":\"%s\","
         "\"pair_result\":\"%s\",\"pair_reason\":\"%s\",",
         st->pairing ? "true" : "false", st->pair_addr,
         st->pair_result, st->pair_reason);
    appf(out, cap, &off,
         "\"last_address\":\"%s\",\"last_result\":\"%s\","
         "\"last_reason\":\"%s\",\"devices\":[",
         st->last_addr, st->last_result, st->last_reason);
    for (int i = 0; i < obj.ndev; i++) {
        char esc[192];
        const struct bt_device *d = &obj.devs[i];

        bt_json_escape(d->name, esc, sizeof(esc));
        appf(out, cap, &off,
             "%s{\"address\":\"%s\",\"name\":\"%s\",\"paired\":%s,"
             "\"connected\":%s,\"input\":%s,\"rssi\":%d}",
             i ? "," : "", d->address, esc,
             d->paired ? "true" : "false",
             d->connected ? "true" : "false",
             d->input ? "true" : "false",
             d->rssi_valid ? d->rssi : 0);
    }
    appf(out, cap, &off, "]");
    return 0;
}

/* ── BlueZ agent (NoInputNoOutput, accept only the initiated pairing) ─── */

static int
agent_device_matches(struct bt_state *st, DBusMessage *msg)
{
    const char *path = NULL;
    DBusMessageIter it;

    if (!st->pair_path[0] || !dbus_message_iter_init(msg, &it))
        return 0;
    if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_OBJECT_PATH ||
        dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING)
        dbus_message_iter_get_basic(&it, &path);
    return path && strcmp(path, st->pair_path) == 0;
}

static DBusHandlerResult
send_empty_reply(DBusConnection *conn, DBusMessage *msg)
{
    DBusMessage *r = dbus_message_new_method_return(msg);
    if (r) {
        dbus_connection_send(conn, r, NULL);
        dbus_message_unref(r);
    }
    return DBUS_HANDLER_RESULT_HANDLED;
}

static DBusHandlerResult
send_agent_error(DBusConnection *conn, DBusMessage *msg, const char *text)
{
    DBusMessage *e = dbus_message_new_error(msg, "org.bluez.Error.Rejected",
                                            text);
    if (e) {
        dbus_connection_send(conn, e, NULL);
        dbus_message_unref(e);
    }
    return DBUS_HANDLER_RESULT_HANDLED;
}

static DBusHandlerResult
agent_message(DBusConnection *conn, DBusMessage *msg, void *data)
{
    struct bt_state *st = data;
    const char *member;

    if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    if (dbus_message_get_interface(msg) &&
        strcmp(dbus_message_get_interface(msg), AGENT_IFACE) != 0)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    member = dbus_message_get_member(msg);
    if (!member)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

    if (strcmp(member, "Release") == 0)
        return send_empty_reply(conn, msg);
    if (strcmp(member, "RequestPinCode") == 0 ||
        strcmp(member, "RequestPasskey") == 0) {
        snprintf(st->agent_reject, sizeof(st->agent_reject), "%s",
                 "passkey_unsupported");
        return send_agent_error(conn, msg, "passkey_unsupported");
    }
    if (strcmp(member, "DisplayPinCode") == 0 ||
        strcmp(member, "DisplayPasskey") == 0)
        return send_empty_reply(conn, msg);
    if (strcmp(member, "RequestConfirmation") == 0 ||
        strcmp(member, "RequestAuthorization") == 0) {
        if (agent_device_matches(st, msg))
            return send_empty_reply(conn, msg);
        return send_agent_error(conn, msg, "not_requested");
    }
    if (strcmp(member, "AuthorizeService") == 0) {
        if (agent_device_matches(st, msg))
            return send_empty_reply(conn, msg);
        return send_agent_error(conn, msg, "not_requested");
    }
    if (strcmp(member, "Cancel") == 0) {
        if (!st->agent_reject[0])
            snprintf(st->agent_reject, sizeof(st->agent_reject), "%s",
                     "auth_failed");
        return send_empty_reply(conn, msg);
    }
    return send_agent_error(conn, msg, "unknown_method");
}

static const DBusObjectPathVTable agent_vtable = {
    .unregister_function = NULL,
    .message_function = agent_message,
};

static int
register_agent(struct bt_state *st)
{
    DBusMessage *msg, *reply;
    DBusMessageIter it;
    DBusError err;
    const char *path = AGENT_PATH, *cap = "NoInputNoOutput";
    char errname[128] = {0};

    if (!st->bus_ready || !st->bus)
        return -1;
    msg = dbus_message_new_method_call(BLUEZ_DEST, "/org/bluez", AGENT_MGR,
                                       "RegisterAgent");
    if (!msg)
        return -1;
    dbus_message_iter_init_append(msg, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &path);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &cap);
    dbus_error_init(&err);
    reply = dbus_connection_send_with_reply_and_block(st->bus, msg, 2000,
                                                      &err);
    dbus_message_unref(msg);
    if (!reply) {
        if (dbus_error_is_set(&err)) {
            snprintf(errname, sizeof(errname), "%s", err.name);
            if (strstr(errname, "AlreadyExists") != NULL)
                st->agent_registered = 1;
            dbus_error_free(&err);
        }
        return st->agent_registered ? 0 : -1;
    }
    if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
        error_name_from_reply(reply, errname, sizeof(errname));
        if (strstr(errname, "AlreadyExists") != NULL)
            st->agent_registered = 1;
        dbus_message_unref(reply);
        return st->agent_registered ? 0 : -1;
    }
    dbus_message_unref(reply);
    st->agent_registered = 1;
    bt_log("INFO", "registered BlueZ agent (NoInputNoOutput)");
    return 0;
}

/* ── Adapter / discovery / pairing operations ─────────────────────────── */

static void
apply_saved_power(struct bt_state *st)
{
    int want = read_power_file();
    int soft = 0, hard = 0;
    char reason[32] = {0};

    if (!st->adapter_found || !st->bus_ready)
        return;
    if (rfkill_blocked(&soft, &hard)) {
        if (hard) {
            bt_log("INFO", "adapter power deferred: bluetooth rfkill hard-blocked");
            st->power_applied = 1;
            return;
        }
        if (want)
            rfkill_unblock_soft();
    }
    if (set_property_bool(st, st->adapter_path, ADAPTER_IFACE, "Powered",
                          want, reason, sizeof(reason)) == 0) {
        st->powered = want;
        st->power_applied = 1;
        bt_log("INFO", "adapter power applied: %s (persisted=%d)",
               want ? "on" : "off", want);
    } else {
        bt_log("WARN", "adapter power apply failed: %s", reason);
    }
}

static void
stop_discovery_now(struct bt_state *st, int clear_pairable)
{
    char reason[32] = {0};

    if (!st->adapter_found)
        return;
    if (st->discovering) {
        (void)call_sync(st, st->adapter_path, ADAPTER_IFACE,
                        "StopDiscovery", 2000, reason, sizeof(reason), NULL);
        bt_log("INFO", "discovery stopped");
    }
    st->discovering = 0;
    st->discovery_until = 0;
    if (clear_pairable && !st->pairing) {
        char r2[32];
        (void)set_property_bool(st, st->adapter_path, ADAPTER_IFACE,
                                "Pairable", 0, r2, sizeof(r2));
    }
}

static int
adapter_ready_check(struct bt_state *st, char *reason, size_t reason_sz)
{
    int soft = 0, hard = 0;

    if (!st->adapter_found)
        return -1;
    if (rfkill_blocked(&soft, &hard)) {
        snprintf(reason, reason_sz, "rfkill_blocked");
        return -1;
    }
    return 0;
}

/* ── Async pending-call completion ────────────────────────────────────── */

static void
pair_pending_complete(struct bt_state *st)
{
    DBusMessage *reply;
    char errname[128] = {0};
    int ok;

    if (!st->pair_call || !dbus_pending_call_get_completed(st->pair_call))
        return;
    reply = dbus_pending_call_steal_reply(st->pair_call);
    ok = reply && dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_ERROR;
    if (!ok) {
        char reason[32];

        error_name_from_reply(reply, errname, sizeof(errname));
        if (st->agent_reject[0])
            snprintf(reason, sizeof(reason), "%s", st->agent_reject);
        else
            snprintf(reason, sizeof(reason), "%s",
                     bt_reason_from_dbus_error(errname));
        if (strcmp(reason, "already_exists") == 0) {
            ok = 1;
        } else {
            snprintf(st->pair_result, sizeof(st->pair_result), "%s",
                     "failed");
            snprintf(st->pair_reason, sizeof(st->pair_reason), "%s",
                     reason);
            bt_log("WARN", "pair %s failed (%s%s%s)", st->pair_addr, reason,
                   errname[0] ? ": " : "", errname);
        }
    }
    if (ok) {
        char tr[32];

        (void)set_property_bool(st, st->pair_path, DEVICE_IFACE, "Trusted",
                                1, tr, sizeof(tr));
        snprintf(st->pair_result, sizeof(st->pair_result), "%s", "paired");
        st->pair_reason[0] = '\0';
        bt_log("INFO", "pair %s succeeded", st->pair_addr);
    }
    if (reply)
        dbus_message_unref(reply);
    dbus_pending_call_unref(st->pair_call);
    st->pair_call = NULL;
    st->pairing = 0;
    st->agent_reject[0] = '\0';
    {
        char r2[32];
        (void)set_property_bool(st, st->adapter_path, ADAPTER_IFACE,
                                "Pairable", 0, r2, sizeof(r2));
    }
}

static void
connect_pending_complete(struct bt_state *st)
{
    DBusMessage *reply;
    char errname[128] = {0};
    int ok;

    if (!st->connect_call || !dbus_pending_call_get_completed(st->connect_call))
        return;
    reply = dbus_pending_call_steal_reply(st->connect_call);
    ok = reply && dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_ERROR;
    snprintf(st->last_addr, sizeof(st->last_addr), "%s", st->connect_addr);
    if (ok) {
        snprintf(st->last_result, sizeof(st->last_result), "%s", "ok");
        st->last_reason[0] = '\0';
        bt_log("INFO", "connect %s succeeded", st->connect_addr);
    } else {
        char reason[32];

        error_name_from_reply(reply, errname, sizeof(errname));
        snprintf(reason, sizeof(reason), "%s",
                 bt_reason_from_dbus_error(errname));
        if (strcmp(reason, "failed") == 0 || strcmp(reason, "not_found") == 0)
            snprintf(reason, sizeof(reason), "%s", "connect_failed");
        snprintf(st->last_result, sizeof(st->last_result), "%s", "failed");
        snprintf(st->last_reason, sizeof(st->last_reason), "%s", reason);
        bt_log("WARN", "connect %s failed (%s%s%s)", st->connect_addr,
               reason, errname[0] ? ": " : "", errname);
    }
    if (reply)
        dbus_message_unref(reply);
    dbus_pending_call_unref(st->connect_call);
    st->connect_call = NULL;
}

/* ── Request handlers ─────────────────────────────────────────────────── */

static void
handle_status(struct bt_state *st, int fd)
{
    char fields[16384];

    build_status_fields(st, fields, sizeof(fields));
    send_fields(fd, "BtStatusReport", fields);
}

static void
handle_set_powered(struct bt_state *st, int fd, const char *json)
{
    int on;

    if (bt_json_bool(json, "enabled", &on) != 0) {
        reply_accepted(fd, "BtSetPowered", 0, "invalid");
        return;
    }
    if (!st->adapter_found) {
        reply_accepted(fd, "BtSetPowered", 0, "not_ready");
        return;
    }
    if (on) {
        int soft = 0, hard = 0;

        if (rfkill_blocked(&soft, &hard)) {
            if (hard) {
                reply_accepted(fd, "BtSetPowered", 0, "rfkill_blocked");
                return;
            }
            rfkill_unblock_soft();
        }
    }
    {
        char reason[32] = {0};

        if (set_property_bool(st, st->adapter_path, ADAPTER_IFACE, "Powered",
                              on, reason, sizeof(reason)) != 0) {
            reply_accepted(fd, "BtSetPowered", 0,
                           reason[0] ? reason : "failed");
            return;
        }
    }
    st->powered = on;
    write_power_file(on);
    bt_log("INFO", "power -> %s", on ? "on" : "off");
    reply_accepted(fd, "BtSetPowered", 1, NULL);
}

static int
start_discovery(struct bt_state *st, int seconds, char *reason,
                size_t reason_sz)
{
    DBusMessage *msg, *reply;
    DBusMessageIter it, dict, var;
    DBusError err;

    if (!st->adapter_found) {
        snprintf(reason, reason_sz, "not_ready");
        return -1;
    }
    if (adapter_ready_check(st, reason, reason_sz) != 0)
        return -1;
    if (!st->powered) {
        snprintf(reason, reason_sz, "not_ready");
        return -1;
    }
    if (st->discovering)
        stop_discovery_now(st, 0);
    {
        char r[32];
        (void)set_property_bool(st, st->adapter_path, ADAPTER_IFACE,
                                "Pairable", 1, r, sizeof(r));
    }
    /* Discovery filter: keep transport auto (BR/EDR + LE) and duplicate data
     * so BLE advertisements with HID UUIDs are visible before pairing. */
    msg = dbus_message_new_method_call(BLUEZ_DEST, st->adapter_path,
                                       ADAPTER_IFACE, "SetDiscoveryFilter");
    if (msg) {
        dbus_message_iter_init_append(msg, &it);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
        {
            const char *k = "Transport", *v = "auto";
            dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY,
                                             NULL, &var);
            dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &k);
            {
                DBusMessageIter vv;
                dbus_message_iter_open_container(&var, DBUS_TYPE_VARIANT,
                                                 "s", &vv);
                dbus_message_iter_append_basic(&vv, DBUS_TYPE_STRING, &v);
                dbus_message_iter_close_container(&var, &vv);
            }
            dbus_message_iter_close_container(&dict, &var);
        }
        dbus_message_iter_close_container(&it, &dict);
        dbus_error_init(&err);
        reply = dbus_connection_send_with_reply_and_block(st->bus, msg, 2000,
                                                          &err);
        if (!reply) {
            if (dbus_error_is_set(&err))
                dbus_error_free(&err);
        } else {
            dbus_message_unref(reply);
        }
        dbus_message_unref(msg);
    }
    if (!call_sync(st, st->adapter_path, ADAPTER_IFACE, "StartDiscovery",
                   3000, reason, reason_sz, NULL)) {
        if (strcmp(reason, "busy") != 0)
            snprintf(reason, reason_sz, "%s",
                     reason[0] ? reason : "failed");
        return -1;
    }
    st->discovering = 1;
    st->discovery_until = now_ms() + (long long)seconds * 1000LL;
    bt_log("INFO", "discovery started for %d s", seconds);
    return 0;
}

static void
handle_start_discovery(struct bt_state *st, int fd, const char *json)
{
    int seconds = PLAYOS_BT_DISCOVERY_DEFAULT;
    char reason[32] = {0};

    if (strstr(json, "\"seconds\"") != NULL) {
        if (bt_json_int(json, "seconds", &seconds) != 0 ||
            seconds < PLAYOS_BT_DISCOVERY_MIN ||
            seconds > PLAYOS_BT_DISCOVERY_MAX) {
            reply_accepted(fd, "BtStartDiscovery", 0, "invalid");
            return;
        }
    }
    if (start_discovery(st, seconds, reason, sizeof(reason)) != 0) {
        reply_accepted(fd, "BtStartDiscovery", 0,
                       reason[0] ? reason : "failed");
        return;
    }
    reply_accepted(fd, "BtStartDiscovery", 1, NULL);
}

static void
handle_stop_discovery(struct bt_state *st, int fd)
{
    stop_discovery_now(st, 1);
    reply_accepted(fd, "BtStopDiscovery", 1, NULL);
}

static void
handle_pair(struct bt_state *st, int fd, const char *json)
{
    char addr[PLAYOS_BT_ADDR_LEN], up[PLAYOS_BT_ADDR_LEN];
    char reason[32] = {0};
    DBusMessage *msg;
    DBusPendingCall *pending = NULL;

    if (bt_json_str(json, "address", addr, sizeof(addr)) != 0 ||
        !bt_valid_address(addr)) {
        reply_accepted(fd, "BtPair", 0, "invalid");
        return;
    }
    if (!st->adapter_found) {
        reply_accepted(fd, "BtPair", 0, "not_ready");
        return;
    }
    if (adapter_ready_check(st, reason, sizeof(reason)) != 0) {
        reply_accepted(fd, "BtPair", 0, reason);
        return;
    }
    if (!st->powered) {
        reply_accepted(fd, "BtPair", 0, "not_ready");
        return;
    }
    if (st->pairing || st->pair_call || st->connect_call) {
        reply_accepted(fd, "BtPair", 0, "busy");
        return;
    }
    if (!st->agent_registered) {
        st->next_agent_retry = 0;
        (void)register_agent(st);
    }
    stop_discovery_now(st, 0);
    device_uppercase_addr(addr, up, sizeof(up));
    snprintf(st->pair_addr, sizeof(st->pair_addr), "%s", up);
    device_path_for(st->adapter_path, up, st->pair_path,
                    sizeof(st->pair_path));
    st->pairing = 1;
    st->pair_result[0] = '\0';
    st->pair_reason[0] = '\0';
    st->agent_reject[0] = '\0';
    {
        char r[32];
        (void)set_property_bool(st, st->adapter_path, ADAPTER_IFACE,
                                "Pairable", 1, r, sizeof(r));
    }

    msg = dbus_message_new_method_call(BLUEZ_DEST, st->pair_path,
                                       DEVICE_IFACE, "Pair");
    if (!msg || !dbus_connection_send_with_reply(st->bus, msg, &pending,
                                                 45000)) {
        if (msg)
            dbus_message_unref(msg);
        st->pairing = 0;
        reply_accepted(fd, "BtPair", 0, "failed");
        return;
    }
    dbus_message_unref(msg);
    if (!pending) {
        st->pairing = 0;
        reply_accepted(fd, "BtPair", 0, "failed");
        return;
    }
    st->pair_call = pending;
    bt_log("INFO", "pairing %s requested", st->pair_addr);
    reply_accepted(fd, "BtPair", 1, NULL);
}

static void
handle_connect(struct bt_state *st, int fd, const char *json)
{
    char addr[PLAYOS_BT_ADDR_LEN], path[160];
    char reason[32] = {0};
    DBusMessage *msg;
    DBusPendingCall *pending = NULL;

    if (bt_json_str(json, "address", addr, sizeof(addr)) != 0 ||
        !bt_valid_address(addr)) {
        reply_accepted(fd, "BtConnect", 0, "invalid");
        return;
    }
    if (!st->adapter_found) {
        reply_accepted(fd, "BtConnect", 0, "not_ready");
        return;
    }
    if (adapter_ready_check(st, reason, sizeof(reason)) != 0) {
        reply_accepted(fd, "BtConnect", 0, reason);
        return;
    }
    if (!st->powered) {
        reply_accepted(fd, "BtConnect", 0, "not_ready");
        return;
    }
    if (st->connect_call || st->pairing) {
        reply_accepted(fd, "BtConnect", 0, "busy");
        return;
    }
    stop_discovery_now(st, 1);
    device_path_for(st->adapter_path, addr, path, sizeof(path));
    msg = dbus_message_new_method_call(BLUEZ_DEST, path, DEVICE_IFACE,
                                       "Connect");
    if (!msg || !dbus_connection_send_with_reply(st->bus, msg, &pending,
                                                 20000)) {
        if (msg)
            dbus_message_unref(msg);
        reply_accepted(fd, "BtConnect", 0, "connect_failed");
        return;
    }
    dbus_message_unref(msg);
    if (!pending) {
        reply_accepted(fd, "BtConnect", 0, "connect_failed");
        return;
    }
    st->connect_call = pending;
    device_uppercase_addr(addr, st->connect_addr, sizeof(st->connect_addr));
    st->last_addr[0] = '\0';
    st->last_result[0] = '\0';
    st->last_reason[0] = '\0';
    bt_log("INFO", "connect %s requested", st->connect_addr);
    reply_accepted(fd, "BtConnect", 1, NULL);
}

static void
handle_disconnect(struct bt_state *st, int fd, const char *json)
{
    char addr[PLAYOS_BT_ADDR_LEN], path[160], reason[32] = {0};

    if (bt_json_str(json, "address", addr, sizeof(addr)) != 0 ||
        !bt_valid_address(addr)) {
        reply_accepted(fd, "BtDisconnect", 0, "invalid");
        return;
    }
    if (!st->adapter_found) {
        reply_accepted(fd, "BtDisconnect", 0, "not_ready");
        return;
    }
    device_path_for(st->adapter_path, addr, path, sizeof(path));
    if (!call_sync(st, path, DEVICE_IFACE, "Disconnect", 3000, reason,
                   sizeof(reason), NULL)) {
        reply_accepted(fd, "BtDisconnect", 0,
                       strcmp(reason, "failed") == 0 ? "connect_failed"
                                                     : reason);
        return;
    }
    bt_log("INFO", "disconnect %s requested", addr);
    reply_accepted(fd, "BtDisconnect", 1, NULL);
}

static void
handle_forget(struct bt_state *st, int fd, const char *json)
{
    char addr[PLAYOS_BT_ADDR_LEN], path[160], reason[32] = {0};
    DBusMessage *msg, *reply;
    DBusMessageIter it;
    const char *p = path;
    DBusError err;
    char errname[128] = {0};

    if (bt_json_str(json, "address", addr, sizeof(addr)) != 0 ||
        !bt_valid_address(addr)) {
        reply_accepted(fd, "BtForget", 0, "invalid");
        return;
    }
    if (!st->adapter_found) {
        reply_accepted(fd, "BtForget", 0, "not_ready");
        return;
    }
    device_path_for(st->adapter_path, addr, path, sizeof(path));
    msg = dbus_message_new_method_call(BLUEZ_DEST, st->adapter_path,
                                       ADAPTER_IFACE, "RemoveDevice");
    if (!msg) {
        reply_accepted(fd, "BtForget", 0, "forget_failed");
        return;
    }
    dbus_message_iter_init_append(msg, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &p);
    dbus_error_init(&err);
    reply = dbus_connection_send_with_reply_and_block(st->bus, msg, 3000,
                                                      &err);
    dbus_message_unref(msg);
    if (!reply) {
        if (dbus_error_is_set(&err)) {
            snprintf(errname, sizeof(errname), "%s", err.name);
            dbus_error_free(&err);
        }
        snprintf(reason, sizeof(reason), "%s",
                 bt_reason_from_dbus_error(errname));
        reply_accepted(fd, "BtForget", 0,
                       strcmp(reason, "not_found") == 0 ? "not_found"
                                                        : "forget_failed");
        return;
    }
    if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
        error_name_from_reply(reply, errname, sizeof(errname));
        dbus_message_unref(reply);
        snprintf(reason, sizeof(reason), "%s",
                 bt_reason_from_dbus_error(errname));
        reply_accepted(fd, "BtForget", 0,
                       strcmp(reason, "not_found") == 0 ? "not_found"
                                                        : "forget_failed");
        return;
    }
    dbus_message_unref(reply);
    bt_log("INFO", "forget %s requested", addr);
    reply_accepted(fd, "BtForget", 1, NULL);
}

static void
handle_request(struct bt_state *st, int fd, const char *type, const char *json)
{
    if (!type) {
        send_fields(fd, "Error", "\"error\":\"unknown_type\"");
        return;
    }
    if (strcmp(type, "BtStatus") == 0) {
        handle_status(st, fd);
    } else if (strcmp(type, "BtSetPowered") == 0) {
        handle_set_powered(st, fd, json);
    } else if (strcmp(type, "BtStartDiscovery") == 0) {
        handle_start_discovery(st, fd, json);
    } else if (strcmp(type, "BtStopDiscovery") == 0) {
        handle_stop_discovery(st, fd);
    } else if (strcmp(type, "BtPair") == 0) {
        handle_pair(st, fd, json);
    } else if (strcmp(type, "BtConnect") == 0) {
        handle_connect(st, fd, json);
    } else if (strcmp(type, "BtDisconnect") == 0) {
        handle_disconnect(st, fd, json);
    } else if (strcmp(type, "BtForget") == 0) {
        handle_forget(st, fd, json);
    } else {
        bt_log("WARN", "unknown request type '%s'", type);
        send_fields(fd, "Error", "\"error\":\"unknown_type\"");
    }
}

/* ── Main loop ────────────────────────────────────────────────────────── */

static int
bus_connect(struct bt_state *st)
{
    DBusError err;
    DBusConnection *conn;

    if (!getenv("DBUS_SYSTEM_BUS_ADDRESS")) {
        char addr[128];

        snprintf(addr, sizeof(addr), "unix:path=%s", BUS_PATH);
        if (setenv("DBUS_SYSTEM_BUS_ADDRESS", addr, 0) != 0)
            bt_log("WARN", "setenv DBUS_SYSTEM_BUS_ADDRESS failed");
    }
    dbus_error_init(&err);
    conn = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err);
    if (!conn) {
        if (dbus_error_is_set(&err))
            dbus_error_free(&err);
        return -1;
    }
    dbus_connection_set_exit_on_disconnect(conn, FALSE);
    st->bus = conn;
    st->bus_ready = 1;
    st->agent_registered = 0;
    st->power_applied = 0;
    st->next_adapter_refresh = 0;
    st->next_power_try = 0;
    dbus_connection_register_object_path(conn, AGENT_PATH, &agent_vtable, st);
    bt_log("INFO", "connected to private D-Bus");
    return 0;
}

static void
bus_disconnect(struct bt_state *st)
{
    if (st->pair_call) {
        dbus_pending_call_cancel(st->pair_call);
        dbus_pending_call_unref(st->pair_call);
        st->pair_call = NULL;
    }
    if (st->connect_call) {
        dbus_pending_call_cancel(st->connect_call);
        dbus_pending_call_unref(st->connect_call);
        st->connect_call = NULL;
    }
    st->pairing = 0;
    st->discovering = 0;
    st->discovery_until = 0;
    if (st->bus) {
        dbus_connection_close(st->bus);
        dbus_connection_unref(st->bus);
        st->bus = NULL;
    }
    st->bus_ready = 0;
    st->agent_registered = 0;
    st->adapter_found = 0;
    st->powered = 0;
    st->power_applied = 0;
}

int
main(int argc, char **argv)
{
    const char *socket_path = PLAYOS_BT_SOCKET_DEFAULT;
    struct bt_state st;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc)
            socket_path = argv[++i];
        else if (strcmp(argv[i], "--help") == 0) {
            printf("usage: playos-bt [--socket PATH]\n");
            return 0;
        }
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    memset(&st, 0, sizeof(st));
    bt_log("INFO", "playos-bt starting (socket=%s)", socket_path);

    mkdir("/run", 0755);
    mkdir("/run/playos", 0755);
    mkdir("/run/playos/bt", 0770);
    chown("/run/playos/bt", 0, TRUSTED_GID);
    chmod("/run/playos/bt", 0770);

    int srv = playos_ipc_server_create(socket_path, PLAYOS_BT_TRUSTED_GROUP);
    if (srv < 0) {
        bt_log("ERROR", "cannot create %s: %s", socket_path, strerror(errno));
        return 1;
    }
    bt_log("INFO", "listening on %s", socket_path);

    int clients[MAX_CLIENTS];
    for (int i = 0; i < MAX_CLIENTS; i++)
        clients[i] = -1;

    while (!g_stop) {
        struct pollfd pfd[1 + MAX_CLIENTS];
        int slot[MAX_CLIENTS];
        int n = 0, ncli = 0;
        long long now;

        pfd[n].fd = srv;
        pfd[n].events = POLLIN;
        pfd[n].revents = 0;
        n++;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i] < 0)
                continue;
            slot[ncli] = i;
            pfd[n].fd = clients[i];
            pfd[n].events = POLLIN;
            pfd[n].revents = 0;
            n++;
            ncli++;
        }

        int r = poll(pfd, (nfds_t)n, 100);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            bt_log("ERROR", "poll: %s", strerror(errno));
            break;
        }

        now = now_ms();

        /* New client. */
        if (pfd[0].revents & POLLIN) {
            int cfd = playos_ipc_server_accept(srv);
            if (cfd >= 0) {
                if (playos_ipc_server_check_peer(cfd,
                                                 PLAYOS_BT_TRUSTED_GROUP) != 0) {
                    bt_log("WARN", "rejected peer (not root, not GID %d)",
                           TRUSTED_GID);
                    close(cfd);
                } else {
                    int placed = 0;

                    for (int i = 0; i < MAX_CLIENTS; i++) {
                        if (clients[i] < 0) {
                            clients[i] = cfd;
                            placed = 1;
                            break;
                        }
                    }
                    if (!placed) {
                        bt_log("WARN", "client table full — dropping peer");
                        close(cfd);
                    }
                }
            }
        }

        /* Client requests. */
        for (int k = 0; k < ncli; k++) {
            int cfd = clients[slot[k]];

            if (!(pfd[1 + k].revents & POLLIN))
                continue;
            {
                static char frame[FRAME_MAX];
                int got = playos_ipc_frame_read(cfd,
                                                (struct playos_ipc_frame *)frame,
                                                sizeof(frame));
                struct playos_ipc_frame *f =
                    (struct playos_ipc_frame *)frame;
                struct playos_ipc_message msg;

                if (got <= 0) {
                    close(cfd);
                    clients[slot[k]] = -1;
                    continue;
                }
                if (playos_ipc_frame_validate(f) != 0 ||
                    playos_ipc_message_parse(f->body, f->length, &msg) != 0) {
                    bt_log("WARN", "bad frame/JSON from client");
                    close(cfd);
                    clients[slot[k]] = -1;
                    continue;
                }
                handle_request(&st, cfd, msg.type, msg.json_raw);
                playos_ipc_message_free(&msg);
            }
        }

        /* Bus connection, pending calls, timers. */
        if (!st.bus_ready) {
            if (now >= st.next_bus_retry) {
                st.next_bus_retry = now + 1000;
                (void)bus_connect(&st);
            }
        } else {
            if (!st.bus ||
                !dbus_connection_get_is_connected(st.bus)) {
                bt_log("WARN", "private D-Bus connection lost — reconnecting");
                bus_disconnect(&st);
            } else {
                dbus_connection_read_write(st.bus, 0);
                dbus_connection_dispatch(st.bus);
                if (!st.agent_registered && now >= st.next_agent_retry) {
                    st.next_agent_retry = now + 2000;
                    (void)register_agent(&st);
                }
                pair_pending_complete(&st);
                connect_pending_complete(&st);
                if (now >= st.next_adapter_refresh) {
                    struct bt_objects obj;

                    st.next_adapter_refresh = now + 1000;
                    if (fetch_objects(&st, &obj) == 0 &&
                        !obj.adapter_found) {
                        /* bluetoothd may not have registered the adapter
                         * yet; keep the previous state for this tick. */
                    }
                }
                if (st.adapter_found && !st.power_applied &&
                    now >= st.next_power_try) {
                    st.next_power_try = now + 2000;
                    apply_saved_power(&st);
                }
                if (st.discovering && now >= st.discovery_until) {
                    bt_log("INFO", "discovery window ended");
                    stop_discovery_now(&st, 1);
                }
            }
        }
    }

    bt_log("INFO", "shutting down");
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i] >= 0)
            close(clients[i]);
    bus_disconnect(&st);
    playos_ipc_server_close(srv, socket_path);
    return 0;
}
