#!/bin/bash
# One full snapshot, one delta that matches it, and one delta that
# does not. The worker asks for a full snapshot exactly once.
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD

tmp=$(mktemp -d)
host_pid=""
fix_pid=""
cleanup() {
    if [[ -n "$host_pid" ]] && kill -0 "$host_pid" 2>/dev/null; then
        kill -TERM "$host_pid" 2>/dev/null || true
        sleep 0.2
        kill -KILL "$host_pid" 2>/dev/null || true
    fi
    if [[ -n "$fix_pid" ]]; then
        kill "$fix_pid" 2>/dev/null || true
    fi
    rm -rf "$tmp"
}
trap cleanup EXIT

mkdir -p "$tmp/slice/agent/scripts"
cat >"$tmp/slice/agent/agenthost.conf" <<'EOF'
pool 2
think-hz 10
workers 1
slots 1
control-port 41732
EOF
cp lisp/scripts/harvest.lisp "$tmp/slice/agent/scripts/deer-01.lisp"
cp lisp/scripts/harvest.fasl "$tmp/slice/agent/scripts/deer-01.fasl"
: >/var/log/gamed/agent.slice.log || true

coproc FIX { ./build/view_fixture "$tmp/trace" --delta; }
fix_pid=$FIX_PID
if ! read -r tag port <&"${FIX[0]}"; then
    echo "delta: fixture did not print a port" >&2
    exit 1
fi
if [[ "$tag" != "port" || -z "$port" ]]; then
    echo "delta: bad port line" >&2
    exit 1
fi
{
    printf 'key='
    for i in $(seq 1 32); do
        printf '%02x' "$i"
    done
    printf '\nhost=127.0.0.1\nport=%s\n' "$port"
} >"$tmp/slice/agent/deer-01.key"

(
    cd "$tmp/slice/agent"
    exec "$root/build/agenthost" \
        --game slice \
        --cnf "$root/config/etc-gamed/agent.cnf" \
        --core "$root/build/agent.core" \
        --worker "$root/build/agentworker" \
        --game-root "$tmp"
) >/var/log/gamed/agent.slice.log 2>&1 &
host_pid=$!

python3 - 127.0.0.1 41732 <<'PY'
import socket, struct, sys, time

host = sys.argv[1]
port = int(sys.argv[2])
deadline = time.time() + 60
magic = struct.unpack("<I", b"VEW1")[0]

def field(text):
    raw = text.encode("ascii")
    return len(raw), raw + b"\x00" * (32 - len(raw))

def gm(op, kind, mode, worker, key, script, ordinal, expect_status, expect_text):
    last = "no reply"
    wlen, worker_b = field(worker)
    klen, key_b = field(key)
    slen, script_b = field(script)
    frame = struct.pack("<IHHII", magic, 1, 13, 108, 0)
    body = struct.pack(
        "<HBBBBBBI32s32s32s",
        op, kind, mode, wlen, klen, slen, 0, ordinal,
        worker_b, key_b, script_b,
    )
    if len(body) != 108:
        sys.stderr.write("delta gm: body %d\n" % len(body))
        sys.exit(1)
    while time.time() < deadline:
        remaining = deadline - time.time()
        if remaining <= 0:
            break
        try:
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.settimeout(remaining)
            sock.connect((host, port))
            sock.sendall(frame + body)
            buf = b""
            while len(buf) < 536:
                chunk = sock.recv(536 - len(buf))
                if not chunk:
                    break
                buf += chunk
            sock.close()
        except (ConnectionRefusedError, socket.timeout, OSError) as exc:
            last = str(exc)
            time.sleep(0.2)
            continue
        if len(buf) < 24:
            last = "short reply"
            time.sleep(0.2)
            continue
        status = struct.unpack_from("<H", buf, 18)[0]
        text_len = struct.unpack_from("<H", buf, 20)[0]
        if text_len > 512:
            text_len = 512
        text = buf[24:24 + text_len].decode("utf-8", "replace")
        if status == 4 and "busy" in text:
            last = text
            time.sleep(0.2)
            continue
        if status != expect_status or (expect_text and expect_text not in text):
            sys.stderr.write("delta gm: status %s %s\n" % (status, text))
            sys.exit(1)
        return
    sys.stderr.write("delta gm: gave up (%s)\n" % last)
    sys.exit(1)

gm(3, 0, 0, "", "deer-01", "deer-01", 0, 0, None)
PY

if ! read -r -t 30 hello_line <&"${FIX[0]}"; then
    echo "delta: no hello" >&2
    exit 1
fi
if [[ "$hello_line" != "hello" ]]; then
    echo "delta: expected hello, got $hello_line" >&2
    exit 1
fi

printf 'go\n' >&"${FIX[1]}"
if ! read -r -t 30 done_line <&"${FIX[0]}"; then
    echo "delta: no result" >&2
    echo "--- agent log ---" >&2
    cat /var/log/gamed/agent.slice.log >&2 || true
    exit 1
fi
if [[ "$done_line" != "delta ok" ]]; then
    echo "delta: expected delta ok, got $done_line" >&2
    exit 1
fi

log=/var/log/gamed/agent.slice.log
if grep -q "agent_log dropped" "$log"; then
    echo "delta: logger dropped a line" >&2
    exit 1
fi
if ! grep -q "request-full" "$log"; then
    echo "delta: worker did not note request-full" >&2
    exit 1
fi

echo "delta ok"
