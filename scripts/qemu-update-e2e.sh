#!/usr/bin/env bash
# qemu-update-e2e.sh — internet-update policy end to end in a QEMU guest (S23.4)
#
# Boots the QEMU dev image with user networking and a prepared playos-data
# disk, then drives init through the trusted control socket:
#
#   CheckForUpdate (no URL) -> /data/config/update-url -> manifest -> download
#
# The probe registers as the shell listener and speaks the same IPC the shell
# will. `playos.noshell=1` keeps the real shell from taking the listener slot.
# A local HTTP server plays GitHub Releases; the bundle and manifest are built
# and signed with the dev keys exactly as the release workflow does.
#
# Usage:
#   bash scripts/qemu-update-e2e.sh [--keep] [--timeout SECONDS]
#
# Environment:
#   QEMU_OUTPUT  — Buildroot output (default: output/qemu)
#   OVMF_CODE / OVMF_VARS — firmware paths
#
# Requires: make qemu-build has produced output/qemu, plus python3,
# cryptography, mke2fs, ssh/scp and the Buildroot target toolchain.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
WORKSPACE="$(cd "$REPO_ROOT/.." && pwd)"
IPC_DIR="$WORKSPACE/playos-init/ipc"
QEMU_OUTPUT="${QEMU_OUTPUT:-$REPO_ROOT/output/qemu}"
OVMF_CODE="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
OVMF_VARS="${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"

KEEP=0
TIMEOUT=300
SSH_WAIT="${SSH_WAIT:-300}"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --keep) KEEP=1; shift ;;
        --timeout) TIMEOUT="${2:-300}"; shift 2 ;;
        --timeout=*) TIMEOUT="${1#*=}"; shift ;;
        -h|--help)
            echo "Usage: $0 [--keep] [--timeout SECONDS]"
            echo "Environment: SSH_WAIT=SECONDS (default 300), QEMU_OUTPUT"
            exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done

pass=0
fail=0
ok()   { printf 'ok   %s\n' "$*"; pass=$((pass + 1)); }
bad()  { printf 'FAIL %s\n' "$*"; fail=$((fail + 1)); }
step() { printf '\n== %s ==\n' "$*"; }

WORK="$(mktemp -d)"
QEMU_PID=""
HTTP_PID=""
SSH_PORT=""
cleanup() {
    [[ -n "$QEMU_PID" ]] && kill "$QEMU_PID" 2>/dev/null || true
    [[ -n "$HTTP_PID" ]] && kill "$HTTP_PID" 2>/dev/null || true
    if [[ "$KEEP" == "1" ]]; then
        echo "kept: $WORK"
    else
        rm -rf "$WORK"
    fi
}
trap cleanup EXIT

# ── Boot artifacts ─────────────────────────────────────────────────
step "boot artifacts"
BZIMAGE=""
INITRAMFS=""
for candidate in "$QEMU_OUTPUT/images/bzImage" "$QEMU_OUTPUT/build/linux-"*/arch/x86/boot/bzImage; do
    [[ -f "$candidate" ]] && { BZIMAGE="$candidate"; break; }
done
for candidate in "$QEMU_OUTPUT/images/rootfs.cpio" "$QEMU_OUTPUT/images/rootfs.initramfs"; do
    [[ -f "$candidate" ]] && { INITRAMFS="$candidate"; break; }
done
[[ -n "$BZIMAGE" ]] || { echo "kernel missing — run make qemu-build" >&2; exit 1; }
[[ -n "$INITRAMFS" ]] || { echo "initramfs missing — run make qemu-build" >&2; exit 1; }
ok "kernel: $BZIMAGE"
ok "initramfs: $INITRAMFS"

CC="$QEMU_OUTPUT/host/bin/x86_64-buildroot-linux-musl-gcc"
[[ -x "$CC" ]] || { echo "target toolchain missing: $CC" >&2; exit 1; }

