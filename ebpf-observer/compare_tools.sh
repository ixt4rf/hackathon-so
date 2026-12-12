#!/bin/bash
# Usage: ./compare_tools.sh [workload] [ipc] [role]     (default: io-intensive unix consumer)
# Runs one combination twice, each time with the observer and standard tools attached to the same process,
# and compares their totals:
#   pass 1: perf stat, plus runqlat, offcputime, biolatency where bcc works (little overhead: timing is comparable)
#   pass 2: strace -c (slows the process a lot, so only syscall counts are compared)
# Output: results/compare/<workload>-<ipc>-<role>/ (raw tool outputs and summary.txt)

set -euo pipefail
# Job control: background jobs must not ignore SIGINT, which makes the bcc tools print their results.
set -m

workload=${1:-io-intensive}
ipc=${2:-unix}
role=${3:-consumer}

case $workload in
market-data) prefix=md ;;
cpu-intensive) prefix=cpuint ;;
io-intensive) prefix=io ;;
*) echo "unknown workload: $workload" >&2; exit 1 ;;
esac
case $ipc in
shm) dir=shm ;;
unix) dir=unix-sock ;;
net) dir=net-sock ;;
*) echo "unknown ipc: $ipc" >&2; exit 1 ;;
esac
case $role in
consumer | producer) ;;
*) echo "unknown role: $role" >&2; exit 1 ;;
esac

for tool in perf strace; do
	command -v "$tool" >/dev/null || { echo "missing: $tool (apt install linux-tools-generic strace)" >&2; exit 1; }
done

sudo=sudo
[ "$(id -u)" -eq 0 ] && sudo=
[ -z "$sudo" ] || sudo -v

root=$(cd "$(dirname "$0")" && pwd)
cd "$root"
bazel build //... >/dev/null
bin=$root/bazel-bin
out=$root/results/compare/$workload-$ipc-$role
rm -rf "$out"
mkdir -p "$out"

pids=()  # workloads and observer
tools=() # tools stopped with SIGINT so they print their results
cleanup() {
	kill -INT "${tools[@]}" 2>/dev/null || true
	kill "${pids[@]}" 2>/dev/null || true
	kill -CONT "${pids[@]}" 2>/dev/null || true
	wait 2>/dev/null || true
}
trap cleanup EXIT

wait_for() { # file pattern
	for _ in $(seq 300); do
		grep -q "$2" "$1" 2>/dev/null && return
		sleep 0.1
	done
	cat "$1" >&2
	echo "timed out waiting for '$2' in $1" >&2
	exit 1
}

start() {
	if [ "$1" = "$role" ]; then
		bash -c 'kill -STOP $$; exec "$0"' "$bin/$workload/$prefix-$ipc-$1" >/dev/null &
	else
		"$bin/$workload/$prefix-$ipc-$1" >/dev/null &
	fi
	pids+=("$!")
}

# Attach the observer and the pass's tools to the paused process, then resume it.
attach() { # pass pid
	$sudo "$bin/observer/observer" "$2" >"$out/$1-observer.json" 2>"$out/$1-observer.log" &
	pids+=("$!")
	wait_for "$out/$1-observer.log" Watching
	if [ "$1" = pass1 ]; then
		$sudo perf stat -x, -e context-switches,cpu-migrations,page-faults,major-faults -p "$2" -o "$out/perf.txt" &
		tools+=("$!")
		# bcc tools compile against kernel headers when they start, which fails on some kernels: skip those.
		local t pid
		for t in runqlat offcputime biolatency; do
			command -v "$t-bpfcc" >/dev/null || continue
			if [ "$t" = biolatency ]; then
				$sudo env PYTHONUNBUFFERED=1 biolatency-bpfcc >"$out/$t.txt" 2>&1 &
			else
				$sudo env PYTHONUNBUFFERED=1 "$t-bpfcc" -p "$2" >"$out/$t.txt" 2>&1 &
			fi
			pid=$!
			# Unbuffered, or the ready line stays in Python's buffer; give up after 60 s.
			for _ in $(seq 600); do
				kill -0 "$pid" 2>/dev/null && ! grep -q Tracing "$out/$t.txt" || break
				sleep 0.1
			done
			if grep -q Tracing "$out/$t.txt"; then
				tools+=("$pid")
			else
				echo "skipped $t: it failed to start (see $out/$t.failed.txt)"
				kill -INT "$pid" 2>/dev/null || true
				mv "$out/$t.txt" "$out/$t.failed.txt"
			fi
		done
		sleep 1 # perf stat has no ready message
	else
		$sudo strace -c -f -o "$out/strace.txt" -p "$2" 2>"$out/strace.log" &
		tools+=("$!")
		wait_for "$out/strace.log" attached
	fi
	kill -CONT "$2"
}

