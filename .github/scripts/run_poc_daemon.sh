#!/usr/bin/env bash
# Runs one of example/iceoryx2_cache_poc's read-through daemons against its
# demo client: every reply must be the expected one, and the daemon must exit
# cleanly on SIGTERM. Needs a local nats-server with the KV buckets.
#
# Usage: run_poc_daemon.sh BUILD_DIR TRANSPORT   (iceoryx2, ecal or zenoh)
set -euo pipefail

suffix=
[ "$2" = iceoryx2 ] || suffix=_$2
server=$1/cache_poc_server_readthrough$suffix
client=$1/cache_poc_client_readthrough$suffix

logs=$(mktemp -d)
daemon=
finish() {
    local rc=$?
    if [ -n "$daemon" ]; then kill -KILL "$daemon" 2>/dev/null || true; fi
    if [ "$rc" -ne 0 ]; then
        echo "FAILED ($2)"
        tail -n 100 "$logs"/*.log
    fi
    rm -r "$logs"
    exit "$rc"
}
trap 'finish "$@"' EXIT

wait_until() {  # SECONDS WHAT COMMAND...
    local deadline=$((SECONDS + $1)) what=$2
    shift 2
    until "$@"; do
        if [ "$SECONDS" -ge "$deadline" ]; then
            echo "timed out: $what"
            return 1
        fi
        sleep 0.1
    done
}
daemon_exited() { ! kill -0 "$daemon" 2>/dev/null; }

"$server" --allow-writes > "$logs/daemon.log" 2>&1 &
daemon=$!
ready_or_exited() { grep -q "daemon ready" "$logs/daemon.log" || daemon_exited; }
wait_until 30 "daemon to become ready" ready_or_exited
if daemon_exited; then
    echo "daemon exited during startup"
    exit 1
fi

timeout 60 "$client" > "$logs/client.log" 2>&1

# The client reports failed operations in its output, not its exit status.
expect() {  # COUNT TEXT
    local count
    count=$(grep -cF -- "$2" "$logs/client.log" || true)
    if [ "$count" -ne "$1" ]; then
        echo "expected $1 x '$2' in the client's output, got $count"
        return 1
    fi
}
expect 4 '  -> {"note":"came from NATS, not a daemon PUT"}'
expect 2 '  -> put: ok'
expect 2 '(bypassing the daemon): {"note":"written through the daemon"}'
expect 1 '  -> erase: ok'
expect 1 'confirmed NATS was updated'
expect 2 '  -> {"name":"Apple Inc."}'
expect 1 '  -> 1 key(s):'

kill -TERM "$daemon"
wait_until 15 "daemon to shut down" daemon_exited
wait "$daemon"  # its exit status
daemon=
echo "$2: all replies as expected, clean shutdown"