if [[ ! -f "$OVMF_CODE" ]]; then
    for candidate in \
        /usr/share/OVMF/OVMF_CODE.fd \
        /usr/share/edk2-ovmf/OVMF_CODE.fd \
        /usr/share/qemu/OVMF.fd; do
        [[ -f "$candidate" ]] && { OVMF_CODE="$candidate"; break; }
    done
fi
[[ -f "$OVMF_CODE" ]] || { echo "OVMF_CODE not found" >&2; exit 1; }
ok "firmware: $OVMF_CODE"

# ── Fixtures: bundle, manifest, HTTP ───────────────────────────────
step "fixtures"
WWW="$WORK/www"
mkdir -p "$WWW/bad"
printf 'update-e2e-rootfs-%s' "$RANDOM" > "$WORK/rootfs.bin"
{ printf 'update-e2e-boot '; printf 'playos.installed=1 '; } > "$WORK/boot.bin"

bash "$REPO_ROOT/scripts/create-update-bundle.sh" \
    "$WORK/rootfs.bin" "9.9.9" "$WWW/playos-9.9.9.playosb" "$WORK/boot.bin" >/dev/null
grep -aq '"format":"playosb-3"' "$WWW/playos-9.9.9.playosb" \
    && ok "v3 bundle built" || bad "bundle is not playosb-3"

# The port is fixed into the manifests, so choose a free one first.
PORT="$(python3 - <<'PY'
import socket
s = socket.socket()
s.bind(('0.0.0.0', 0))
print(s.getsockname()[1])
s.close()
PY
)"
BASE="http://10.0.2.2:$PORT"   # QEMU user-net host address

bash "$REPO_ROOT/scripts/write-update-manifest.sh" \
    "$WWW/playos-9.9.9.playosb" "9.9.9" dev "$BASE/playos-9.9.9.playosb" \
    "$WWW/playos-update.json" >/dev/null
bash "$REPO_ROOT/scripts/sign-update-manifest.sh" "$WWW/playos-update.json" >/dev/null
ok "dev manifest signed"

# Same bundle, wrong channel: init must reject after the signature passes.
bash "$REPO_ROOT/scripts/write-update-manifest.sh" \
    "$WWW/playos-9.9.9.playosb" "9.9.9" prod "$BASE/playos-9.9.9.playosb" \
    "$WWW/bad/playos-update.json" >/dev/null
bash "$REPO_ROOT/scripts/sign-update-manifest.sh" "$WWW/bad/playos-update.json" >/dev/null
ok "prod-channel manifest signed (negative fixture)"

cat > "$WORK/serve_http.py" <<'PY'
import http.server, os, re, socketserver, sys
root, port, logfile = sys.argv[1], int(sys.argv[2]), sys.argv[3]

class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        rel = self.path.split('?', 1)[0].lstrip('/')
        with open(logfile, 'a') as f:
            f.write(rel + '\n')
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            self.send_error(404)
            return
        size = os.path.getsize(path)
        start = 0
        rng = self.headers.get('Range')
        if rng:
            m = re.match(r'bytes=(\d+)-', rng)
            if m:
                start = int(m.group(1))
            if start >= size:
                self.send_response(416)
                self.send_header('Content-Range', 'bytes */%d' % size)
                self.end_headers()
                return
            self.send_response(206)
            self.send_header('Content-Range',
                             'bytes %d-%d/%d' % (start, size - 1, size))
        else:
            self.send_response(200)
        self.send_header('Content-Length', str(size - start))
        self.send_header('Accept-Ranges', 'bytes')
        self.end_headers()
        with open(path, 'rb') as f:
            f.seek(start)
            self.wfile.write(f.read())

    def log_message(self, *args):
        pass

class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True

Server(('0.0.0.0', port), Handler).serve_forever()
PY

: > "$WORK/http.log"
python3 "$WORK/serve_http.py" "$WWW" "$PORT" "$WORK/http.log" &
HTTP_PID=$!
sleep 0.3
kill -0 "$HTTP_PID" 2>/dev/null || { echo "HTTP server failed to start" >&2; exit 1; }
ok "serving $BASE"

