# eBPF Observer Report

## How to build and run

In the course VM, from `ebpf-observer/` (toolchain setup: see `README.md` here):

```console
./run_all.sh                                    # compile, run all 18 combinations, draw the charts
./run.sh <market-data|cpu-intensive|io-intensive> <shm|unix|net> [consumer|producer]   # or one combination
```

Both compile everything with Bazel first. Each run observes one process and writes `results/<workload>-<ipc>-<role>.json`;
`run_all.sh` then draws `results/plots/` (needs `python3-matplotlib`). The full set takes 10-15 minutes and asks for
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
   CPU (runnable delay), which calls exactly (per-syscall breakdown), who wakes it up (`woken_by`), how long it is off a
   CPU and why (off-CPU time), how much it reads and writes and where (I/O per file), and what the disk does meanwhile
   (block I/O).

The kernel programs and `main.c` never call each other; they only share BPF maps. The kernel side only timestamps and
counts, and `main.c` does the arithmetic.

Problems met on the way:

- `market-data` recorded nothing, because it ended before the observer attached. `run.sh` now starts the observed
  process paused, attaches, then resumes it.
- A thread alone on a CPU is rarely switched out, so CPU time lagged; `main.c` adds the time of threads still running.
- `since = 0` instead of `*since = 0` compiled but would have inflated CPU time.
- A thread's last switch-out happens after its exit cleanup, so off-CPU tracking first left one map entry behind per
  exited thread; the switch-out of a dead thread is now skipped.
- Long gaps between samples turned out to be pauses of the whole VM, not of the observer (see the limits of the runs).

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
`wakeups_lost` was 0. On the workloads it names the `io-intensive shm` consumer as the waker of the producer, and the
ext4 journal thread as the waker of the `io-intensive` consumers (see the analysis). `softirq` entries are rare there.

## Bonus metric: runnable delay

`runnable_delay_ms` and `runnable_delay_histogram` (same five buckets as syscalls): the wait starts on `sched_wakeup`,
`sched_wakeup_new` or when a running thread is preempted, and ends when the thread is switched in. Loads and reports on a
real run; its distribution matches `runqlat` closely (see the comparison with standard tools). A comparison with `/proc/<pid>/schedstat` was tried and does
not work for this: that file covers the main thread only, while the observer also counts other threads.
Entries of a thread that exits while waiting are removed in `on_thread_exit`.

## Per-syscall breakdown

`syscalls` lists number, name, count and total time per syscall in the interval (512 numbers; `syscalls_lost` counts
overflow). Names are generated from the system headers at build time.

Run of `market-data unix consumer`: the per-syscall counts add up to `syscall_count` (142), with `syscalls_lost` 0.
101 of them are `recvfrom`: one per update (100) plus one more, presumably the end of the stream. The rest are `execve`,
library loading and setup. This measures what was inferred from the source before.

## More metrics: off-CPU time, migrations, page faults, I/O, block I/O, thread events

| Field | How it is measured |
| --- | --- |
| `off_cpu_ms`, split into `off_cpu_runnable_ms` and `off_cpu_blocked_ms`, `off_cpu_histogram` | time from a thread's switch-out to its next switch-in, split by whether it was still runnable (preempted) or blocked; counted when the wait ends |
| `cpu_migrations` | `sched_migrate_task` for a target thread |
| `page_faults`, `minor_page_faults`, `major_page_faults`, `page_fault_duration_histogram` | `fentry`/`fexit` on `handle_mm_fault`; retried and failed faults are skipped, as the kernel's own counters do |
| `read_bytes`, `write_bytes`, `read_operations`, `write_operations`, `io_errors`, `io_duration_histogram` | return value of the read and write syscalls (`read`, `pread64`, `readv`, `recvfrom`, `recvmsg`, `preadv(2)` and the write equivalents); x86-64 numbers |
| `io_by_resource` | the same, per descriptor: the file is looked up in the task's descriptor table at syscall exit, giving its kind (`file`, `socket`, `pipe`, `other`), inode and, for files, the name |
| `block_io_requests`, `block_io_requests_target`, `block_io_latency_histogram` | `block_rq_issue` to `block_rq_complete`, matched by request; counted for the whole device, and separately when issued from the target's own context |
| event lines with `"event"`: `thread_start` or `thread_exit` | `sched_process_fork` (new thread of the target) and `sched_process_exit`, sent through a ring buffer as soon as they happen |

