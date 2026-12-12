# eBPF Observer Report

## How to build and run

In the course VM, from `ebpf-observer/` (toolchain setup: see `README.md` here):

```console
./run_all.sh                                    # compile, run all 18 combinations, draw the charts
./run.sh <market-data|cpu-intensive|io-intensive> <shm|unix|net> [consumer|producer]   # or one combination
```

Both compile everything with Bazel first. Each run observes one process and writes `results/<workload>-<ipc>-<role>.json`;
`run_all.sh` then draws `results/plots/` (needs `python3-matplotlib`). The full set takes about 10 minutes and asks for
the `sudo` password at the start.

The data and charts this report is based on are kept in `report-artefacts/`, which neither script writes to.
To replace them with a new run:

```console
cp results/*.json report-artefacts/results/
./plot_results.py report-artefacts/results report-artefacts/plots
```

## Approach

1. **Required core first:** the six TODOs, one at a time, building after each.
2. **Known behaviour before real workloads:** each metric is checked against a small script whose behaviour we know,
   for example 100 sleeps and 100 failing `stat` calls per second. A successful build is not a test.
3. **Then collect data** and explain it from the measurements and the workload sources.
4. **One question per extra metric:** which calls are slow (`fsync`), is the process computing or waiting (CPU time),
   how much memory does it hold (RSS), how often does it lose the CPU (context switches), how long does it wait for a
   CPU (runnable delay), which calls exactly (per-syscall breakdown), and who wakes it up (`woken_by`).

The kernel programs and `main.c` never call each other; they only share BPF maps. The kernel side only timestamps and
counts, and `main.c` does the arithmetic.

Problems met on the way:

- `market-data` recorded nothing, because it ended before the observer attached. `run.sh` now starts the observed
  process paused, attaches, then resumes it.
- A thread alone on a CPU is rarely switched out, so CPU time lagged; `main.c` adds the time of threads still running.
- `since = 0` instead of `*since = 0` compiled but would have inflated CPU time.

## Progress

| TODO | File | Task | Status |
| ---- | ---- | ---- | ------ |
| 1 | `observer/observer.bpf.c` | duration to histogram bucket | done, tested |
| 2 | `observer/observer.bpf.c` | save timestamp on syscall entry | done, tested |
| 3 | `observer/observer.bpf.c` | duration, histogram, errors on exit | done, tested |
| 4 | `observer/observer.bpf.c` | clean up on thread exit | done, loads |
| 5 | `observer/main.c` | difference between two samples | done, tested |
| 6 | `observer/main.c` | read and sum the per-CPU map | done, tested |

## Implementation

- **TODO 1:** `duration_bucket()` returns 0-4 for `<10us`, `<100us`, `<1ms`, `<10ms`, `>=10ms`.
  A value exactly on a limit goes into the next bucket.
- **TODO 2:** `on_sys_enter` stores the entry time in `syscall_start`, keyed by `pid_tgid`, for the target process only.
  A failed map update increments `start_failures`.
- **TODO 3:** `on_sys_exit` computes the duration from the saved entry time, increments the histogram bucket and, for a negative return value, `errors`,
  then deletes the entry. An exit with no saved entry counts as `unmatched_exits`.
- **TODO 4:** `on_thread_exit` deletes the exiting thread's `syscall_start` entry, since `exit` never reaches `sys_exit`.
- **TODO 5:** `stats_sub()` subtracts the previous reading field by field, so each line covers one interval.
- **TODO 6:** `read_totals()` reads key 0 of the per-CPU map and sums all CPUs.
- Brief comments are added only to code written for this solution, not to the provided support code.

## Beyond the TODOs — Counting `fsync()` calls

We added `fsync_count` to each JSON sample. It tells us how many `fsync()` calls finished during that interval. For example, if a sample shows `"syscall_count": 600` and `"fsync_count": 250`, then 250 of those 600 calls were file syncs.

This helps explain where the syscall activity comes from in the `io-intensive` workload. The shared-memory consumer syncs its log after each update, so we can see how much of its syscall activity comes from syncing the file. The duration histogram groups all syscall types together.

### How long did those file syncs take?

We added `fsync_duration_histogram` to show how long the `fsync()` calls took in each sample. For example, `[0, 0, 2, 6, 2]` means we saw 10 file syncs, and two took at least 10 ms. That helps us see whether file syncs are behind some of the slower calls in the I/O workload.

