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
worker agent deer-01
control-port 41732
EOF
cp lisp/scripts/harvest.lisp "$tmp/slice/agent/scripts/deer-01.lisp"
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