The sampling loop now waits for fixed one-second deadlines instead of sleeping one second, so samples do not drift; after a
stall it skips the missed seconds instead of printing them in a burst.

Tested with a Python process that, once per loop, starts one thread, touches 64 MiB of new memory, writes 1 MiB to a file,
`fsync`s it, reads it back and sleeps 0.5 s. Compared with the kernel's counters in `/proc/<pid>/stat`, `/proc/<pid>/sched`
and `/proc/<pid>/io` read before and after (the `/proc` window was slightly longer: 16 loops against 15):

| Check | Observer | Kernel |
| --- | --- | --- |
| Page faults per loop | 16386 | 16386 (64 MiB is 16384 pages) |
| Major faults | 0 | 0 |
| CPU migrations | 1 | 1 |
| Bytes read and written per loop | 1 MiB each | 1 MiB each |
| Read and write calls per loop | 2 and 1 | 2 and 1 |

`io_by_resource` named `data.bin` with 1 MiB written and read per loop, and there was one `thread_start` and one
`thread_exit` line per loop. A thread's name in `thread_start` is often its parent's (`python3`), because programs rename a
thread only after it starts; `thread_exit` has the final name. Off-CPU time and block latency have no matching kernel
counter and were only checked for plausibility.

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
- On a course workload: `io-intensive unix` took 41.9 s and 40.7 s alone, and about 44 s (by its sample count) observed with all
  metrics. One run each, so only a rough check: no large slowdown on this workload.

## Comparison with standard tools

`./compare_tools.sh [workload] [ipc] [role]` (default `io-intensive unix consumer`) runs one combination twice with the
observer and standard tools attached to the same process from the paused start, and compares the totals:

- **First pass:** `perf stat` (context switches, migrations, page faults), `runqlat` (waits for a CPU), `offcputime`
  (off-CPU time) and `biolatency` (block requests and latency, whole disk), all from `libbpf-tools`. The bcc versions of
  these tools compile against the kernel headers when they start, which fails on this VM's kernel 7.0 for `runqlat` and
  `biolatency`; the `libbpf-tools` versions use the kernel's BTF type information instead, as the observer does.
- **Second pass:** `strace -c` (syscall counts per name). It is a separate pass because `strace` slows the process a lot.

Raw outputs and `summary.txt` go to `results/compare/`, which is not submitted.

Result on `io-intensive unix consumer` (2026-12-12):

| Metric | Observer | Tool | Difference | Tool |
| --- | --- | --- | --- | --- |
| Context switches | 19,672 | 19,670 | +0.0% | `perf stat` |
| CPU migrations | 16 | 15 | +1 | `perf stat` |
| Page faults | 69 | 68 | +1 | `perf stat` |
| Major page faults | 0 | 0 | - | `perf stat` |
| Off-CPU time | 22,938 ms | 22,907 ms | +0.1% | `offcputime` |
| All syscalls | 30,110 | 30,110 | exact | `strace -c` |
| Per syscall (10 most frequent) | `write` 10,066, `fsync` 10,001, `recvfrom` 10,001, ... | same | exact for all 10 | `strace -c` |

The observer attaches a moment before the tools and is stopped after them, which plausibly explains the one or two extra
events.

Before the script used `libbpf-tools`, runnable delay and block latency were checked by hand with `runqlat-libbpf` and
`biolatency-libbpf` during a separate `./run.sh io-intensive unix consumer`. `biolatency` was started before the run and `runqlat` attached to the
consumer a moment after it started, both stopped by hand after it ended. Tool bins are powers of 2, counted here in the
observer bucket that contains their lower bound, so the bucket comparison is approximate:

