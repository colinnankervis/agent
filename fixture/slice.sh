#!/bin/bash
# Proves agenthost -> agentworker -> login -> view -> move.
# The master is the parent in production. This fixture starts the host
# itself, in the agent directory, the way that spawn sets the cwd.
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
cat >"$tmp/slice/agent/host.conf" <<'EOF'
pool 2
think-hz 10
worker agent deer-01
EOF
cp lisp/scripts/harvest.lisp "$tmp/slice/agent/scripts/deer-01.lisp"
: >/var/log/gamed/agent.slice.log || true

coproc FIX { ./build/view_fixture "$tmp/trace"; }
fix_pid=$FIX_PID
if ! read -r tag port <&"${FIX[0]}"; then
    echo "slice: fixture did not print a port" >&2
    exit 1
fi
if [[ "$tag" != "port" || -z "$port" ]]; then
    echo "slice: bad port line" >&2
    exit 1
fi
{
    printf 'key='
    for i in $(seq 1 32); do
        printf '%02x' "$i"
    done
    printf '\nhost=127.0.0.1\nport=%s\n' "$port"
} >"$tmp/slice/agent/deer-01.key"

# cwd must end in /slice/agent. stderr is the host log the master opens
# when its own stderr is not a terminal.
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
    echo "slice: no hello" >&2
    exit 1
fi
if [[ "$hello_line" != "hello" ]]; then
    echo "slice: expected hello, got $hello_line" >&2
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
    echo "slice: process tree missing" >&2
    exit 1
fi
if [[ "$(cat /proc/"$host_pid"/comm)" != "agenthost" ]]; then
    echo "slice: host comm is $(cat /proc/"$host_pid"/comm)" >&2
    exit 1
fi
if [[ "$(cat /proc/"$worker_pid"/comm)" != "agentworker" ]]; then
    echo "slice: worker comm is $(cat /proc/"$worker_pid"/comm)" >&2
    exit 1
fi
host_ppid=$(awk '/^PPid:/ {print $2}' /proc/"$host_pid"/status)
worker_ppid=$(awk '/^PPid:/ {print $2}' /proc/"$worker_pid"/status)
if [[ "$host_ppid" != "$$" || "$worker_ppid" != "$host_pid" ]]; then
    echo "slice: parent chain is $worker_ppid -> $host_ppid -> $$" >&2
    exit 1
fi

printf 'go\n' >&"${FIX[1]}"
if ! read -r -t 60 done_line <&"${FIX[0]}"; then
    echo "slice: harvest did not finish" >&2
    echo "--- agent log ---" >&2
    cat /var/log/gamed/agent.slice.log >&2 || true
    exit 1
fi
if [[ "$done_line" != "done" ]]; then
    echo "slice: expected done, got $done_line" >&2
    exit 1
fi

account=$((1 << 31))
account=$((account + 1))
awk -v account="$account" -v prefix="haul/gather-and-deliver:1:" '
    NR == 1 { if ($0 != "hello") { print "trace does not start with hello"; exit 1 } next }
    NR == 2 { if ($0 != "login 2") { print "login line missing"; exit 1 } next }
    {
        if ($1 != "command" || NF != 7) { print "bad trace line " $0; exit 1 }
        action = $2 + 0; x = $3 + 0; y = $4 + 0; target = $5 + 0; actor = $6 + 0
        token = $7
        if (x != 0 || y != 0 || actor != account) {
            print "bad command fields " $0
            exit 1
        }
        if (length(token) < 1 || length(token) > 64 ||
            substr(token, 1, length(prefix)) != prefix) {
            print "bad resume token " token
            exit 1
        }
        lines[++n] = action " " target
    }
    END {
        if (n < 2) { print "too few commands"; exit 1 }
        split(lines[n], last, " ")
        if (last[1] != 9 || last[2] != 200) { print "last command is not harvest"; exit 1 }
        for (i = 1; i < n; i++) {
            split(lines[i], f, " ")
            if ((f[1] != 5 && f[1] != 6 && f[1] != 7 && f[1] != 8) || f[2] != 1) {
                print "move is not a cardinal step " lines[i]
                exit 1
            }
        }
    }
' "$tmp/trace"

log=/var/log/gamed/agent.slice.log
grep -q "ruleset: ruleset5 abi 1" "$log"
grep -q "agent_log: no database, inserts skipped" "$log"
if grep -q "agent_log dropped" "$log"; then
    echo "slice: logger dropped a line" >&2
    exit 1
fi
if grep -q "THINK slot name is not empty" "$log"; then
    echo "slice: think slot carried a name" >&2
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
    echo "slice: host did not exit" >&2
    exit 1
fi
if kill -0 "$worker_pid" 2>/dev/null; then
    echo "slice: a child is still alive" >&2
    exit 1
fi
host_pid=""
echo "slice ok"