# ── Data disk: URL override, HTTP opt-in, SSH key ──────────────────
step "data disk"
DATA_ROOT="$WORK/data-root"
mkdir -p "$DATA_ROOT/config" "$DATA_ROOT/ssh" "$DATA_ROOT/log" "$DATA_ROOT/updates"
printf '%s\n' "$BASE/playos-update.json" > "$DATA_ROOT/config/update-url"
: > "$DATA_ROOT/config/allow-http-update"

ssh-keygen -q -t ed25519 -N '' -f "$WORK/id_ed25519"
cp "$WORK/id_ed25519.pub" "$DATA_ROOT/ssh/authorized_keys"
chmod 600 "$DATA_ROOT/ssh/authorized_keys"

DISK="$WORK/data.img"
mke2fs -q -F -t ext4 -L playos-data -d "$DATA_ROOT" "$DISK" 64M
# mke2fs -d preserves host ownership; dropbear refuses a ~/.ssh that root does
# not own. Rewrite the inode owner/mode without needing root on the host.
debugfs -w -R "sif /ssh uid 0" "$DISK" >/dev/null 2>&1
debugfs -w -R "sif /ssh gid 0" "$DISK" >/dev/null 2>&1
debugfs -w -R "sif /ssh mode 040700" "$DISK" >/dev/null 2>&1
debugfs -w -R "sif /ssh/authorized_keys uid 0" "$DISK" >/dev/null 2>&1
debugfs -w -R "sif /ssh/authorized_keys gid 0" "$DISK" >/dev/null 2>&1
debugfs -w -R "sif /ssh/authorized_keys mode 0100600" "$DISK" >/dev/null 2>&1
ok "data disk prepared (label playos-data)"

# ── Probe (cross-built for the guest) ──────────────────────────────
step "probe build"
cat > "$WORK/probe.c" <<'PROBE'
#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ipc.h"

#define SOCK "/run/playos/control.sock"

static int
json_str(const char *json, const char *key, char *out, size_t out_sz)
{
    char pat[64];
    const char *p;
    const char *end;
    size_t len;

    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    p = strstr(json, pat);
    if (p == NULL)
        return -1;
    p += strlen(pat);
    end = strchr(p, '"');
    if (end == NULL)
        return -1;
    len = (size_t)(end - p);
    if (len >= out_sz)
        return -1;
    memcpy(out, p, len);
    out[len] = '\0';
    return 0;
}

static long long
now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000L;
}

static int
send_msg(const char *type, const char *extra)
{
    struct playos_ipc_message msg;
    int fd = playos_ipc_client_connect(SOCK);
    int ret = 0;

    if (fd < 0) {
        perror("connect");
        return -1;
    }
    memset(&msg, 0, sizeof(msg));
    if (playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION, type, extra,
                                     &msg) != 0) {
        close(fd);
        return -1;
    }
    if (playos_ipc_client_send(fd, &msg) != 0) {
        perror("send");
        ret = -1;
    }
    playos_ipc_message_free(&msg);
    close(fd);
    return ret;
}