| Metric | Observer | Tool | Difference |
| --- | --- | --- | --- |
| Block requests (whole disk) | 50,157 | 50,620 (`biolatency`) | -0.9% |
| Block latency `<1ms` / `<10ms` / `>=10ms` | 49,949 / 208 / 0 | 50,370 / 242 / 8 | about the same |
| Waits for a CPU | 18,943 | 17,295 (`runqlat`) | -8.7% for the tool |
| Runnable delay `<10us` / `<100us` / `<1ms` / `<10ms` | 84.6% / 14.3% / 1.1% / 0.03% | 87.2% / 12.1% / 0.7% / 0.03% | about the same |

`biolatency` ran slightly longer than the observed process, so it saw a few more disk requests. `runqlat` started late, so it
missed the first waits: about 730 per second, which would account for its 1,648 fewer if it attached about 2 s late. That
was not measured. The share per bucket matches closely; the tool's 8-15 us bin falls entirely into `<10us` here, which
explains part of the difference.

## Plots

`./plot_results.py [RESULTS_DIR [OUT_DIR]]` (needs `python3-matplotlib`) draws total syscalls per run, the share of
syscalls by duration, metrics over time per workload (syscalls, `fsync`, CPU, RSS, context switches, runnable delay,
off-CPU time, migrations, page faults, bytes read and written), and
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
- All 18 combinations, run with `./run_all.sh` (2026-12-12, 4 CPUs), one run each, all with the paused start, so counts
  include process startup (`execve`, library loading), which dominates the short `market-data` runs. Totals over all
  samples of a run; columns after `errors` are the syscall duration buckets; `CPU s` is the last `cpu_time_ms`; `Wait ms`
  is the total runnable delay. In every run `start_failures`, `syscalls_lost`, `wakeups_lost`, `io_resources_lost` and
  `events_lost` were 0, the per-syscall counts add up exactly to `syscall_count`, and `rss_bytes` stayed under 2 MiB.

| Workload, IPC, role | Samples | Syscalls | Errors | <10us | <100us | <1ms | <10ms | >=10ms | fsync | Ctx switches | CPU s | Wait ms |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| io-intensive shm consumer | 45 | 32749 | 2 | 4298 | 14918 | 3529 | 9979 | 25 | 10001 | 23529 | 5.23 | 618.7 |
| io-intensive shm producer | 44 | 22767 | 22 | 11699 | 554 | 612 | 9895 | 7 | 0 | 12747 | 0.35 | 637.1 |
| io-intensive unix consumer | 44 | 30110 | 2 | 8459 | 9474 | 2175 | 9983 | 19 | 10001 | 20242 | 4.00 | 749.3 |
| io-intensive unix producer | 42 | 10140 | 3 | 10017 | 36 | 37 | 2 | 48 | 0 | 60 | 0.06 | 9.6 |
| io-intensive net consumer | 42 | 30112 | 2 | 9567 | 8849 | 1691 | 9991 | 14 | 10001 | 20131 | 3.75 | 602.8 |
| io-intensive net producer | 44 | 10139 | 2 | 10104 | 17 | 16 | 1 | 1 | 0 | 19 | 0.04 | 5.8 |
| cpu-intensive shm consumer | 29 | 43 | 2 | 33 | 7 | 2 | 1 | 0 | 0 | 520 | 157.80 | 80.2 |
| cpu-intensive shm producer | 16 | 43 | 2 | 36 | 6 | 0 | 1 | 0 | 0 | 345 | 159.93 | 74.7 |
| cpu-intensive unix consumer | 26 | 51 | 2 | 30 | 18 | 1 | 1 | 1 | 0 | 78 | 17.73 | 35.7 |
| cpu-intensive unix producer | 22 | 57 | 3 | 36 | 18 | 2 | 0 | 1 | 0 | 48 | 14.13 | 11.4 |
| cpu-intensive net consumer | 18 | 10042 | 2 | 9918 | 114 | 9 | 1 | 0 | 0 | 117 | 18.79 | 31.5 |
| cpu-intensive net producer | 8 | 10046 | 2 | 9889 | 154 | 2 | 0 | 1 | 0 | 14 | 15.03 | 5.1 |
| market-data shm consumer | 1 | 43 | 2 | 40 | 2 | 1 | 0 | 0 | 0 | 2 | 0.00 | 0.6 |
| market-data shm producer | 2 | 48 | 2 | 43 | 4 | 1 | 0 | 0 | 0 | 1 | 0.00 | 0.1 |
| market-data unix consumer | 1 | 142 | 2 | 134 | 6 | 2 | 0 | 0 | 0 | 60 | 0.00 | 0.9 |
| market-data unix producer | 2 | 152 | 3 | 142 | 6 | 3 | 0 | 1 | 0 | 104 | 0.01 | 0.9 |
| market-data net consumer | 1 | 142 | 2 | 130 | 9 | 3 | 0 | 0 | 0 | 3 | 0.01 | 0.3 |
| market-data net producer | 2 | 151 | 2 | 138 | 11 | 1 | 0 | 1 | 0 | 2 | 0.01 | 0.2 |