run_pass() { # pass
	echo "$1: running $workload $ipc, observing the $role..."
	cd "$root/$workload/$dir"
	start producer
	local producer=$!
	[ "$role" = producer ] && attach "$1" "$producer"
	sleep 0.5
	start consumer
	local consumer=$!
	[ "$role" = consumer ] && attach "$1" "$consumer"
	wait "$consumer" "$producer" || true
	sleep 1.5 # let the observer emit its last interval
	kill -INT "${tools[@]}" 2>/dev/null || true
	wait "${tools[@]}" 2>/dev/null || true
	kill "${pids[@]}" 2>/dev/null || true
	wait 2>/dev/null || true
	tools=()
	pids=()
	cd "$root"
}

run_pass pass1
run_pass pass2

python3 - "$out" <<'EOF' | tee "$out/summary.txt"
import json, re, sys
from pathlib import Path

out = Path(sys.argv[1])
LIMITS_US = [10, 100, 1000, 10000]  # the observer's buckets: <10us, <100us, <1ms, <10ms, >=10ms


def observer(name):
    samples = [json.loads(l) for l in (out / f"{name}-observer.json").read_text().splitlines()
               if l.strip() and '"event"' not in l]
    total = lambda k: sum(s[k] for s in samples)
    hist = lambda k: [sum(s[k][b] for s in samples) for b in range(5)]
    calls = {}
    for s in samples:
        for c in s["syscalls"]:
            calls[c["name"]] = calls.get(c["name"], 0) + c["count"]
    return total, hist, calls


def log2_hist(path):
    """bcc histogram -> counts in the observer's buckets, by each bin's lower bound (approximate)."""
    buckets = [0] * 5
    for lo, _, count in re.findall(r"^\s*(\d+) -> (\d+)\s*: (\d+)", path.read_text(), re.M):
        buckets[sum(int(lo) >= lim for lim in LIMITS_US)] += int(count)
    return buckets


def perf_stat():
    values = {}
    for line in (out / "perf.txt").read_text().splitlines():
        f = line.split(",")
        if len(f) > 2 and f[0].isdigit():
            values[f[2]] = int(f[0])
    return values


def strace_calls():
    calls = {}
    for line in (out / "strace.txt").read_text().splitlines():
        t = line.split()
        if len(t) >= 5 and re.fullmatch(r"[\d.]+", t[0]) and t[-1] != "total":
            calls[t[-1]] = int(t[3])
    return calls


def row(what, ours, theirs, tool):
    diff = f"{(ours - theirs) / theirs * 100:+.1f}%" if theirs else "-"
    print(f"{what:34} {ours:>12,.0f} {theirs:>12,.0f} {diff:>8}  {tool}")


def hist_row(what, ours, theirs, tool):
    print(f"{what:34} {str(ours):>25} {str(theirs):>25}  {tool}")


total, hist, _ = observer("pass1")
perf = perf_stat()
print(f"Pass 1: timing next to perf and bcc tools\n{'':34} {'observer':>12} {'tool':>12} {'diff':>8}")
row("context switches", total("context_switches"), perf.get("context-switches", 0), "perf stat")
row("CPU migrations", total("cpu_migrations"), perf.get("cpu-migrations", 0), "perf stat")
row("page faults", total("page_faults"), perf.get("page-faults", 0), "perf stat (also counts retried faults)")
row("major page faults", total("major_page_faults"), perf.get("major-faults", 0), "perf stat")
# The bcc tools are optional: a tool that failed to start has no output file.
have = lambda t: (out / f"{t}.txt").exists()
if have("runqlat"):
    rq = log2_hist(out / "runqlat.txt")
    row("waits for a CPU", sum(hist("runnable_delay_histogram")), sum(rq), "runqlat")
if have("offcputime"):
    offcpu_us = sum(int(l) for l in (out / "offcputime.txt").read_text().split("\n") if l.strip().isdigit())
    row("off-CPU time (ms)", total("off_cpu_ms"), offcpu_us / 1000, "offcputime")
if have("biolatency"):
    bio = log2_hist(out / "biolatency.txt")
    row("block requests (whole disk)", total("block_io_requests"), sum(bio), "biolatency")
if have("runqlat") or have("biolatency"):
    print(f"\nHistograms, <10us <100us <1ms <10ms >=10ms (tool bins are powers of 2, split by lower bound: approximate)")
if have("runqlat"):
    hist_row("runnable delay", hist("runnable_delay_histogram"), rq, "runqlat")
if have("biolatency"):
    hist_row("block latency", hist("block_io_latency_histogram"), bio, "biolatency")

total, _, ours = observer("pass2")
theirs = strace_calls()
print(f"\nPass 2: syscall counts next to strace -c\n{'':34} {'observer':>12} {'tool':>12} {'diff':>8}")
row("all syscalls", total("syscall_count"), sum(theirs.values()), "strace -c")
for name in sorted(set(ours) | set(theirs), key=lambda n: -max(ours.get(n, 0), theirs.get(n, 0)))[:10]:
    row(f"  {name}", ours.get(name, 0), theirs.get(name, 0), "strace -c")
EOF
echo "Raw outputs: $out"
