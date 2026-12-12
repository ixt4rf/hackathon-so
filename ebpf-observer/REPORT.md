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
- `./run.sh cpu-intensive shm consumer` (before the TODOs were filled in):
  - All sampled counters were 0, as expected from the stubs. Not usable for the analysis.
  - The consumer processed about 320 of 50000 values per second.
  - Some samples were 13-20 s apart instead of 1 s. Cause unknown, to be checked on the next run.

## Analysis

To be filled in from real runs:

1. Which IPC mechanism makes the most system calls? Why?
2. Why does the `shm` variant behave differently from the socket ones?
3. How does the histogram change between `cpu-intensive` and `io-intensive`?