Top 3 syscalls and main wakers per run (`run.sh` itself, which resumes the paused process once, is left out):

| Workload, IPC, role | Top syscalls | Woken by |
| --- | --- | --- |
| io-intensive shm consumer | `futex` 12638, `write` 10066, `fsync` 10001 | jbd2/sda2-8 (task) 10001, interrupt 8665 |
| io-intensive shm producer | `futex` 22631, `write` 66, `read` 26 | io-shm-consumer (task) 12711 |
| io-intensive unix consumer | `write` 10066, `fsync` 10001, `recvfrom` 10001 | jbd2/sda2-8 (task) 10001, interrupt 9353 |
| io-intensive unix producer | `sendto` 10000, `write` 66, `read` 26 | io-unix-consume (task) 48, migration/0 (task) 1 |
| io-intensive net consumer | `write` 10066, `recvfrom` 10003, `fsync` 10001 | jbd2/sda2-8 (task) 10002, interrupt 9429 |
| io-intensive net producer | `sendto` 10000, `write` 66, `read` 26 | io-net-consumer (softirq) 1 |
| cpu-intensive shm consumer | `mmap` 9, `brk` 3, `mprotect` 3 | - |
| cpu-intensive shm producer | `mmap` 9, `brk` 3, `close` 3 | - |
| cpu-intensive unix consumer | `readv` 10, `mmap` 8, `close` 3 | cpuint-unix-pro (task) 2 |
| cpu-intensive unix producer | `writev` 10, `mmap` 8, `close` 4 | cpuint-unix-con (task) 1 |
| cpu-intensive net consumer | `recvfrom` 10001, `mmap` 8, `fstat` 3 | cpuint-net-prod (softirq) 1 |
| cpu-intensive net producer | `sendto` 10000, `mmap` 8, `close` 4 | cpuint-net-cons (softirq) 1 |
| market-data shm consumer | `mmap` 9, `close` 3, `brk` 3 | - |
| market-data shm producer | `mmap` 9, `openat` 4, `close` 4 | - |
| market-data unix consumer | `recvfrom` 101, `mmap` 8, `mprotect` 3 | md-unix-produce (task) 58 |
| market-data unix producer | `sendto` 100, `mmap` 8, `close` 5 | md-unix-consume (task) 1 |
| market-data net consumer | `recvfrom` 101, `mmap` 8, `fstat` 3 | md-net-producer (softirq) 1 |
| market-data net producer | `sendto` 100, `mmap` 8, `close` 5 | md-net-consumer (softirq) 1 |

The newer metrics per run. `other` resources are mostly standard output, which `run.sh` sends to `/dev/null`. Block requests
are for the whole disk (`all`) and those issued by the observed process itself (`own`):

