# eBPF Observer Report

## Running it

Everything happens in the course VM, from `ebpf-observer/` (the toolchain setup is in this folder's `README.md`):

```console
./run_all.sh                                    # build, run all 18 combinations, draw the charts
./run.sh <market-data|cpu-intensive|io-intensive> <shm|unix|net> [consumer|producer]   # or just one
```

Both build everything with Bazel first. Each run watches one process and writes
`results/<workload>-<ipc>-<role>.json`, and `run_all.sh` draws the charts into `results/plots/` at the end (you need
`python3-matplotlib` for that). The whole set takes 10-15 minutes and asks for the `sudo` password once, at the start.

The data and charts this report talks about live in `report-artefacts/`. Neither script writes there, so a new run won't
overwrite them. If you do want to swap them for a fresh run:

```console
cp results/*.json report-artefacts/results/
./plot_results.py report-artefacts/results report-artefacts/plots
```

## How we went about it

1. **Required stuff first.** We did the six TODOs one at a time and built after each one.
2. **Test on something boring before the real workloads.** Every metric got checked against a tiny script whose behaviour
   we already knew, like "100 sleeps and 100 failing `stat` calls per second". If the observer couldn't get that right,
   there was no point trusting it on anything else. A clean build doesn't mean it works.
3. **Then collect data**, and explain it using the measurements plus the workload source code.
4. **Every extra metric answers one question.** Which calls are slow (`fsync`)? Is the process computing or waiting (CPU
   time)? How much memory does it hold (RSS)? How often does it lose the CPU (context switches)? How long does it wait to
   get one back (runnable delay)? Which calls exactly (per-syscall breakdown)? Who wakes it up (`woken_by`)? How long is it
   off a CPU, and why (off-CPU time)? What does it read and write, and where (I/O per file)? And what is the disk doing in
   the meantime (block I/O)?

One thing shaped the whole design: the kernel programs and `main.c` never call each other. They only share BPF maps. So
the kernel side does as little as possible (take a timestamp, bump a counter), and `main.c` does all the maths.

Things that bit us along the way:

- `market-data` recorded nothing at first. It finished before the observer had even attached. Now `run.sh` starts the
  process paused, attaches, and only then lets it go.
- CPU time lagged behind reality, because a thread that has a CPU to itself barely ever gets switched out. `main.c` now
  also adds the time of threads that are still running.
- We wrote `since = 0` instead of `*since = 0`. It compiled fine, and would have quietly inflated CPU time.
- A thread's very last switch-out happens *after* its exit cleanup, so off-CPU tracking left one stale map entry behind
  for every thread that exited. We now skip the switch-out of a dead thread.
- Some samples were minutes apart. That turned out to be the whole VM pausing, not the observer (more on that in the
  limits of the runs).

## Progress

| TODO | File | Task | Status |
| ---- | ---- | ---- | ------ |
| 1 | `observer/observer.bpf.c` | duration to histogram bucket | done, tested |
| 2 | `observer/observer.bpf.c` | save timestamp on syscall entry | done, tested |
| 3 | `observer/observer.bpf.c` | duration, histogram, errors on exit | done, tested |
| 4 | `observer/observer.bpf.c` | clean up on thread exit | done, loads |
| 5 | `observer/main.c` | difference between two samples | done, tested |
| 6 | `observer/main.c` | read and sum the per-CPU map | done, tested |

## What each TODO does

- **TODO 1:** `duration_bucket()` maps a duration to bucket 0-4: `<10us`, `<100us`, `<1ms`, `<10ms`, `>=10ms`. A value
  exactly on a limit goes into the next bucket up.
- **TODO 2:** `on_sys_enter` saves the entry time in `syscall_start`, keyed by `pid_tgid`, but only for the process we're
  watching. If the map update fails, `start_failures` goes up.
- **TODO 3:** `on_sys_exit` works out the duration from that saved time, bumps the right histogram bucket, counts an error
  if the return value is negative, and deletes the entry. An exit with no saved entry counts as `unmatched_exits`.
- **TODO 4:** `on_thread_exit` deletes the exiting thread's `syscall_start` entry, because `exit` never comes back
  through `sys_exit`.
- **TODO 5:** `stats_sub()` subtracts the previous reading field by field, so each line covers just its own second.
- **TODO 6:** `read_totals()` reads key 0 of the per-CPU map and adds up every CPU's copy.
- We only commented code we wrote ourselves, and left the provided support code as it was.

## Beyond the TODOs: counting `fsync()` calls

Every sample has an `fsync_count`: how many `fsync()` calls finished in that second. So if a sample says
`"syscall_count": 600` and `"fsync_count": 250`, then 250 of those 600 calls were file syncs.

This is handy for `io-intensive`, where the consumer syncs its log after every update. It shows how much of the syscall
activity is just syncing the file, which the main duration histogram can't, since it lumps all syscalls together.

### How long did those syncs take?

`fsync_duration_histogram` gives the `fsync()` durations for each sample. `[0, 0, 2, 6, 2]`, for example, means 10 syncs,
two of which took at least 10 ms. That tells us whether the syncs are behind the slow calls in the I/O workload.

They are. In the `io-intensive` runs below, each consumer made 10001 `fsync` calls, and 9997-10000 of them took 1-10 ms.
That's the entire 1-10 ms bucket. Two catches: the syscall number we match (74) is x86-64 only, and `fdatasync` isn't
counted.

## Bonus metrics: CPU time and RSS

We tested these with a process that holds 200 MB and loops: busy for 0.5 s, asleep for 0.5 s. `cpu_percent` sat around
50, `cpu_time_ms` grew by about 500 per sample, and `rss_bytes` (220,049,408) came within 112 KiB of what `ps` said
(215,000 KiB).

```json
{"timestamp":1797074717,"pid":14352,"cpu_time_ms":861,"cpu_percent":50.2,"rss_bytes":220049408,"syscall_count":1,"syscall_errors":0,"fsync_count":0,"unmatched_exits":0,"start_failures":0,"syscall_duration_histogram":[0,0,0,0,1],"fsync_duration_histogram":[0,0,0,0,0]}
```

- `cpu_time_ms` (since attach) and `cpu_percent` (per second, using `CLOCK_MONOTONIC`): the `sched_switch` program adds
  each time slice of the target when it ends. At each sample, `main.c` also adds the time of target threads still on a
  CPU.
- `rss_bytes`: file, anonymous and shared memory pages from `task->mm->rss_stat`, saved whenever a target thread is
  switched out.
- Limits: a thread that's already running when we attach only counts from its next switch-in. RSS stays 0 until the
  first switch-out, and it ignores the small per-CPU remainders.

## Bonus metric: context switches

`context_switches` counts how often a target thread gets switched off a CPU each second (also in the `sched_switch`
program). We tested it with a process calling `sleep(0.01)` in a loop: about 90 switches per sample, the same as its
`syscall_count` (one switch per sleep), with `cpu_percent` at 0.1-0.2. We never compared it with `/proc/<pid>/status`,
but it matches `perf stat` (see the comparison with standard tools below).

We also re-ran the 200 MB busy/sleep test after adding this: `cpu_percent` 45-50, `cpu_time_ms` +500 per sample,
`rss_bytes` 220,123,136 and 1-3 switches per sample. So CPU time and RSS still worked.

## Extra: who is the process waiting for?

`woken_by` lists who woke the target's threads in each second, using `sched_waking`. The trick is that this program runs
in the *waker's* context, so `current` is whoever did the waking. `via` says what kind of waker it was: `task` (a
process), `softirq` (running on top of some process that may have nothing to do with it) or `interrupt` (a timer, the
disk and so on, with no process to name). `wakeups_lost` counts wake-ups that didn't fit in the map, which holds 256
wakers.