In the `io-intensive` runs below, each consumer made 10001 `fsync` calls, and 9997-10000 of them took 1-10 ms: they
account for the whole 1-10 ms bucket. The syscall number used (74) is for x86-64 only, and `fdatasync` is not counted.

## Bonus metrics: CPU time and RSS

Tested with a process holding 200 MB, busy 0.5 s and asleep 0.5 s in a loop:
`cpu_percent` stayed around 50, `cpu_time_ms` grew by about 500 per sample, and `rss_bytes` (220,049,408) was within 112 KiB of `ps` (215,000 KiB).

```json
{"timestamp":1797074717,"pid":14352,"cpu_time_ms":861,"cpu_percent":50.2,"rss_bytes":220049408,"syscall_count":1,"syscall_errors":0,"fsync_count":0,"unmatched_exits":0,"start_failures":0,"syscall_duration_histogram":[0,0,0,0,1],"fsync_duration_histogram":[0,0,0,0,0]}
```

- `cpu_time_ms` (since attach) and `cpu_percent` (per interval, `CLOCK_MONOTONIC`): the `sched_switch` program adds each target slice when it ends.
  At each sample, `main.c` also adds the time of target threads still on a CPU.
- `rss_bytes`: file, anonymous and shared memory pages from `task->mm->rss_stat`, saved when a target thread is switched out.
- Limits: a thread already running at attach counts from its next switch-in; RSS is 0 until the first switch-out and ignores per-CPU remainders.

## Bonus metric: context switches

`context_switches` counts, per interval, how often a target thread is switched off a CPU (in the `sched_switch` program).
Tested with a process calling `sleep(0.01)` in a loop: about 90 switches per sample, matching `syscall_count`
(one switch per sleep), with `cpu_percent` at 0.1-0.2. Not yet compared with `/proc/<pid>/status`.

Retest of the 200 MB busy/sleep process: `cpu_percent` 45-50, `cpu_time_ms` +500 per sample, `rss_bytes` 220,123,136,
1-3 switches per sample. CPU time and RSS still work with the context switch change.

## Extra: who is the process waiting for?

`woken_by` lists, per interval, who woke the target's threads (`sched_waking`). The program runs in the waker's context, so
`current` is the waker. `via` is `task` (a process), `softirq` (on top of a process that may be unrelated) or `interrupt`
(timer, disk, ...: no process named). `wakeups_lost` counts wake-ups that did not fit in the map (256 wakers).
The interrupt check reads `__preempt_count` and works on x86 only; elsewhere interrupts would be blamed on the running process.
Tested with a parent writing to a pipe every 10 ms and its child reading: the reader was woken by the writer's PID
(`via: task`, 89-99 per sample, matching its context switches), and the writer by `interrupt` (87-94, its `sleep` timer).
`wakeups_lost` was 0. Not yet tested on the workloads; `softirq` entries have not been observed.

## Bonus metric: runnable delay

`runnable_delay_ms` and `runnable_delay_histogram` (same five buckets as syscalls): the wait starts on `sched_wakeup`,
`sched_wakeup_new` or when a running thread is preempted, and ends when the thread is switched in. Loads and reports on a
real run (2 waits, 9 us in total, `market-data unix consumer`); not yet checked against a case with a known delay.
Entries of a thread that exits while waiting are removed in `on_thread_exit`.

## Per-syscall breakdown

`syscalls` lists number, name, count and total time per syscall in the interval (512 numbers; `syscalls_lost` counts
overflow). Names are generated from the system headers at build time.

Run of `market-data unix consumer`: the per-syscall counts add up to `syscall_count` (142), with `syscalls_lost` 0.
101 of them are `recvfrom`: one per update (100) plus one more, presumably the end of the stream. The rest are `execve`,
library loading and setup. This measures what was inferred from the source before.

## Observer overhead

`sudo ./measure_overhead.py` times a syscall-heavy and a context-switch-heavy program, 5 runs each, with and without the
observer, and prints the median slowdown.

| Workload | Alone (s) | Observed (s) | Slowdown |
| --- | --- | --- | --- |
| syscall-heavy (dd, 4 million calls) | 0.595 | 1.424 | +139.2% |
| switch-heavy (pipe ping-pong, 100000 round trips) | 4.240 | 12.673 | +198.9% |

