#!/bin/bash
# Two scripts in one worker. Each has its own key and TCP connection.
# Slot 0 is cleared and loaded again before either script is told to go.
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
pool 1
think-hz 10
worker worker1 slot0 caste_id 1 harvester-01 slot1 caste_id 2 harvester-02
limits worker1 threads 2 connections 2
EOF
cp lisp/scripts/harvest.lisp "$tmp/slice/agent/scripts/harvester-01.lisp"
cp lisp/scripts/harvest.lisp "$tmp/slice/agent/scripts/harvester-02.lisp"
: >/var/log/gamed/agent.slice-two.log || true

coproc FIX { ./build/view_fixture "$tmp/trace" --two; }
fix_pid=$FIX_PID
if ! read -r tag port <&"${FIX[0]}"; then
    echo "slice-two: fixture did not print a port" >&2
    exit 1
fi
if [[ "$tag" != "port" || -z "$port" ]]; then
    echo "slice-two: bad port line" >&2
    exit 1
fi
{
    printf 'key='
    for i in $(seq 1 32); do
        printf '%02x' "$i"
    done
    printf '\nhost=127.0.0.1\nport=%s\n' "$port"
} >"$tmp/slice/agent/harvester-01.key"
{
    printf 'key='
    for i in $(seq 33 64); do
        printf '%02x' "$i"
    done
    printf '\nhost=127.0.0.1\nport=%s\n' "$port"
} >"$tmp/slice/agent/harvester-02.key"

(
    cd "$tmp/slice/agent"
    exec "$root/build/agenthost" \
        --game slice \
        --cnf "$root/config/etc-gamed/agent.cnf" \
        --core "$root/build/agent.core" \
        --worker "$root/build/agentworker" \
        --game-root "$tmp" \
        --prove-clear 0
) >/var/log/gamed/agent.slice-two.log 2>&1 &
host_pid=$!

if ! read -r -t 45 hello_line <&"${FIX[0]}"; then
    echo "slice-two: no hello" >&2
    echo "--- agent log ---" >&2
    cat /var/log/gamed/agent.slice-two.log >&2 || true
    exit 1
fi
if [[ "$hello_line" != "hello" ]]; then
    echo "slice-two: expected hello, got $hello_line" >&2
    exit 1
fi

child_of() {
    awk '{print $1}' "/proc/$1/task/$1/children" 2>/dev/null || true
}
worker_pid=""
for _ in $(seq 1 50); do
    worker_pid=$(child_of "$host_pid")
    if [[ -n "$worker_pid" ]]; then
        break
    fi
    sleep 0.1
done
if [[ -z "$worker_pid" ]]; then
    echo "slice-two: process tree missing" >&2
    exit 1
fi
if [[ "$(cat /proc/"$host_pid"/comm)" != "agenthost" ]]; then
    echo "slice-two: host comm is $(cat /proc/"$host_pid"/comm)" >&2
    exit 1
fi
if [[ "$(cat /proc/"$worker_pid"/comm)" != "agentworker" ]]; then
    echo "slice-two: worker comm is $(cat /proc/"$worker_pid"/comm)" >&2
    exit 1
fi
host_ppid=$(awk '/^PPid:/ {print $2}' /proc/"$host_pid"/status)
worker_ppid=$(awk '/^PPid:/ {print $2}' /proc/"$worker_pid"/status)
if [[ "$host_ppid" != "$$" || "$worker_ppid" != "$host_pid" ]]; then
    echo "slice-two: parent chain is $worker_ppid -> $host_ppid -> $$" >&2
    exit 1
fi

printf 'go\n' >&"${FIX[1]}"
if ! read -r -t 60 done1 <&"${FIX[0]}"; then
    echo "slice-two: first harvest did not finish" >&2
    echo "--- agent log ---" >&2
    cat /var/log/gamed/agent.slice-two.log >&2 || true
    exit 1
fi
if [[ "$done1" != "done" ]]; then
    echo "slice-two: expected done, got $done1" >&2
    exit 1
fi
if ! read -r -t 60 done2 <&"${FIX[0]}"; then
    echo "slice-two: second harvest did not finish" >&2
    echo "--- agent log ---" >&2
    cat /var/log/gamed/agent.slice-two.log >&2 || true
    exit 1
fi
if [[ "$done2" != "done" ]]; then
    echo "slice-two: expected done, got $done2" >&2
    exit 1
fi

awk -v prefix="haul/gather-and-deliver:1:" '
    {
        if ($1 == "hello" || $1 == "login") { next }
        if ($1 != "capability" || NF != 4) { print "bad trace line " $0; exit 1 }
        afford = $2
        target = $3 + 0
        token = $4
        if (length(token) < 1 || length(token) > 64 ||
            substr(token, 1, length(prefix)) != prefix) {
            print "bad resume token " token
            exit 1
        }
        if (afford == "move-to" && target == 200) { deer_moves++ }
        else if (afford == "move-to" && target == 300) { hall_moves++ }
        else if (afford == "harvest" && target == 200) { harvests++ }
        else if (afford == "deposit" && target == 400) { deposits++ }
        else if (afford == "move-to" || afford == "harvest" || afford == "deposit") {
            print "unexpected capability " $0
            exit 1
        } else {
            print "unknown affordance " afford
            exit 1
        }
    }
    END {
        if (deer_moves < 2) { print "fewer than two deer moves"; exit 1 }
        if (hall_moves < 2) { print "fewer than two hall moves"; exit 1 }
        if (harvests != 2) { print "harvest count " harvests; exit 1 }
        if (deposits != 2) { print "deposit count " deposits; exit 1 }
    }
' "$tmp/trace"

log=/var/log/gamed/agent.slice-two.log
mismatch=$(grep -c "resume echo mismatch" "$log" || true)
if [[ "$mismatch" != 2 ]]; then
    echo "slice-two: resume echo mismatch count $mismatch" >&2
    exit 1
fi
grep -q "clear slot 0 harvester-01 ready" "$log"
grep -q "ruleset: ruleset5 abi 1" "$log"
grep -q "agent_log: no database, inserts skipped" "$log"
if grep -q "agent_log dropped" "$log"; then
    echo "slice-two: logger dropped a line" >&2
    exit 1
fi
if grep -q "THINK slot name is not empty" "$log"; then
    echo "slice-two: think slot carried a name" >&2
    exit 1
fi

kill -TERM "$host_pid"
for _ in $(seq 1 150); do
    if ! kill -0 "$host_pid" 2>/dev/null; then
        break
    fi
    sleep 0.1
done
if kill -0 "$host_pid" 2>/dev/null; then
    echo "slice-two: host did not exit" >&2
    exit 1
fi
if kill -0 "$worker_pid" 2>/dev/null; then
    echo "slice-two: a child is still alive" >&2
    exit 1
fi
host_pid=""
echo "slice-two ok"