| Workload, IPC, role | Off-CPU s (blocked / runnable) | Migrations | Page faults | Read KiB | Written KiB | Top resources | Block requests (own / all) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| io-intensive shm consumer | 38.4 / 0.11 | 36 | 70 | 2 | 753 | updates.log 491 KiB, other 263 KiB | 10009 / 50152 |
| io-intensive shm producer | 42.0 / 0.00 | 76 | 71 | 97 | 263 | other 263 KiB, updates__10k.txt 94 KiB | 0 / 50110 |
| io-intensive unix consumer | 38.4 / 0.09 | 40 | 69 | 315 | 755 | updates.log 492 KiB, socket 312 KiB | 10030 / 50163 |
| io-intensive unix producer | 40.1 / 0.00 | 5 | 69 | 97 | 575 | socket 312 KiB, other 263 KiB | 0 / 50134 |
| io-intensive net consumer | 37.6 / 0.06 | 48 | 70 | 266 | 770 | updates.log 507 KiB, socket 264 KiB | 10002 / 50133 |
| io-intensive net producer | 0.5 / 0.00 | 3 | 71 | 97 | 526 | socket 264 KiB, other 263 KiB | 0 / 50167 |
| cpu-intensive shm consumer | 0.0 / 0.08 | 3 | 69 | 2 | 0 | libc.so.6 2 KiB, other 0 KiB | 0 / 296 |
| cpu-intensive shm producer | 0.0 / 0.07 | 2 | 116 | 2 | 0 | libc.so.6 2 KiB, other 0 KiB | 0 / 151 |
| cpu-intensive unix consumer | 14.3 / 0.04 | 5 | 113 | 42 | 0 | socket 39 KiB, libc.so.6 2 KiB | 0 / 108 |
| cpu-intensive unix producer | 0.5 / 0.01 | 3 | 113 | 2 | 39 | socket 39 KiB, libc.so.6 2 KiB | 0 / 189 |
| cpu-intensive net consumer | 0.0 / 0.03 | 4 | 68 | 42 | 0 | socket 39 KiB, libc.so.6 2 KiB | 0 / 21 |
| cpu-intensive net producer | 0.5 / 0.01 | 0 | 67 | 2 | 39 | socket 39 KiB, libc.so.6 2 KiB | 0 / 49 |
| market-data shm consumer | 0.0 / 0.00 | 0 | 65 | 2 | 2 | libc.so.6 2 KiB, other 2 KiB | 0 / 1 |
| market-data shm producer | 0.0 / 0.00 | 0 | 70 | 3 | 2 | libc.so.6 2 KiB, other 2 KiB | 0 / 1 |
| market-data unix consumer | 0.0 / 0.00 | 0 | 66 | 6 | 2 | socket 3 KiB, libc.so.6 2 KiB | 0 / 19 |
| market-data unix producer | 0.5 / 0.00 | 0 | 69 | 3 | 6 | socket 3 KiB, other 2 KiB | 0 / 1 |
| market-data net consumer | 0.0 / 0.00 | 0 | 68 | 5 | 2 | socket 3 KiB, libc.so.6 2 KiB | 0 / 0 |
| market-data net producer | 0.5 / 0.00 | 0 | 70 | 3 | 5 | socket 3 KiB, other 2 KiB | 0 / 1 |

### Limits of these runs

- The `cpu-intensive` variants are not the same amount of work: `shm` computes 50000 values with batch 5000,
  `unix` and `net` 10000 values with batch 3000.
- Some samples in the `cpu-intensive shm` runs are far apart: up to 138 s in the consumer and 125 s in the producer.
  The observer waits for fixed deadlines and skips missed ones, so such a gap means the observer itself did not run.
  In some gaps the observed process used no CPU either, so most likely the whole VM was paused by the host, which matches
  an earlier VM freeze. In the 138 s gap the observed process was credited with 138 s of CPU: a thread running when the VM
  stops is counted as running throughout. So `CPU s` of these two runs is inflated. Values in such a sample cover the whole gap.
- The disk was slower than in the previous set of runs: a consumer `fsync` took 4.1 ms on average, against 2.3 ms before,
  so the `io-intensive` runs took 42-45 s instead of 24-26 s. Without the observer it took about 41 s too, so the observer
  is not the cause.
