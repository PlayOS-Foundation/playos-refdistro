#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# qemu-update-check.sh — exercise the update fetch helper (Sprint 23.3, T8)
#
# The helper is the only HTTP client and reports over the trusted control
# socket. This harness runs the real helper on the host against a local
# Range-capable HTTP server and a stub control-socket server, then asserts the
# messages init would receive. A booted guest adds little here: the helper has
# no privileged dependency, and init's policy is covered by host tests. The
# optional --image check verifies the built rootfs actually contains the helper
# and the CA bundle.
#
# Usage:
#   bash scripts/qemu-update-check.sh [--image PATH]
#
# Environment:
#   UPDATE_FETCH_BIN  — prebuilt helper (skips the host build)
#   IMAGE             — rootfs.squashfs to assert (default: output/ally/images)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
WORKSPACE="$(cd "$REPO_ROOT/.." && pwd)"
IPC_DIR="$WORKSPACE/playos-init/ipc"

IMAGE=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --image) IMAGE="${2:-}"; shift 2 ;;
        --image=*) IMAGE="${1#*=}"; shift ;;
        -h|--help)
            echo "Usage: $0 [--image rootfs.squashfs]"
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
HTTP_PID=""
STUB_PID=""
cleanup() {
    [[ -n "$HTTP_PID" ]] && kill "$HTTP_PID" 2>/dev/null || true
    [[ -n "$STUB_PID" ]] && kill "$STUB_PID" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

WWW="$WORK/www"
REC="$WORK/messages.jsonl"
SOCK="$WORK/control.sock"
mkdir -p "$WWW"
: > "$REC"

# ── Helper binary ──────────────────────────────────────────────────
step "build helper"
if [[ -n "${UPDATE_FETCH_BIN:-}" ]]; then
    HELPER="$UPDATE_FETCH_BIN"
else
    cmake -S "$REPO_ROOT/src/playos-update-fetch" -B "$WORK/build" \
        -DPLAYOS_IPC_DIR="$IPC_DIR" >/dev/null
    cmake --build "$WORK/build" -j"$(nproc)" >/dev/null
    HELPER="$WORK/build/playos-update-fetch"
fi
[[ -x "$HELPER" ]] || { echo "helper not found: $HELPER" >&2; exit 1; }
ok "helper: $HELPER"

# ── Local servers ──────────────────────────────────────────────────
step "start local servers"
cat > "$WORK/serve_http.py" <<'PY'
import http.server, os, re, socketserver, sys
root, portfile = sys.argv[1], sys.argv[2]

class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        rel = self.path.split('?', 1)[0].lstrip('/')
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

httpd = Server(('127.0.0.1', 0), Handler)
open(portfile, 'w').write(str(httpd.server_address[1]))
httpd.serve_forever()
PY

cat > "$WORK/stub_control.py" <<'PY'
import os, socket, struct, sys
path, rec = sys.argv[1], sys.argv[2]
srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
try:
    os.unlink(path)
except FileNotFoundError:
    pass
srv.bind(path)
srv.listen(8)
with open(rec, 'a', buffering=1) as out:
    while True:
        conn, _ = srv.accept()
        data = b''
        while True:
            chunk = conn.recv(65536)
            if not chunk:
                break
            data += chunk
            while len(data) >= 8:
                magic, ln = data[:4], struct.unpack('<I', data[4:8])[0]
                if magic != b'SOLP':  # PLAYOS_IPC_MAGIC 0x504C4F53, little-endian
                    data = b''
                    break
                if len(data) < 8 + ln:
                    break
                out.write(data[8:8 + ln].decode('utf-8', 'replace') + '\n')
                data = data[8 + ln:]
        conn.close()
PY

PORTFILE="$WORK/port"
python3 "$WORK/serve_http.py" "$WWW" "$PORTFILE" &
HTTP_PID=$!
python3 "$WORK/stub_control.py" "$SOCK" "$REC" &
STUB_PID=$!

for _ in $(seq 1 50); do
    [[ -s "$PORTFILE" && -S "$SOCK" ]] && break
    sleep 0.1
done
[[ -s "$PORTFILE" ]] || { echo "HTTP server did not start" >&2; exit 1; }
[[ -S "$SOCK" ]] || { echo "control stub did not start" >&2; exit 1; }
BASE="http://127.0.0.1:$(cat "$PORTFILE")"
ok "serving $BASE over $(basename "$SOCK")"

wait_for() { # wait_for <type> [seconds]
    local type="$1" secs="${2:-8}" i
    for ((i = 0; i < secs * 10; i++)); do
        grep -q "\"type\":\"$type\"" "$REC" 2>/dev/null && return 0
        sleep 0.1
    done
    return 1
}

# ── Fixtures ───────────────────────────────────────────────────────
head -c 4096 /dev/urandom > "$WWW/bundle.playosb"
BUNDLE_SHA="$(sha256sum "$WWW/bundle.playosb" | awk '{print $1}')"
cat > "$WWW/update.json" <<EOF
{"manifest_version":1,"channel":"dev","version":"0.4.0","bundle_url":"$BASE/bundle.playosb","bundle_size":4096,"bundle_sha256":"$BUNDLE_SHA"}
EOF
: > "$WWW/update.json.sig"
head -c 300000 /dev/zero > "$WWW/huge.json"

# ── check ──────────────────────────────────────────────────────────
step "check"
: > "$REC"
"$HELPER" check --url "$BASE/update.json" \
    --manifest-out "$WORK/m.json" --sig-out "$WORK/m.sig" \
    --request-id 7 --socket "$SOCK" --allow-http >/dev/null 2>&1 || true
if wait_for UpdateFetchFetched; then
    ok "check reported UpdateFetchFetched"
else
    bad "check did not report UpdateFetchFetched"
fi
[[ -s "$WORK/m.json" ]] && ok "manifest written" || bad "manifest missing"
[[ -f "$WORK/m.sig" ]] && ok "signature written" || bad "signature missing"
grep -q '"request_id":7' "$REC" && ok "request id preserved" \
    || bad "request id missing"

# ── download ───────────────────────────────────────────────────────
step "download"
: > "$REC"
"$HELPER" download --url "$BASE/bundle.playosb" --part "$WORK/b.part" \
    --size 4096 --request-id 8 --socket "$SOCK" --allow-http >/dev/null 2>&1 || true
if wait_for UpdateFetchComplete; then
    ok "download reported UpdateFetchComplete"
else
    bad "download did not report UpdateFetchComplete"
fi
if grep -q '"step":"download"' "$REC"; then
    ok "progress carried step=download"
else
    bad "no download progress message"
fi
[[ "$(sha256sum "$WORK/b.part" 2>/dev/null | awk '{print $1}')" == "$BUNDLE_SHA" ]] \
    && ok "downloaded bytes match" || bad "downloaded bytes differ"

# ── resume ─────────────────────────────────────────────────────────
step "resume"
: > "$REC"
head -c 1000 "$WWW/bundle.playosb" > "$WORK/r.part"
"$HELPER" download --url "$BASE/bundle.playosb" --part "$WORK/r.part" \
    --size 4096 --request-id 9 --socket "$SOCK" --allow-http >/dev/null 2>&1 || true
if wait_for UpdateFetchComplete; then
    ok "resumed download completed"
else
    bad "resumed download did not complete"
fi
[[ "$(sha256sum "$WORK/r.part" 2>/dev/null | awk '{print $1}')" == "$BUNDLE_SHA" ]] \
    && ok "resumed bytes match" || bad "resumed bytes differ"

# ── error paths ────────────────────────────────────────────────────
expect_error() { # expect_error <label> <reason> <helper args...>
    local label="$1" reason="$2"; shift 2
    : > "$REC"
    "$HELPER" "$@" >/dev/null 2>&1 || true
    if ! wait_for UpdateFetchError 5; then
        bad "$label: no UpdateFetchError"
        return
    fi
    if grep -q "\"reason\":\"$reason\"" "$REC"; then
        ok "$label -> $reason"
    else
        bad "$label: expected $reason, got $(grep -o '"reason":"[^"]*"' "$REC" | head -1)"
    fi
}

step "error paths"
expect_error "http 404" http_error download \
    --url "$BASE/missing.playosb" --part "$WORK/e.part" --size 4096 \
    --socket "$SOCK" --allow-http
expect_error "plain http refused" insecure_url download \
    --url "http://127.0.0.1:1/x" --part "$WORK/e.part" --size 4096 \
    --socket "$SOCK"
expect_error "size mismatch" size_mismatch download \
    --url "$BASE/bundle.playosb" --part "$WORK/e.part" --size 8192 \
    --socket "$SOCK" --allow-http
expect_error "oversized manifest" too_large check \
    --url "$BASE/huge.json" --manifest-out "$WORK/h.json" --sig-out "$WORK/h.sig" \
    --socket "$SOCK" --allow-http

# Malformed invocations are rejected before any socket message is sent; init
# validates its inputs, so this only guards the helper's own contract.
step "argument validation"
rc=0
"$HELPER" download --url "$BASE/bundle.playosb" --part "$WORK/e.part" \
    --size 0 --socket "$SOCK" --allow-http >/dev/null 2>&1 || rc=$?
[[ "$rc" -eq 2 ]] && ok "zero size rejected locally (exit 2)" \
    || bad "zero size: exit $rc, expected 2"

# ── rootfs assertion (optional) ────────────────────────────────────
step "rootfs contents"
ROOTFS="${IMAGE:-$REPO_ROOT/output/ally/images/rootfs.squashfs}"
if [[ -n "$IMAGE" || -f "$ROOTFS" ]]; then
    if ! command -v unsquashfs >/dev/null 2>&1; then
        echo "skip unsquashfs not installed" >&2
    else
        listing="$(unsquashfs -l "$ROOTFS" 2>/dev/null || true)"
        grep -q 'squashfs-root/usr/bin/playos-update-fetch' <<<"$listing" \
            && ok "helper present in rootfs" || bad "helper missing from rootfs"
        grep -q 'squashfs-root/etc/ssl/certs/ca-certificates.crt' <<<"$listing" \
            && ok "CA bundle present in rootfs" || bad "CA bundle missing from rootfs"
        grep -qE 'squashfs-root/usr/lib/libcurl\.so' <<<"$listing" \
            && ok "libcurl present in rootfs" || bad "libcurl missing from rootfs"
    fi
else
    echo "skip $ROOTFS not built (pass --image PATH to assert)"
fi

# ── Result ─────────────────────────────────────────────────────────
printf '\n%d passed, %d failed\n' "$pass" "$fail"
[[ "$fail" -eq 0 ]]
