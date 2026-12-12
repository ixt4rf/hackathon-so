# eBPF syscall observer

A tool that attaches to a running process and reports, once per second, what that process is doing from the kernel's
point of view. The process is not modified.

- Assignment statement and setup: [ebpf-observer/README.md](ebpf-observer/README.md)
- Detailed measurements and analysis: [ebpf-observer/REPORT.md](ebpf-observer/REPORT.md)

## Approach

1. **Finish the required core first.** The six TODOs, one at a time, building after each.
2. **Test against a process with known behaviour** before trusting it on the workloads: if a script makes 100 sleeps and
   100 failing `stat` calls per second, the observer should say so.
3. **Only then collect data** and explain it from the workload sources.
4. **Add metrics one question at a time:** what are the slow calls (`fsync`), is the process computing or waiting
   (CPU time), how much memory does it hold (RSS), how often does it give up the CPU (context switches).

The design follows from one constraint: the kernel programs and the user program never call each other, they only share
BPF maps. The kernel side does as little as possible (timestamp, count), and `main.c` does the arithmetic.

```text
target process ──syscall / CPU switch──► eBPF programs ──► BPF maps ──read every 1 s──► observer ──► JSON lines
```

## Steps taken

### 1. Syscall statistics (TODO 1-6)

| Problem | Decision |
| --- | --- |
| Measure how long a call takes | save the time on `sys_enter`, subtract on `sys_exit`, keyed by **thread**, since threads can be in calls at the same time |
| The tracepoints fire for every process | filter on the target's process ID first |
| Several CPUs update the counters | a per-CPU map, so plain increments are safe; `main.c` sums the copies |
| Counters only grow | subtract the previous reading to get one interval |
| `exit` never returns | delete its saved entry on `sched_process_exit` |
| A call already running at attach | count it as `unmatched_exits` instead of guessing a duration |

Checked with the Python test process: half of the calls were errors, the sleeps landed in `>=10ms` and the `stat` calls
almost all below 100 us.

### 2. First runs, and what was wrong with them

- `market-data` recorded **nothing**: it reads 100 updates and finished before the observer attached.
  `run.sh` now starts the observed process paused (`kill -STOP $$`, then `exec`, which keeps the PID), attaches the
  observer and resumes it. The workloads themselves are unchanged, as the assignment requires.
- One attempt at this froze the VM. The cause was not established; the change was reverted, the VM was given more memory,
  and it was applied again.
- A password prompt from a background `sudo` let a short workload finish unobserved, so `run.sh` asks for it at the start.

### 3. `fsync` counting and durations

The `io-intensive` consumers showed about 10000 calls in the 1-10 ms bucket, and the syscall totals alone could not say
which calls those were. `fsync_count` and `fsync_duration_histogram` were added to answer that. This work was done on a
separate branch and merged, resolving conflicts in `.gitignore`, `main.c` and `observer.bpf.c`.

### 4. CPU time, RSS and context switches

All three use one program on `sched_switch`.

- **CPU time:** add the time slice when a target thread leaves a CPU. A thread alone on a CPU may not be switched out for
  seconds, so `main.c` also adds the time of threads that are still running.
- **RSS:** a current value, not a counter, so it is a global variable read from `task->mm`, not part of the per-CPU sums.
  `/proc` is not used.
- **Context switches:** one per switch-out of a target thread.

One bug was caught during development: `since = 0` instead of `*since = 0` cleared the local pointer and left the old
timestamp in the map, which would have inflated CPU time. It built without errors, which is why each metric is tested
against a process with known behaviour.

| Check | Observer | Expected |
| --- | --- | --- |
| Busy 0.5 s, asleep 0.5 s | `cpu_percent` 45-50 | 50 |
| Holding a 200 MB buffer | `rss_bytes` 220,049,408 | `ps`: 220,160,000 |
| `sleep(0.01)` in a loop | about 90 switches per sample | one per `sleep` call |

## Results

One run of each of the 18 combinations on a 4-CPU VM. The charts are drawn by `ebpf-observer/plot_results.py`.

### Which IPC mechanism makes the most syscalls?

![Total syscalls per run](ebpf-observer/report-artefacts/plots/totals.png)

It depends on how the program uses it, and the per-syscall breakdown shows exactly which calls. In `cpu-intensive`,
`net` makes 10000 `sendto` and 10001 `recvfrom`, one per value; `unix` sends in batches (10 `writev`/`readv`, 51-57 calls
in total); `shm` makes only the 43 calls of starting up. In `market-data`, the socket variants make exactly 100 `sendto`
and 101 `recvfrom` more than `shm`, which copies updates through memory.

### How long do the syscalls take?

