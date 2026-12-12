/* Types shared by observer.bpf.c and main.c. */
#ifndef OBSERVER_H
#define OBSERVER_H

/* <10us, <100us, <1ms, <10ms, >=10ms */
#define SYSCALL_HIST_BUCKETS 5

struct syscall_stats {
	/* Completed syscalls, bucketed by duration. */
	__u64 duration_hist[SYSCALL_HIST_BUCKETS];
	/* Negative return values. */
	__u64 errors;
	//Number of completed fsync calls:
	 __u64 fsync_count; 
	/* Completed fsync calls by duration bucket. */
	__u64 fsync_duration_hist[SYSCALL_HIST_BUCKETS];
	/* Exits without a recorded entry. */
	__u64 unmatched_exits;
	/* Entry timestamps that could not be stored. */
	__u64 start_failures;
	/* Time target threads spent on a CPU, up to their last switch-out. */
	__u64 cpu_time_ns;
	/* Times a target thread was switched off a CPU. */
	__u64 context_switches;
	/* Time target threads were ready to run but waiting for a CPU. */
	__u64 runnable_delay_ns;
	__u64 runnable_delay_hist[SYSCALL_HIST_BUCKETS];
};

#define MAX_WAKERS 256
#define WAKER_NAME_LEN 16

/* In what context the wake-up happened. */
enum waker_via {
	VIA_TASK,      /* a running process woke the thread */
	VIA_SOFTIRQ,   /* in a softirq on top of a process, which may be unrelated */
	VIA_INTERRUPT, /* timer, disk, ...: no process is to blame */
};

struct waker_key {
	__u32 tgid; /* 0 for VIA_INTERRUPT */
	__u32 via;
	char name[WAKER_NAME_LEN];
};

#define MAX_SYSCALLS 512

struct syscall_totals {
	__u64 count;
	__u64 total_ns;
};

#endif /* OBSERVER_H */
