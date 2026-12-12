#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "observer.h"

#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL
/* Numărul syscall-ului fsync pe Linux x86-64. */
#define X86_64_NR_FSYNC 74

char LICENSE[] SEC("license") = "Dual BSD/GPL";

const volatile __u32 target_tgid;

/* Syscall entry time per thread */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u64);   /* pid_tgid */
	__type(value, __u64); /* entry time, ns */
} syscall_start SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct syscall_stats);
} stats SEC(".maps");

static __always_inline bool is_target(__u64 pid_tgid)
{
	return (pid_tgid >> 32) == target_tgid;
}

static __always_inline struct syscall_stats *this_cpu_stats(void)
{
	__u32 zero = 0;

	return bpf_map_lookup_elem(&stats, &zero);
}

/* TODO 1: map a syscall duration to its histogram bucket (0-4). */
static __always_inline __u32 duration_bucket(__u64 ns)
{
	/* Return the first bucket whose upper limit is above ns. */
	if (ns < 10 * NSEC_PER_USEC)
		return 0;
	if (ns < 100 * NSEC_PER_USEC)
		return 1;
	if (ns < NSEC_PER_MSEC)
		return 2;
	if (ns < 10 * NSEC_PER_MSEC)
		return 3;
	return 4;
}

/* TODO 2: on syscall entry, save the start time of the target's thread. */
SEC("tracepoint/raw_syscalls/sys_enter")
int on_sys_enter(void *ctx)
{
	// id = (current_task->tgid << 32) | current_task->pid
	__u64 id = bpf_get_current_pid_tgid();
	struct syscall_stats *s;
	__u64 now;

	// check if process is observed one
	if (!is_target(id))
		return 0;

	/* Keyed by thread, so concurrent syscalls don't overwrite each other. */

	// current time since boot
	now = bpf_ktime_get_ns();
	// write time into bpf_map and check for failure
	if (bpf_map_update_elem(&syscall_start, &id, &now, BPF_ANY)) {
		// syscall_stats for current cpu
		s = this_cpu_stats();
		if (s)
			// count failed saves
			s->start_failures++;
	}
	return 0;
}

/* Per syscall number. User space empties it every interval. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, MAX_SYSCALLS);
	__type(key, __u32);
	__type(value, struct syscall_totals);
} syscalls SEC(".maps");

/* Calls that did not fit in the map. */
__u64 syscalls_lost;

static __always_inline void count_syscall(__u32 nr, __u64 ns)
{
	struct syscall_totals zero = {};
	struct syscall_totals *info;

	info = bpf_map_lookup_elem(&syscalls, &nr);
	if (!info) {
		/* NOEXIST: another CPU may insert it first, then we use theirs. */
		bpf_map_update_elem(&syscalls, &nr, &zero, BPF_NOEXIST);
		info = bpf_map_lookup_elem(&syscalls, &nr);
	}
	if (!info) {
		__sync_fetch_and_add(&syscalls_lost, 1);
		return;
	}
	__sync_fetch_and_add(&info->count, 1);
	__sync_fetch_and_add(&info->total_ns, ns);
}

/* TODO 3: on syscall exit, count the duration in the histogram and count errors. */
SEC("tracepoint/raw_syscalls/sys_exit")
int on_sys_exit(struct trace_event_raw_sys_exit *ctx)
{
	// id = (current_task->tgid << 32) | current_task->pid
	__u64 id = bpf_get_current_pid_tgid();
	struct syscall_stats *s;
	__u64 *start;
	__u64 duration;
	__u32 bucket;

	// check if process is observed one
	if (!is_target(id))
		return 0;
	s = this_cpu_stats();
	if (!s)
		return 0;

	/* No entry: the syscall began before attach, or saving it failed. */

	// syscall start time
	start = bpf_map_lookup_elem(&syscall_start, &id);
	if (!start) {
		s->unmatched_exits++;
		return 0;
	}

	// get corresponding duration bucket for elapsed time, reused for both histograms
	duration = bpf_ktime_get_ns() - *start;
	bucket = duration_bucket(duration);
	s->duration_hist[bucket]++;
	count_syscall(ctx->id, duration);

	/* Track completed fsync calls separately. */
	if (ctx->id == X86_64_NR_FSYNC) {
		s->fsync_count++;
		s->fsync_duration_hist[bucket]++;
	}

	// count syscalls that returned a negative value
	if (ctx->ret < 0)
		s->errors++;

	// remove syscall on finish
	bpf_map_delete_elem(&syscall_start, &id);
	return 0;
}

/* Since when each target thread has been waiting for a CPU. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u32);   /* thread ID */
	__type(value, __u64); /* ns */
} runnable_since SEC(".maps");

/* TODO 4: when a target thread exits, drop its saved start time. */
SEC("tracepoint/sched/sched_process_exit")
int on_thread_exit(void *ctx)
{
	__u64 id = bpf_get_current_pid_tgid();

	__u32 tid = (__u32)id;

	/* exit() never returns, so its saved entry would stay in the map. */
	if (is_target(id)) {
		bpf_map_delete_elem(&syscall_start, &id);
		/* A thread can exit while it waits for a CPU. */
		bpf_map_delete_elem(&runnable_since, &tid);
	}
	return 0;
}

