#!/bin/bash
# Usage: ./run.sh <workload> <ipc> [role]
#   workload: market-data | cpu-intensive | io-intensive
#   ipc:      shm | unix | net
#   role:     consumer (default) | producer
# Output:     results/<workload>-<ipc>-<role>.json (one JSON object per line)

set -euo pipefail

usage() {
	echo "Usage: $0 <market-data|cpu-intensive|io-intensive> <shm|unix|net> [consumer|producer]" >&2
	exit 1
}

[ $# -ge 2 ] || usage
workload=$1
ipc=$2
role=${3:-consumer}

case $workload in
market-data) prefix=md ;;
cpu-intensive) prefix=cpuint ;;
io-intensive) prefix=io ;;
*) usage ;;
esac

case $ipc in
shm) dir=shm ;;
unix) dir=unix-sock ;;
net) dir=net-sock ;;
*) usage ;;
esac

case $role in
consumer | producer) ;;
*) usage ;;
esac

sudo=sudo
[ "$(id -u)" -eq 0 ] && sudo=
# Ask for the password now, not while the observer starts in the background.
[ -z "$sudo" ] || sudo -v

root=$(cd "$(dirname "$0")" && pwd)
cd "$root"
bazel build //... >/dev/null

bin=$root/bazel-bin
out=$root/results/$workload-$ipc-$role.json
mkdir -p "$root/results"

pids=()
log=$(mktemp)
cleanup() {
	kill "${pids[@]}" 2>/dev/null || true
	# A paused process only acts on the kill once resumed.
	kill -CONT "${pids[@]}" 2>/dev/null || true
	wait 2>/dev/null || true
	rm -f "$log"
}
trap cleanup EXIT

# Start a workload binary; the observed one pauses itself before exec (same PID).
start() {
	if [ "$1" = "$role" ]; then
		bash -c 'kill -STOP $$; exec "$0"' "$bin/$workload/$prefix-$ipc-$1" >/dev/null &
	else
		"$bin/$workload/$prefix-$ipc-$1" >/dev/null &
	fi
	pids+=("$!")
}

# Attach the observer to a paused process, then resume it.
observe() {
	$sudo "$bin/observer/observer" "$1" >"$out" 2>"$log" &
	pids+=("$!")
	for _ in $(seq 100); do
		if grep -q Watching "$log"; then
			kill -CONT "$1"
			return
		fi
		sleep 0.1
	done
	cat "$log" >&2
	echo "Observer did not attach" >&2
	exit 1
}

# Workloads open their input files relative to the variant directory.
cd "$root/$workload/$dir"

start producer
producer=$!
[ "$role" = producer ] && observe "$producer"
sleep 0.5

start consumer
consumer=$!
[ "$role" = consumer ] && observe "$consumer"

wait "$consumer" "$producer" || true
# Let the observer emit the last interval.
sleep 1.5

echo "Observer output: $out ($(wc -l <"$out") samples)"