- These are stress tests that do little besides entering the kernel, so they are close to the worst case.
- `dd`: the extra 0.83 s over 4 million calls is about 0.2 us per syscall.
- Ping-pong across CPUs: the extra 8.4 s is about 84 us per round trip, far more than 0.2 us per syscall explains.
- Pinned to one CPU (`sudo taskset -c 0 ./measure_overhead.py`):

  | Workload | Alone (s) | Observed (s) | Slowdown |
  | --- | --- | --- | --- |
  | syscall-heavy (dd) | 0.601 | 1.432 | +138.3% |
  | switch-heavy (ping-pong) | 0.296 | 0.389 | +31.4% |

  The extra cost of ping-pong drops to about 0.9 us per round trip, while `dd` is unchanged. So the large figure above comes
  with waking another CPU in this VM. The exact mechanism was not established.
- Overhead on the course workloads was not measured.

## Plots

`./plot_results.py [RESULTS_DIR [OUT_DIR]]` (needs `python3-matplotlib`) draws total syscalls per run, the share of
syscalls by duration, metrics over time per workload (syscalls, `fsync`, CPU, RSS, context switches, runnable delay), and
`summary.csv` with the top 5 syscalls per run. Metrics missing from the data are left out.

## Runs

- `run.sh` now starts the observed process paused, attaches the observer, then resumes it, so short runs are not missed.
  Counts include process startup (`exec`, dynamic loading). All the runs below use it.
- Test process (Python loop: one failing `stat`, then `sleep(0.01)`), observer attached by PID:
  - The programs loaded and attached, and `start_failures` stayed 0.
  - 150-226 syscalls per line, half of them errors: one `stat` and one sleep per loop iteration.
  - The sleeps land in the `>=10ms` bucket, the `stat` calls almost all below 100 us.
  - `unmatched_exits` was 1 in the first line only: the syscall already in progress at attach.
  - Thread exit cleanup (TODO 4) is not exercised by this single-threaded test.

  ```json
  {"timestamp":1797065095,"pid":17728,"syscall_count":174,"syscall_errors":87,"unmatched_exits":0,"start_failures":0,"syscall_duration_histogram":[75,11,1,0,87]}
  ```
- All 18 `run.sh` combinations (2026-12-12, 4 CPUs), one run each, all with the paused start, so counts include process
  startup (`exec`, dynamic loading), which dominates the short `market-data` runs. Totals over all samples of a run;
  columns after `errors` are the histogram buckets; `CPU s` is the last `cpu_time_ms`. `start_failures` was 0 everywhere,
  and `rss_bytes` stayed under 2 MiB. These runs were recorded before runnable delay, the per-syscall breakdown and
  `woken_by` existed.

| Workload, IPC, role | Samples | Syscalls | Errors | <10us | <100us | <1ms | <10ms | >=10ms | fsync | Ctx switches | CPU s |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| io-intensive shm consumer | 28 | 32072 | 2 | 4323 | 16592 | 1155 | 10000 | 2 | 10001 | 23927 | 2.57 |
| io-intensive shm producer | 28 | 22023 | 4 | 11862 | 76 | 205 | 9857 | 23 | 0 | 12056 | 0.15 |
| io-intensive unix consumer | 26 | 30110 | 2 | 10576 | 8767 | 765 | 9999 | 3 | 10001 | 20243 | 1.79 |
| io-intensive unix producer | 25 | 10140 | 3 | 10069 | 10 | 13 | 0 | 48 | 0 | 55 | 0.02 |
| io-intensive net consumer | 26 | 30112 | 2 | 10634 | 8541 | 936 | 10001 | 0 | 10001 | 19587 | 2.04 |
| io-intensive net producer | 23 | 10139 | 2 | 10125 | 8 | 5 | 0 | 1 | 0 | 4 | 0.01 |
| cpu-intensive shm consumer | 11 | 43 | 2 | 39 | 3 | 1 | 0 | 0 | 0 | 266 | 99.68 |
| cpu-intensive shm producer | 30 | 43 | 2 | 39 | 3 | 1 | 0 | 0 | 0 | 44 | 88.66 |
| cpu-intensive unix consumer | 22 | 51 | 2 | 36 | 12 | 2 | 0 | 1 | 0 | 215 | 11.59 |
| cpu-intensive unix producer | 21 | 57 | 3 | 46 | 7 | 3 | 0 | 1 | 0 | 171 | 10.01 |
| cpu-intensive net consumer | 4 | 10042 | 2 | 9963 | 76 | 2 | 1 | 0 | 0 | 34 | 11.42 |
| cpu-intensive net producer | 10 | 10046 | 2 | 9902 | 135 | 8 | 0 | 1 | 0 | 129 | 9.98 |
| market-data shm consumer | 1 | 43 | 2 | 40 | 2 | 1 | 0 | 0 | 0 | 1 | 0.00 |
| market-data shm producer | 2 | 48 | 2 | 45 | 2 | 1 | 0 | 0 | 0 | 1 | 0.00 |
| market-data unix consumer | 1 | 142 | 2 | 138 | 3 | 1 | 0 | 0 | 0 | 2 | 0.00 |
| market-data unix producer | 2 | 152 | 3 | 147 | 3 | 1 | 0 | 1 | 0 | 2 | 0.00 |
| market-data net consumer | 1 | 142 | 2 | 137 | 1 | 4 | 0 | 0 | 0 | 4 | 0.00 |
| market-data net producer | 2 | 151 | 2 | 146 | 3 | 1 | 0 | 1 | 0 | 104 | 0.00 |

