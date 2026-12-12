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
   (CPU time), how much memory does it hold (RSS), how often does it give up the CPU (context switches), who wakes it,
   how long is it off a CPU and why, what does it read and write, and what does the disk do meanwhile.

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

### 5. Who wakes it, which calls, and how long it waits

- **`woken_by`:** `sched_waking` runs in the context of whoever wakes the thread, so the current task is the waker.
  Wake-ups from a hardware interrupt are labelled `interrupt` instead of blaming whatever process was running.
- **Per-syscall breakdown:** count and total time per syscall number; names come from the system headers at build time.
- **Runnable delay:** from becoming ready to running.

### 6. Off-CPU time, migrations, page faults, I/O and thread events

Planned in one pass, then implemented and reviewed against the plan. Each new metric reuses the existing pattern:

- **Off-CPU time:** from switch-out to switch-in, split by whether the thread was still runnable or blocked.
- **CPU migrations:** `sched_migrate_task`.
- **Page faults:** timed around `handle_mm_fault`.
- **I/O:** bytes and calls from the read/write syscalls, per file, socket or pipe.
- **Block I/O:** each disk request from issue to completion.
- **Thread events:** sent through a ring buffer, so they print as they happen.

The review caught one leak: a thread's last switch-out comes after its exit cleanup, so every exited thread left an entry
in the off-CPU map. The switch-out of a dead thread is now skipped.

A test process with known behaviour (64 MiB of new memory, 1 MiB written and read per loop) matched the kernel's own
counters exactly per loop: 16386 page faults, 1 MiB read and written, 2 reads and 1 write, and the one migration.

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

`io-intensive` consumers have a large group of 1-10 ms calls. The `fsync` histogram shows what they are: 9975-9986 of
the 10001 `fsync` calls in each consumer took 1-10 ms. Block I/O tracing shows what the disk does meanwhile: about 5 disk
requests per `fsync`, only one of them issued by the consumer itself, the others by the ext4 journal thread.

### Computing or waiting?

![cpu-intensive over time](ebpf-observer/report-artefacts/plots/timeline-cpu-intensive.png)

`cpu-intensive` runs at 100% CPU with very few syscalls (except `net`). The `shm` consumer spent only 0.08 s off a CPU
in the whole run: it polls shared memory instead of sleeping.

![io-intensive over time](ebpf-observer/report-artefacts/plots/timeline-io-intensive.png)

`io-intensive` consumers peak at only 12-19% CPU and switch out about twice per message. Off-CPU time splits the waiting:
about 38 s blocked against 0.1 s waiting for a CPU, so they wait for the disk, not for the processor.

### Who is each process waiting for?

`woken_by` records who wakes the observed process, and found two dependencies on its own:

- Every `io-intensive` consumer was woken about 10000 times, once per `fsync`, by `jbd2/sda2-8`: the ext4 journal thread
  that commits the data to disk.
- The `io-intensive shm` producer made 22631 `futex` calls and was woken 12711 times by the consumer. Over shared memory no
  syscall names the other process; only the wake-ups reveal it. In one second it was blocked for all of it, inside `futex`
  (calls are counted when they end, so one that began in the previous second pushes the total past 1000 ms):

```json
{"cpu_percent":0.7,"context_switches":264,"off_cpu_blocked_ms":1077.448,"syscall_count":526,"woken_by":[{"pid":61706,"name":"io-shm-consumer","via":"task","count":264}],"syscalls":[{"name":"read","count":1,"time_ms":0.009},{"name":"futex","count":524,"time_ms":1081.501},{"name":"write","count":1,"time_ms":0.004}]}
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
| Runnable delay | done; distribution close to `runqlat` (one run, checked by hand) |
| Observer overhead (`measure_overhead.py`) | measured on stress tests: 2.4x the run time for syscalls; context switching +31% on one CPU, 3x across CPUs; no large slowdown seen on `io-intensive` |
| Page faults, CPU migrations, bytes read and written | done, tested: match the kernel's own counters |
| I/O per file, socket or pipe (`io_by_resource`) | done, tested; read/write syscalls only (not `mmap`, `sendfile`) |
| Thread start and exit events | done, tested |
| Off-CPU time (blocked or runnable) | done; within 0.1% of `offcputime`; counted when the wait ends |
| Cross-check with standard tools (`compare_tools.sh`) | context switches, migrations, page faults match `perf stat` within 1-2 events; syscall counts match `strace -c` exactly; block requests within 1% of `biolatency`, runnable delay distribution close to `runqlat` (both the `libbpf-tools` versions, checked by hand) |
| Block I/O latency | done; within 1% of `biolatency` (one run, checked by hand); device-wide, plus requests the process issued itself |

Each output line looks like this (a real line from `io-intensive shm producer`; thread start and exit events are separate
lines with an `"event"` field):

```json
{"timestamp":1797083508,"pid":61694,"cpu_time_ms":208,"cpu_percent":0.7,"rss_bytes":1789952,"context_switches":264,"runnable_delay_ms":8.952,"runnable_delay_histogram":[187,49,28,0,0],"off_cpu_ms":1077.448,"off_cpu_runnable_ms":0.000,"off_cpu_blocked_ms":1077.448,"off_cpu_histogram":[0,0,4,260,0],"cpu_migrations":1,"page_faults":0,"minor_page_faults":0,"major_page_faults":0,"page_fault_duration_histogram":[0,0,0,0,0],"read_bytes":4096,"write_bytes":4096,"read_operations":1,"write_operations":1,"io_errors":0,"io_duration_histogram":[2,0,0,0,0],"block_io_requests":1297,"block_io_requests_target":0,"block_io_latency_histogram":[0,0,1230,67,0],"syscall_count":526,"syscall_errors":0,"fsync_count":0,"unmatched_exits":0,"start_failures":0,"syscall_duration_histogram":[260,1,5,260,0],"fsync_duration_histogram":[0,0,0,0,0],"woken_by":[{"pid":61706,"name":"io-shm-consumer","via":"task","count":264}],"syscalls":[{"nr":0,"name":"read","count":1,"time_ms":0.009},{"nr":202,"name":"futex","count":524,"time_ms":1081.501},{"nr":1,"name":"write","count":1,"time_ms":0.004}],"io_by_resource":[{"fd":1,"kind":"other","ino":5,"name":"","read_bytes":0,"write_bytes":4096,"read_operations":0,"write_operations":1,"errors":0},{"fd":4,"kind":"file","ino":3295111,"name":"updates__10k.txt","read_bytes":4096,"write_bytes":0,"read_operations":1,"write_operations":0,"errors":0}],"io_resources_lost":0,"events_lost":0,"syscalls_lost":0,"wakeups_lost":0}
```

### Known limits

- A thread already running when the observer attaches has its CPU time counted only from its next switch-in.
- RSS stays 0 until the process is first switched out.
- Some samples in `cpu-intensive shm` runs are up to 138 s apart instead of 1 s. The observer keeps fixed deadlines, so
  this means it did not run at all; most likely the whole VM was paused by the host. A thread on a CPU during the pause
  is credited with the paused time as CPU time.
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