int
main(int argc, char **argv)
{
    int timeout = argc > 1 ? atoi(argv[1]) : 90;
    long long deadline;
    int lfd;
    struct playos_ipc_message msg;

    lfd = playos_ipc_client_connect(SOCK);
    if (lfd < 0) {
        perror("listener connect");
        return 2;
    }
    memset(&msg, 0, sizeof(msg));
    if (playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION,
                                     PLAYOS_IPC_TYPE_SHELL_READY, NULL,
                                     &msg) != 0)
        return 2;
    if (playos_ipc_client_send(lfd, &msg) != 0) {
        perror("ShellReady");
        return 2;
    }
    playos_ipc_message_free(&msg);

    /* Let the server promote us to shell listener before asking for events. */
    usleep(300000);

    /* No URL and no version: init must resolve the manifest itself. */
    if (send_msg(PLAYOS_IPC_TYPE_CHECK_FOR_UPDATE, NULL) != 0)
        return 2;

    deadline = now_ms() + (long long)timeout * 1000;
    for (;;) {
        struct pollfd pfd;
        struct playos_ipc_message ev;
        long long left = deadline - now_ms();
        char status[32] = {0};
        char version[64] = {0};
        char reason[64] = {0};
        int n;

        if (left <= 0) {
            fprintf(stderr, "probe timeout\n");
            return 3;
        }
        pfd.fd = lfd;
        pfd.events = POLLIN;
        n = poll(&pfd, 1, (int)left);
        if (n < 0) {
            perror("poll");
            return 2;
        }
        if (n == 0)
            continue;

        memset(&ev, 0, sizeof(ev));
        n = playos_ipc_client_recv(lfd, &ev, 65536);
        if (n <= 0) {
            fprintf(stderr, "listener closed (n=%d)\n", n);
            return 2;
        }
        printf("EVENT %s %s\n", ev.type ? ev.type : "",
               ev.json_raw ? ev.json_raw : "");
        fflush(stdout);

        if (ev.type != NULL &&
            strcmp(ev.type, PLAYOS_IPC_TYPE_UPDATE_CHECK_RESULT) == 0) {
            json_str(ev.json_raw ? ev.json_raw : "", "status", status,
                     sizeof(status));
            printf("CHECK status=%s\n", status);
            if (strcmp(status, "update_available") == 0) {
                char fields[128];

                json_str(ev.json_raw ? ev.json_raw : "", "version", version,
                         sizeof(version));
                snprintf(fields, sizeof(fields), "\"version\":\"%s\"",
                         version);
                if (send_msg(PLAYOS_IPC_TYPE_START_DOWNLOAD, fields) != 0)
                    return 2;
            } else if (strcmp(status, "staged") == 0) {
                printf("RESULT staged\n");
                return 0;
            } else {
                json_str(ev.json_raw ? ev.json_raw : "", "reason", reason,
                         sizeof(reason));
                printf("RESULT status=%s reason=%s\n", status, reason);
                return 1;
            }
        } else if (ev.type != NULL &&
                   strcmp(ev.type, PLAYOS_IPC_TYPE_DOWNLOAD_COMPLETE) == 0) {
            printf("RESULT downloaded\n");
            return 0;
        } else if (ev.type != NULL &&
                   strcmp(ev.type, PLAYOS_IPC_TYPE_UPDATE_ERROR) == 0) {
            json_str(ev.json_raw ? ev.json_raw : "", "reason", reason,
                     sizeof(reason));
            printf("RESULT error reason=%s\n", reason);
            return 1;
        }
        playos_ipc_message_free(&ev);
    }
}
PROBE

"$CC" -std=c99 -O2 -Wall -Wextra -I "$IPC_DIR" \
    "$WORK/probe.c" "$IPC_DIR/ipc_framing.c" "$IPC_DIR/ipc_client.c" \
    -o "$WORK/playos-update-probe"
ok "probe built with $CC"

# ── Boot the guest ─────────────────────────────────────────────────
step "boot"
SSH_PORT="$(python3 - <<'PY'
import socket
s = socket.socket()
s.bind(('127.0.0.1', 0))
print(s.getsockname()[1])
s.close()
PY
)"
cp "$OVMF_VARS" "$WORK/OVMF_VARS.fd" 2>/dev/null || \
    dd if=/dev/zero of="$WORK/OVMF_VARS.fd" bs=1M count=4 status=none

timeout "$TIMEOUT" qemu-system-x86_64 \
    -m 512M \
    -machine q35,accel=kvm:tcg \
    -cpu qemu64 \
    -smp 2 \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
    -drive if=pflash,format=raw,file="$WORK/OVMF_VARS.fd" \
    -kernel "$BZIMAGE" \
    -initrd "$INITRAMFS" \
    -drive if=none,id=data,format=raw,file="$DISK" \
    -device virtio-blk-pci,drive=data \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:"$SSH_PORT"-:22 \
    -device virtio-net-pci,netdev=n0 \
    -device virtio-rng-pci \
    -append "console=ttyS0,115200n8 earlyprintk=serial,ttyS0,115200n8 quiet playos.noshell=1" \
    -serial "file:$WORK/serial.log" \
    -display none \
    -no-reboot \
    >/dev/null 2>&1 &