### Limits of these runs

- The `cpu-intensive` variants are not the same amount of work: `shm` computes 50000 values with batch 5000,
  `unix` and `net` 10000 values with batch 3000.
- Some samples in `cpu-intensive shm` runs are up to 44 s apart instead of 1 s. Cause unknown; `io-intensive` runs were within 2 s.

## Analysis

The runs in the table predate the per-syscall breakdown, so apart from `fsync`, which calls are made is inferred from the
workload sources.

### 1. Which IPC mechanism makes the most system calls? Why?

It depends on how the program uses it:

- **`cpu-intensive`:** `net`, about 10040 per side, one `send`/`recv` per value.
  `unix` batches all values into one `writev`/`readv` (51-57 calls in total), and `shm` needs almost none (43, mostly startup).
- **`io-intensive`:** the `shm` consumer made the most (32072, against about 30110 for `unix` and `net`).
  All three consumers `write` and `fsync` once per message (10001 `fsync` calls measured in each). The sockets add one `recv`
  per message; `shm` adds `futex` calls when the mutex or condition variable has to sleep or wake the other side.
- **`market-data`:** 100 updates. The socket variants make 142-152 calls per side, `shm` only 43-48.
  The difference of about 100 matches one `send`/`recv` per update, while `shm` copies updates through memory.

![Total syscalls per run](report-artefacts/plots/totals.png)

### 2. Why does the `shm` variant behave differently from the socket ones?

With sockets every transfer goes through the kernel, so it is at least one syscall on each side (per message or per batch).
With `shm` the data is copied through mapped memory and the kernel is involved only for synchronisation:

- `cpu-intensive` uses a mutex and the consumer polls in a loop, so it uses a lot of CPU but makes almost no syscalls.
- `io-intensive` uses condition variables, so a side that has to wait sleeps in `futex`. The `shm` producer has 9857 calls of
  1-10 ms and about 12000 context switches, consistent with waiting for the consumer's `fsync`. The socket producers
  send without waiting (55 and 4 context switches).

### 3. How does the histogram change between `cpu-intensive` and `io-intensive`?

![Share of syscalls by duration](report-artefacts/plots/durations.png)

![cpu-intensive over time](report-artefacts/plots/timeline-cpu-intensive.png)

![io-intensive over time](report-artefacts/plots/timeline-io-intensive.png)

- **`cpu-intensive`:** the time is spent computing in user space (CPU at 100%). There are few syscalls (except `net`) and
  almost all are below 100 us.
- **`io-intensive`:** many syscalls, in two groups: short ones below 100 us, and about 10000 per consumer in the 1-10 ms bucket.
  The `fsync` histogram confirms these are the `fsync` calls: 9997-10000 of 10001 took 1-10 ms. The consumers spend most of
  their time waiting for the disk (CPU peaks at 9-12%, about 2 context switches per message).
  The `unix` producer has 48 calls of 10 ms or more, probably `send` blocking on a full buffer.

## Project overview

The repository root `README.md` describes the approach, the steps taken and the end state.

## Use of LLMs

**Tools and models used:**
 - Claude Code (Sonnet, Opus), Codex(6.2 Sol)

**What we used it for:**
 - Understanding the concept on which EPBF is based along with how it works.
 - Help with syntax and documentation research
 - Code writing for long repetitive tasks

**Our train of thought when using it:**
 - Used it for explanation of EBPF documentation, instead of manually researching.
 - Used it to help organize tasks and their order

**Where it was wrong or we changed its suggestions:**
 - Without enough context, it suggested tasks that were too specific and do not bring enough value to the broader scope of the project 

**What we learned:**
 - How to analyze processes in order to develop fast and performant code