# eBPF Observer Report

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

Measured with `./run.sh io-intensive shm consumer` after merging (19 samples, saved as `results/io-intensive-shm-consumer-fsync.json`). One sample:

```json
{"timestamp":1797071905,"pid":31717,"syscall_count":1596,"syscall_errors":0,"fsync_count":429,"unmatched_exits":0,"start_failures":0,"syscall_duration_histogram":[633,523,11,429,0],"fsync_duration_histogram":[0,0,0,429,0]}
```

Over the whole run: 7505 `fsync` calls out of 23772 syscalls. Their histogram is `[0, 0, 1, 7504, 0]`, against `[1916, 11606, 2746, 7504, 0]` for all syscalls,
so `fsync` accounts for all 7504 calls in the 1-10 ms bucket.
The run has about 7500 of the 10000 messages, probably because the observer attached late (`sudo` waited for a password). The other result files were recorded without the two `fsync` fields.
The syscall number used (74) is for x86-64, and `fdatasync` is not counted.

## Runs

- Test process (Python loop: one failing `stat`, then `sleep(0.01)`), observer attached by PID:
  - The programs loaded and attached, and `start_failures` stayed 0.
  - 150-226 syscalls per line, half of them errors: one `stat` and one sleep per loop iteration.
  - The sleeps land in the `>=10ms` bucket, the `stat` calls almost all below 100 us.
  - `unmatched_exits` was 1 in the first line only: the syscall already in progress at attach.
  - Thread exit cleanup (TODO 4) is not exercised by this single-threaded test.

  ```json
  {"timestamp":1797065095,"pid":17728,"syscall_count":174,"syscall_errors":87,"unmatched_exits":0,"start_failures":0,"syscall_duration_histogram":[75,11,1,0,87]}
  ```
- All 18 `run.sh` combinations (2026-12-12, 4 CPUs), one run each. Totals over all samples of a run;
  columns after `errors` are the histogram buckets. `start_failures` was 0 everywhere.

| Workload, IPC, role | Samples | Syscalls | Errors | <10us | <100us | <1ms | <10ms | >=10ms |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| io-intensive shm consumer | 26 | 33300 | 0 | 4949 | 15554 | 2811 | 9986 | 0 |
| io-intensive shm producer | 26 | 25643 | 2 | 15423 | 47 | 281 | 9891 | 1 |
| io-intensive unix consumer | 27 | 30053 | 0 | 10260 | 9158 | 640 | 9986 | 9 |
| io-intensive unix producer | 25 | 9815 | 0 | 9745 | 16 | 8 | 0 | 46 |
| io-intensive net consumer | 26 | 30060 | 0 | 10659 | 9021 | 384 | 9995 | 1 |
| io-intensive net producer | 26 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| cpu-intensive shm consumer | 20 | 8 | 1 | 5 | 3 | 0 | 0 | 0 |
| cpu-intensive shm producer | 31 | 7 | 1 | 4 | 2 | 0 | 1 | 0 |
| cpu-intensive unix consumer | 18 | 15 | 1 | 5 | 10 | 0 | 0 | 0 |
| cpu-intensive unix producer | 5 | 15 | 0 | 4 | 10 | 0 | 1 | 0 |
| cpu-intensive net consumer | 5 | 9994 | 1 | 9930 | 63 | 1 | 0 | 0 |
| cpu-intensive net producer | 7 | 9982 | 0 | 9943 | 38 | 1 | 0 | 0 |
| market-data (all 6) | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |

### Limits of these runs

- The observer attaches after the workload has started, so the first syscalls are missing.
- `market-data` reads only 100 updates and has no data: most likely it finishes before the observer attaches.
  The same probably explains the zeros for `io-intensive net producer` (its sends fit in the socket buffer).
- The `cpu-intensive` variants are not the same amount of work: `shm` computes 50000 values with batch 5000,
  `unix` and `net` 10000 values with batch 3000.
- Some samples in `cpu-intensive` runs are up to 50 s apart instead of 1 s. Cause unknown; `io-intensive` runs were within 2 s.

## Analysis

The explanations come from the workload sources. The observer does not record syscall numbers, so they are not measured per syscall.

### 1. Which IPC mechanism makes the most system calls? Why?

It depends on how the program uses it:

- **`cpu-intensive`:** `net`, about 10000 per side, one `send`/`recv` per value.
  `unix` batches all values into one `writev`/`readv` (15 syscalls), and `shm` needs almost none (7-8).
- **`io-intensive`:** the `shm` consumer made the most (33300, against about 30000 for `unix` and `net`).
  All three consumers `write` and `fsync` once per message. The sockets add one `recv` per message;
  `shm` adds `futex` calls when the mutex or condition variable has to sleep or wake the other side.
- **`market-data`:** no data.

### 2. Why does the `shm` variant behave differently from the socket ones?

With sockets every transfer goes through the kernel, so it is at least one syscall on each side (per message or per batch).
With `shm` the data is copied through mapped memory and the kernel is involved only for synchronisation:

- `cpu-intensive` uses a mutex that is mostly uncontended and the consumer polls in a loop, so it uses CPU but makes almost no syscalls.
- `io-intensive` uses condition variables, so a side that has to wait sleeps in `futex`. The producer shows 9891 calls of 1-10 ms,
  consistent with waiting for the consumer's `fsync`.

### 3. How does the histogram change between `cpu-intensive` and `io-intensive`?

- **`cpu-intensive`:** the time is spent computing in user space. There are few syscalls (except `net`) and almost all are below 100 us.
- **`io-intensive`:** many syscalls, in two groups: short ones below 100 us, and about 10000 per consumer in the 1-10 ms bucket,
  matching one `fsync` per message. The `unix` producer also has 46 calls of 10 ms or more, probably `send` blocking on a full buffer.