- Off-CPU time is counted when the wait ends. A wait that is still going on at the last sample is missing: the `net`
  producers send everything at once and then wait until the end, so they show only 0.5 s off-CPU. A long wait ending
  inside one sample shows as a spike (up to 1.7 s per sample for the `io-intensive unix` producer).
- Which syscalls returned errors is not recorded per syscall.

## Analysis

Syscall names come from the per-syscall breakdown; *why* a program makes them comes from the workload sources.

### 1. Which IPC mechanism makes the most system calls? Why?

It depends on how the program uses it:

- **`cpu-intensive`:** `net`, about 10040 per side: 10000 `sendto` on one side and 10001 `recvfrom` on the other, one per
  value. `unix` sends in batches (10 `writev` and 10 `readv`, 51-57 calls in total), and `shm` makes only the 43 calls of
  starting up.
- **`io-intensive`:** the `shm` consumer made the most (32749, against about 30110 for `unix` and `net`). All three
  consumers make about 10000 `write` and 10001 `fsync`. The socket consumers add 10001-10003 `recvfrom`; the `shm`
  consumer adds 12638 `futex` instead, to wait for and wake the producer.
- **`market-data`:** 100 updates. The socket variants make 142-152 calls per side, `shm` only 43-48. The difference is
  exactly the 100 `sendto` and 101 `recvfrom` (100 updates plus the end of the stream).

![Total syscalls per run](report-artefacts/plots/totals.png)

### 2. Why does the `shm` variant behave differently from the socket ones?

With sockets every transfer is a syscall on each side. With `shm` the data moves through mapped memory and the kernel is
needed only to wait:

- `cpu-intensive` uses a mutex and the consumer polls in a loop, so it never needs the kernel: 43 syscalls, and almost
  never off a CPU (0.08 s off-CPU against more than 100 s of CPU time; see the limits for why the CPU time is inflated).
- `io-intensive` uses condition variables. The `shm` producer made 22631 `futex` calls and was woken by the consumer
  12711 times, so it spends its time waiting for the consumer (about 9900 waits of 1-10 ms, one consumer `fsync` each,
  42 s blocked in total).
  The observer found this link by itself: no syscall names the other process, only `woken_by` does. The socket producers
  hardly wait (19 and 60 context switches), because the socket buffers absorb their messages.

### 3. How does the histogram change between `cpu-intensive` and `io-intensive`?

![Share of syscalls by duration](report-artefacts/plots/durations.png)

![cpu-intensive over time](report-artefacts/plots/timeline-cpu-intensive.png)

![io-intensive over time](report-artefacts/plots/timeline-io-intensive.png)

- **`cpu-intensive`:** the time is spent computing in user space (CPU at 100%). There are few syscalls (except `net`) and
  almost all take under 10 us.
- **`io-intensive`:** many syscalls, in two groups: short ones under 100 us, and about 10000 per consumer of 1-10 ms.
  The `fsync` histogram shows these are the `fsync` calls: 9975-9986 of 10001 took 1-10 ms.
  `woken_by` shows what each `fsync` waits for: every consumer was woken about 10000 times by `jbd2/sda2-8`, the ext4
  journal thread, which commits the data to disk, plus 8600-9400 interrupts. The consumers mostly wait (CPU at most 12-19%,
  about 2 context switches per message, about 38 s blocked off-CPU against 0.1 s waiting for a CPU).
- Block I/O shows what the disk does meanwhile: about 50000 requests per `io-intensive` run, 5 per `fsync`. Only one of
  the 5 (10002-10030 per run) is issued by the consumer itself; the others come from the journal thread. Each request
  takes 0.1-10 ms, almost 90% under 1 ms, so an `fsync` (4.1 ms on average) is a chain of several disk requests.
- The `unix` producer has 48 calls of 10 ms or more and was woken 48 times by the consumer: `sendto` blocking on a full
  socket buffer until the consumer reads.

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