QEMU_PID=$!
ok "QEMU pid $QEMU_PID, ssh on 127.0.0.1:$SSH_PORT"

SSH_OPTS=(-i "$WORK/id_ed25519" -p "$SSH_PORT" -o StrictHostKeyChecking=no
          -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR
          -o ConnectTimeout=5)
guest() { ssh "${SSH_OPTS[@]}" root@127.0.0.1 "$@"; }

step "wait for guest ssh"
ready=0
for _ in $(seq 1 "$SSH_WAIT"); do
    if guest true >/dev/null 2>&1; then
        ready=1
        break
    fi
    sleep 1
done
if [[ "$ready" != "1" ]]; then
    echo "--- serial (tail) ---" >&2
    tail -60 "$WORK/serial.log" >&2 || true
    echo "--- /data/log/ssh-bringup.log (data disk) ---" >&2
    debugfs -R "cat /log/ssh-bringup.log" "$DISK" 2>/dev/null | tail -40 >&2 || true
    echo "guest SSH never came up" >&2
    exit 1
fi
ok "ssh reachable"

# The route must exist before init will start a check.
for _ in $(seq 1 30); do
    guest "ip route | grep -q default" >/dev/null 2>&1 && break
    sleep 1
done
if guest "ip route | grep -q default"; then
    ok "guest has a default route"
else
    bad "guest has no default route (update preconditions would fail)"
fi

# ── Positive path ──────────────────────────────────────────────────
step "check + download"
# Busybox has no sftp-server, so stream the probe over ssh instead of scp.
guest "cat > /tmp/playos-update-probe && chmod 755 /tmp/playos-update-probe" \
    < "$WORK/playos-update-probe"
set +e
POS_OUT="$(guest "/tmp/playos-update-probe 120" 2>&1)"
POS_RC=$?
set -e
printf '%s\n' "$POS_OUT"

[[ "$POS_RC" -eq 0 ]] && ok "probe exited 0" || bad "probe exited $POS_RC"
grep -q 'CHECK status=update_available' <<<"$POS_OUT" \
    && ok "check -> update_available" || bad "check did not report update_available"
grep -q 'EVENT UpdateProgress' <<<"$POS_OUT" \
    && ok "download progress events" || bad "no UpdateProgress event"
grep -q 'EVENT DownloadComplete' <<<"$POS_OUT" \
    && ok "DownloadComplete event" || bad "no DownloadComplete event"
grep -q '^playos-update.json$' "$WORK/http.log" \
    && ok "manifest fetched from /data/config/update-url" \
    || bad "HTTP log does not show the manifest fetch"
grep -q '^playos-9.9.9.playosb$' "$WORK/http.log" \
    && ok "bundle fetched" || bad "bundle was not fetched"
guest "test -f /data/updates/9.9.9.playosb" \
    && ok "bundle staged under /data/updates" || bad "staged bundle missing"

# ── Negative path: valid signature, wrong channel ──────────────────
step "negative path"
guest "printf '%s\n' '$BASE/bad/playos-update.json' > /data/config/update-url"
set +e
NEG_OUT="$(guest "/tmp/playos-update-probe 60" 2>&1)"
set -e
printf '%s\n' "$NEG_OUT"
grep -q 'RESULT status=error reason=channel_mismatch' <<<"$NEG_OUT" \
    && ok "wrong-channel manifest -> channel_mismatch" \
    || bad "expected channel_mismatch"

# ── Guest log on failure ───────────────────────────────────────────
if [[ "$fail" -ne 0 ]]; then
    echo "--- /data/log/init.log (tail) ---"
    guest "tail -30 /data/log/init.log" 2>/dev/null || true
fi

printf '\n%d passed, %d failed\n' "$pass" "$fail"
[[ "$fail" -eq 0 ]]
