# eBPF Observer Report

## Progress

| TODO | File | Task | Status |
| ---- | ---- | ---- | ------ |
| 1 | `observer/observer.bpf.c` | duration to histogram bucket | done, builds |
| 2 | `observer/observer.bpf.c` | save timestamp on syscall entry | done, builds |
| 3 | `observer/observer.bpf.c` | duration, histogram, errors on exit | done, builds |
| 4 | `observer/observer.bpf.c` | clean up on thread exit | done, builds |
| 5 | `observer/main.c` | difference between two samples | open |
| 6 | `observer/main.c` | read and sum the per-CPU map | open |

## Implementation

- **TODO 1:** `duration_bucket()` returns 0-4 for `<10us`, `<100us`, `<1ms`, `<10ms`, `>=10ms`.
  A value exactly on a limit goes into the next bucket. Compiled, not yet loaded into the kernel.
- **TODO 2:** `on_sys_enter` stores the entry time in `syscall_start`, keyed by `pid_tgid`, for the target process only.
  A failed map update increments `start_failures`. Compiled, not yet loaded into the kernel.
- **TODO 3:** `on_sys_exit` computes the duration from the saved entry time, increments the histogram bucket and, for a negative return value, `errors`,
  then deletes the entry. An exit with no saved entry counts as `unmatched_exits`. Compiled, not yet loaded into the kernel.
- **TODO 4:** `on_thread_exit` deletes the exiting thread's `syscall_start` entry, since `exit` never reaches `sys_exit`.
  Compiled, not yet loaded into the kernel.
- Brief comments are added only to code written for this solution, not to the provided support code.

## Runs

- `./run.sh cpu-intensive shm consumer` (before the TODOs were filled in):
  - All sampled counters were 0, as expected from the stubs. Not usable for the analysis.
  - The consumer processed about 320 of 50000 values per second.
  - Some samples were 13-20 s apart instead of 1 s. Cause unknown, to be checked on the next run.

## Analysis

To be filled in from real runs:

1. Which IPC mechanism makes the most system calls? Why?
2. Why does the `shm` variant behave differently from the socket ones?
3. How does the histogram change between `cpu-intensive` and `io-intensive`?