/* When the target thread now on this CPU was switched in; 0 if none is. */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, __u64);
} running_since SEC(".maps");

/* Resident pages of the target, as of its last switch-out. */
__u64 rss_pages;

static __always_inline void start_waiting(__u32 tid, __u64 now)
{
	/* If the map is full, this wait is simply not measured. */
	bpf_map_update_elem(&runnable_since, &tid, &now, BPF_ANY);
}

SEC("tp_btf/sched_wakeup")
int BPF_PROG(on_sched_wakeup, struct task_struct *p)
{
	if (p->tgid == target_tgid)
		start_waiting(p->pid, bpf_ktime_get_ns());
	return 0;
}

/* A new thread's first wait for a CPU. */
SEC("tp_btf/sched_wakeup_new")
int BPF_PROG(on_sched_wakeup_new, struct task_struct *p)
{
	if (p->tgid == target_tgid)
		start_waiting(p->pid, bpf_ktime_get_ns());
	return 0;
}

/* CPU time and RSS. tp_btf gives the next task, so its process is known. */
SEC("tp_btf/sched_switch")
int BPF_PROG(on_sched_switch, bool preempt, struct task_struct *prev,
	     struct task_struct *next)
{
	__u64 now = bpf_ktime_get_ns();
	struct syscall_stats *s = this_cpu_stats();
	struct mm_struct *mm;
	__u32 zero = 0;
	__u64 *since;
	__u64 *ready;
	__u64 wait;
	__u32 tid;
	__s64 pages;

	since = bpf_map_lookup_elem(&running_since, &zero);
	if (!s || !since)
		return 0;

	/* shortcut: a thread already running at attach counts from its next switch-in. */
	if (*since)
		s->cpu_time_ns += now - *since;
	if (next->tgid == target_tgid) {
		*since = now;
	} else {
		*since = 0;
	}

	/* The incoming thread stops waiting. */
	if (next->tgid == target_tgid) {
		tid = next->pid;
		ready = bpf_map_lookup_elem(&runnable_since, &tid);
		if (ready) {
			wait = now - *ready;
			s->runnable_delay_ns += wait;
			s->runnable_delay_hist[duration_bucket(wait)]++;
			bpf_map_delete_elem(&runnable_since, &tid);
		}
	}

	if (prev->tgid != target_tgid)
		return 0;
	/* Counted before the mm check, so a thread's final switch is included. */
	s->context_switches++;
	/* Preempted or still runnable: it waits again. Otherwise it sleeps. */
	tid = prev->pid;
	if (preempt || !prev->__state)
		start_waiting(tid, now);
	else
		bpf_map_delete_elem(&runnable_since, &tid);
	/* An exiting thread has no mm: keep the last value. */
	mm = prev->mm;
	if (!mm)
		return 0;
	/* shortcut: ignores the per-CPU remainders, so it can be off by some pages. */
	pages = mm->rss_stat[MM_FILEPAGES].count +
		mm->rss_stat[MM_ANONPAGES].count +
		mm->rss_stat[MM_SHMEMPAGES].count;
	rss_pages = pages > 0 ? pages : 0;
	return 0;
}

/* Wake-ups of target threads, counted per waker. User space empties it. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, MAX_WAKERS);
	__type(key, struct waker_key);
	__type(value, __u64);
} wakers SEC(".maps");

/* Wake-ups that did not fit in the map. */
__u64 wakeups_lost;

/* x86 only; __weak lets the observer still load where the symbol is missing. */
extern const int __preempt_count __ksym __weak;

#define PREEMPT_HARDIRQ_NMI 0x00ff0000 /* inside a hardware interrupt or NMI */
#define PREEMPT_SOFTIRQ 0x00000100     /* serving a softirq */

/* Runs in the waker's context: "current" is whoever wakes p. */
SEC("tp_btf/sched_waking")
int BPF_PROG(on_sched_waking, struct task_struct *p)
{
	struct task_struct *waker;
	struct waker_key key;
	__u64 one = 1;
	__u64 *count;
	int preempt = 0;

	if (p->tgid != target_tgid)
		return 0;

	/* The key is compared byte by byte, so every byte must be set. */
	__builtin_memset(&key, 0, sizeof(key));
	waker = bpf_get_current_task_btf();
	if (&__preempt_count)
		preempt = *(int *)bpf_this_cpu_ptr(&__preempt_count);

	/* A softirq on the idle task (tgid 0) has no process behind it. */
	if ((preempt & PREEMPT_HARDIRQ_NMI) || !waker->tgid) {
		key.via = VIA_INTERRUPT;
	} else {
		key.via = preempt & PREEMPT_SOFTIRQ ? VIA_SOFTIRQ : VIA_TASK;
		key.tgid = waker->tgid;
		bpf_probe_read_kernel_str(key.name, sizeof(key.name),
					  waker->group_leader->comm);
	}

	count = bpf_map_lookup_elem(&wakers, &key);
	if (!count) {
		if (!bpf_map_update_elem(&wakers, &key, &one, BPF_NOEXIST))
			return 0;
		/* Another CPU may have just inserted it. */
		count = bpf_map_lookup_elem(&wakers, &key);
	}
	if (count)
		__sync_fetch_and_add(count, 1);
	else
		__sync_fetch_and_add(&wakeups_lost, 1);
	return 0;
}