The interrupt check reads `__preempt_count`, which only works on x86. Anywhere else, interrupts would get blamed on
whatever process happened to be running.

To test it, a parent wrote to a pipe every 10 ms and its child read from it. The reader was woken by the writer's PID
(`via: task`, 89-99 per sample, matching its context switches), and the writer by `interrupt` (87-94, its `sleep` timer).
`wakeups_lost` stayed 0. On the real workloads it found that the `io-intensive shm` consumer wakes the producer, and that
the ext4 journal thread wakes the `io-intensive` consumers (see the analysis). `softirq` hardly shows up there.

## Bonus metric: runnable delay

`runnable_delay_ms` and `runnable_delay_histogram` (same five buckets as the syscalls) measure how long a thread waits
for a CPU once it's ready to run. The wait starts on `sched_wakeup` or `sched_wakeup_new`, or when a running thread gets
preempted, and it ends when the thread is switched back in. Its numbers match `runqlat` closely (see the comparison with
standard tools). We also tried comparing it with `/proc/<pid>/schedstat`, but that doesn't work: that file only covers
the main thread, and we count every thread. If a thread exits while it's still waiting, `on_thread_exit` cleans up its
entry.

## Per-syscall breakdown

`syscalls` lists, for each second, every syscall the process made: its number, name, count and total time. It handles up
to 512 syscall numbers, and `syscalls_lost` counts anything that didn't fit. The names come from the system headers at
build time.