![Share of syscalls by duration](ebpf-observer/report-artefacts/plots/durations.png)

`io-intensive` consumers have a large group of 1-10 ms calls. The `fsync` histogram shows what they are: 9998-10000 of
the 10001 `fsync` calls in each consumer took 1-10 ms.

### Computing or waiting?

![cpu-intensive over time](ebpf-observer/report-artefacts/plots/timeline-cpu-intensive.png)

`cpu-intensive` runs at 100% CPU with very few syscalls (except `net`). The `shm` consumer used about 100 s of CPU time.

![io-intensive over time](ebpf-observer/report-artefacts/plots/timeline-io-intensive.png)

`io-intensive` consumers peak at only 11-18% CPU and switch out about twice per message: they mostly wait for the disk.

### Who is each process waiting for?

`woken_by` records who wakes the observed process, and found two dependencies on its own:

- Every `io-intensive` consumer was woken about 10000 times, once per `fsync`, by `jbd2/sda2-8`: the ext4 journal thread
  that commits the data to disk.
- The `io-intensive shm` producer made 22046 `futex` calls and was woken 12114 times by the consumer. Over shared memory no
  syscall names the other process; only the wake-ups reveal it. In one second it spent 999 ms inside `futex`:

```json
{"cpu_percent":0.4,"context_switches":388,"syscall_count":773,"woken_by":[{"pid":45780,"name":"io-shm-consumer","via":"task","count":388}],"syscalls":[{"name":"futex","count":769,"time_ms":998.603},{"name":"write","count":3,"time_ms":0.008},{"name":"read","count":1,"time_ms":0.006}]}
```

(a shortened line from `report-artefacts/results/io-intensive-shm-producer.json`)

## End state

| Feature | State |
| --- | --- |
| Syscall count, errors, duration histogram (TODO 1-6) | done, tested; thread exit cleanup (TODO 4) has no dedicated test |
| `fsync` count and durations | done; x86-64 only, `fdatasync` not counted |
| CPU time and utilisation | done, tested |
| RSS | done, tested; approximate (per-CPU remainders ignored) |
| Context switches | done, tested |
| `run.sh` with paused start, results for all 18 combinations | done |
| Plots and summary table | done; needs `python3-matplotlib` |
| Per-syscall breakdown | done; counts add up exactly to `syscall_count` in all 18 runs |
| Who woke the process (`woken_by`) | done, tested; interrupt detection is x86 only |
| Runnable delay | reports on all runs; not yet checked against a known delay |
| Observer overhead (`measure_overhead.py`) | measured on stress tests: 2.4x the run time for syscalls; context switching +31% on one CPU, 3x across CPUs |
| Off-CPU time, migrations, page faults, I/O, block latency, thread events | not implemented |

Each output line looks like this:

```json
{"timestamp":1797081158,"pid":45770,"cpu_time_ms":22,"cpu_percent":0.4,"rss_bytes":1789952,"context_switches":388,"runnable_delay_ms":14.988,"runnable_delay_histogram":[171,191,26,0,0],"syscall_count":773,"syscall_errors":0,"fsync_count":0,"unmatched_exits":0,"start_failures":0,"syscall_duration_histogram":[385,2,5,381,0],"fsync_duration_histogram":[0,0,0,0,0],"woken_by":[{"pid":45780,"name":"io-shm-consumer","via":"task","count":388}],"syscalls":[{"nr":202,"name":"futex","count":769,"time_ms":998.603},{"nr":1,"name":"write","count":3,"time_ms":0.008},{"nr":0,"name":"read","count":1,"time_ms":0.006}],"syscalls_lost":0,"wakeups_lost":0}
```

### Known limits

- A thread already running when the observer attaches has its CPU time counted only from its next switch-in.
- RSS stays 0 until the process is first switched out.
- Some samples in `cpu-intensive shm` runs are up to 65 s apart instead of 1 s. The cause is unknown; per-sample values
  across such a gap look like spikes.
- The `cpu-intensive` variants do different amounts of work, so their totals are not directly comparable.
- The observer is expensive on kernel-heavy programs: about 0.2 us per syscall in `dd`, a pipe ping-pong took 31% longer on one
  CPU and 3x as long across CPUs (the mechanism was not established).

## Build and run

In the course VM, from `ebpf-observer/` (toolchain setup is in [its README](ebpf-observer/README.md#building-and-running)):

```console
bazel build //...
sudo ./bazel-bin/observer/observer <PID>    # observe any process
./run_all.sh                                # compile, run all 18 combinations, plot into results/plots/
./run.sh io-intensive shm consumer          # or one combination
./plot_results.py report-artefacts/results report-artefacts/plots   # redraw the report charts
```