On `market-data unix consumer`, the per-syscall counts add up to `syscall_count` (142) exactly, with `syscalls_lost` at
0. 101 of them are `recvfrom`: one per update (100) plus one more, probably the end of the stream. The rest is `execve`,
library loading and setup. Before this, we could only guess that from the source code. Now we measure it.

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

We also changed the sampling loop. It now waits for fixed one-second deadlines instead of sleeping for a second each
time, so samples don't slowly drift. If something stalls, it skips the seconds it missed instead of spitting them all
out in a burst.

To test all of this we wrote a Python process that, every loop, starts a thread, touches 64 MiB of new memory, writes
1 MiB to a file, `fsync`s it, reads it back and sleeps 0.5 s. Then we compared the observer with the kernel's own
counters in `/proc/<pid>/stat`, `/proc/<pid>/sched` and `/proc/<pid>/io`, read before and after. The `/proc` window was
a bit longer, so it saw 16 loops where the observer saw 15:

| Check | Observer | Kernel |
| --- | --- | --- |
| Page faults per loop | 16386 | 16386 (64 MiB is 16384 pages) |
| Major faults | 0 | 0 |
| CPU migrations | 1 | 1 |
| Bytes read and written per loop | 1 MiB each | 1 MiB each |
| Read and write calls per loop | 2 and 1 | 2 and 1 |

`io_by_resource` correctly named `data.bin`, with 1 MiB written and read per loop, and we got one `thread_start` and one
`thread_exit` line per loop. One quirk: `thread_start` often shows the parent's name (`python3`), because programs only
rename a thread after it starts. `thread_exit` has the real name.

## How much does the observer slow things down?

`sudo ./measure_overhead.py` times a syscall-heavy program and a context-switch-heavy program, 5 runs each, with and
without the observer, and prints the median slowdown.

| Workload | Alone (s) | Observed (s) | Slowdown |
| --- | --- | --- | --- |
| syscall-heavy (dd, 4 million calls) | 0.595 | 1.424 | +139.2% |
| switch-heavy (pipe ping-pong, 100000 round trips) | 4.240 | 12.673 | +198.9% |

- These two do almost nothing except go into the kernel, so they're close to the worst case.
- `dd`: an extra 0.83 s over 4 million calls works out to about 0.2 us per syscall.
- Ping-pong across CPUs: an extra 8.4 s is about 84 us per round trip. That's way more than 0.2 us per syscall can
  explain.
- So we pinned everything to one CPU (`sudo taskset -c 0 ./measure_overhead.py`):

| Workload | Alone (s) | Observed (s) | Slowdown |
| --- | --- | --- | --- |
| syscall-heavy (dd) | 0.601 | 1.432 | +138.3% |
| switch-heavy (ping-pong) | 0.296 | 0.389 | +31.4% |

  The extra cost of ping-pong drops to about 0.9 us per round trip, while `dd` doesn't change. So the huge number above
  has to do with waking another CPU in this VM. We never figured out exactly why.
- On a real course workload: `io-intensive unix` took 41.9 s and 40.7 s on its own, and about 44 s observed with every
  metric on (judging by its sample count). That's one run each, so it's only a rough check, but there's no big slowdown.

## Do the numbers match standard tools?

`./compare_tools.sh [workload] [ipc] [role]` (by default `io-intensive unix consumer`) runs one combination twice. Each
time, the observer and some standard tools are attached to the same process from the paused start, and at the end it
prints both sets of totals side by side:

- **First pass:** `perf stat` (context switches, migrations, page faults), plus `runqlat` (waits for a CPU),
  `offcputime` (off-CPU time) and `biolatency` (block requests and latency, for the whole disk) from `libbpf-tools`. We
  started with the bcc versions of those three, but bcc compiles against the kernel headers when it starts, and on this
  VM's kernel 7.0 that fails for `runqlat` and `biolatency`. The `libbpf-tools` versions use the kernel's BTF type
  information instead, the same way our observer does, and they work fine.
- **Second pass:** `strace -c` (syscall counts per name). It gets its own pass because `strace` slows the process down a
  lot, which would mess up the timing numbers.

The raw outputs and `summary.txt` go to `results/compare/`, which isn't part of the submission.

Here's what we got on `io-intensive unix consumer` (2026-12-12, one run of each pass):

| Metric | Observer | Tool | Difference | Tool |
| --- | --- | --- | --- | --- |
| Context switches | 21,638 | 21,637 | +1 | `perf stat` |
| CPU migrations | 13 | 13 | exact | `perf stat` |
| Page faults | 69 | 68 | +1 | `perf stat` |
| Major page faults | 0 | 0 | - | `perf stat` |
| Waits for a CPU | 21,638 | 21,638 | exact | `runqlat` |
| Off-CPU time | 23,286 ms | 23,278 ms | +0.03% | `offcputime` |
| Block requests (whole disk) | 50,112 | 50,097 | +0.03% | `biolatency` |
| All syscalls | 30,110 | 30,110 | exact | `strace -c` |
| Per syscall (10 most frequent) | `write` 10,066, `fsync` 10,001, `recvfrom` 10,001, ... | same | exact for all 10 | `strace -c` |

The tools use power-of-2 bins for their histograms, so we counted each of their bins in the observer bucket that contains
its lower bound. That makes this part only approximate:

| Histogram | Observer `<10us` / `<100us` / `<1ms` / `<10ms` / `>=10ms` | Tool |
| --- | --- | --- |
| Runnable delay | 11,714 / 9,575 / 342 / 7 / 0 | 12,095 / 9,321 / 215 / 7 / 0 (`runqlat`) |
| Block latency | 0 / 0 / 49,868 / 244 / 0 | 0 / 0 / 49,911 / 186 / 0 (`biolatency`) |

The observer attaches a moment before the tools and is stopped a moment after them, which is probably where the one extra
event or millisecond comes from. The histogram differences come from the bin edges: the tools' 8-15 us bin lands
entirely in `<10us` here, and their 512-1023 us bin entirely in `<1ms`.

## Charts

`./plot_results.py [RESULTS_DIR [OUT_DIR]]` (needs `python3-matplotlib`) draws the total syscalls per run, the share of
syscalls by duration, and how each metric changes over time for each workload (syscalls, `fsync`, CPU, RSS, context
switches, runnable delay, off-CPU time, migrations, page faults, bytes read and written). It also writes `summary.csv`
with the top 5 syscalls per run. Any metric that's missing from the data just gets left out.

## The runs

- `run.sh` starts the observed process paused, attaches the observer and then resumes it, so even very short runs get
  caught. That means the counts include process startup (`exec`, dynamic loading). Every run below uses it.
- First, a test process (a Python loop with one failing `stat` and then `sleep(0.01)`), with the observer attached by PID:
  - Everything loaded and attached, and `start_failures` stayed 0.
  - 150-226 syscalls per line, half of them errors: one `stat` and one sleep per loop.
  - The sleeps land in the `>=10ms` bucket, and the `stat` calls almost all under 100 us.
  - `unmatched_exits` was 1, only in the first line: the syscall that was already running when we attached.
  - This test is single-threaded, so it doesn't exercise the thread exit cleanup (TODO 4).

  ```json
  {"timestamp":1797065095,"pid":17728,"syscall_count":174,"syscall_errors":87,"unmatched_exits":0,"start_failures":0,"syscall_duration_histogram":[75,11,1,0,87]}
  ```
- Then all 18 combinations, with `./run_all.sh` (2026-12-12, 4 CPUs), one run each. Because of the paused start, the
  counts include process startup (`execve`, library loading), which is most of what the short `market-data` runs do. The
  numbers are totals over all samples of a run. The columns after `errors` are the syscall duration buckets, `CPU s` is
  the last `cpu_time_ms`, and `Wait ms` is the total runnable delay. In every single run, `start_failures`,
  `syscalls_lost`, `wakeups_lost`, `io_resources_lost` and `events_lost` were all 0, the per-syscall counts added up
  exactly to `syscall_count`, and `rss_bytes` stayed under 2 MiB.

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

The top 3 syscalls and the main wakers per run (we left out `run.sh` itself, which wakes the paused process once):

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

And the newer metrics per run. The `other` resources are mostly standard output, which `run.sh` sends to `/dev/null`. Block
requests are counted for the whole disk (`all`) and for the ones the observed process sent itself (`own`):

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

- The `cpu-intensive` variants don't do the same amount of work: `shm` computes 50000 values in batches of 5000, while
  `unix` and `net` compute 10000 values in batches of 3000.
- Some samples in the `cpu-intensive shm` runs are really far apart: up to 138 s in the consumer and 125 s in the
  producer. The observer waits for fixed deadlines and skips any it missed, so a gap like that means the observer itself
  didn't run at all. In some of these gaps the observed process didn't use any CPU either, so most likely the host paused
  the whole VM (we'd already seen the VM freeze once before). In the 138 s gap, though, the process was credited with
  138 s of CPU, because a thread that's running when the VM stops counts as running the whole time. So the `CPU s` of
  these two runs is inflated, and a sample like that covers the whole gap. We can't fix the VM, so we just live with it.
- The disk was slower this time than in our previous set of runs: a consumer `fsync` took 4.1 ms on average, against
  2.3 ms before, so the `io-intensive` runs took 42-45 s instead of 24-26 s. It took about 41 s without the observer too,
  so that's not on us.
- Off-CPU time is counted when the wait *ends*. A wait that's still going at the last sample never shows up: the `net`
  producers send everything at once and then wait until the end, so they only show 0.5 s off-CPU. And a long wait that
  ends inside one sample shows up as a spike (up to 1.7 s in one sample for the `io-intensive unix` producer).
- We don't record which syscall each error came from.

## Analysis

The syscall names come from the per-syscall breakdown. *Why* a program makes those calls comes from reading the workload
source.

### 1. Which IPC mechanism makes the most system calls? Why?

It depends on how the program uses it:

- **`cpu-intensive`:** `net` makes the most, about 10040 per side: 10000 `sendto` on one side and 10001 `recvfrom` on the
  other, one per value. `unix` sends in batches (10 `writev` and 10 `readv`, 51-57 calls in total), and `shm` makes only
  the 43 calls it needs to start up.
- **`io-intensive`:** the `shm` consumer made the most (32749, against about 30110 for `unix` and `net`). All three
  consumers make about 10000 `write` and 10001 `fsync`. The socket consumers add 10001-10003 `recvfrom` on top, and the
  `shm` consumer adds 12638 `futex` calls instead, to wait for the producer and wake it up.
- **`market-data`:** 100 updates. The socket versions make 142-152 calls per side, `shm` only 43-48. The difference is
  exactly the 100 `sendto` and 101 `recvfrom` (100 updates plus the end of the stream).

![Total syscalls per run](report-artefacts/plots/totals.png)

### 2. Why does the `shm` variant behave differently from the socket ones?

With sockets, every single transfer is a syscall on both sides. With `shm`, the data goes through shared memory, and the
kernel only gets involved when someone has to wait:

- `cpu-intensive` uses a mutex, and the consumer just polls in a loop, so it never needs the kernel: 43 syscalls, and it's
  almost never off a CPU (0.08 s off-CPU against over 100 s of CPU time; the limits above explain why that CPU time is
  inflated).
- `io-intensive` uses condition variables. The `shm` producer made 22631 `futex` calls and got woken by the consumer 12711
  times, so it spends its life waiting for the consumer: about 9900 waits of 1-10 ms, one per consumer `fsync`, 42 s
  blocked in total. The cool part is that the observer found this link on its own. No syscall says which process is on
  the other side, only `woken_by` does. The socket producers barely wait at all (19 and 60 context switches), because the
  socket buffers soak up their messages.

### 3. How does the histogram change between `cpu-intensive` and `io-intensive`?

![Share of syscalls by duration](report-artefacts/plots/durations.png)

![cpu-intensive over time](report-artefacts/plots/timeline-cpu-intensive.png)

![io-intensive over time](report-artefacts/plots/timeline-io-intensive.png)

- **`cpu-intensive`:** the time goes into computing in user space (CPU at 100%). There aren't many syscalls (except with
  `net`), and nearly all of them take under 10 us.
- **`io-intensive`:** lots of syscalls, in two groups: quick ones under 100 us, and about 10000 per consumer that take
  1-10 ms. The `fsync` histogram shows those are the `fsync` calls: 9975-9986 of the 10001 took 1-10 ms. And `woken_by`
  shows what each `fsync` is waiting for: every consumer was woken about 10000 times by `jbd2/sda2-8`, the ext4 journal
  thread that actually commits the data to disk, plus 8600-9400 interrupts. The consumers spend most of their time
  waiting: CPU at most 12-19%, about 2 context switches per message, and about 38 s blocked off-CPU against 0.1 s waiting
  for a CPU.
- Block I/O shows what the disk is doing meanwhile: about 50000 requests per `io-intensive` run, which is 5 per `fsync`.
  Only one of those 5 (10002-10030 per run) comes from the consumer itself. The rest come from the journal thread. Each
  request takes 0.1-10 ms, almost 90% of them under 1 ms, so a single `fsync` (4.1 ms on average) is really a chain of
  several disk requests.
- The `unix` producer has 48 calls of 10 ms or more, and the consumer woke it 48 times: that's `sendto` blocking on a full
  socket buffer until the consumer catches up and reads.

## Project overview

The `README.md` at the repository root tells the story: our approach, the steps we took and where the project ended up.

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