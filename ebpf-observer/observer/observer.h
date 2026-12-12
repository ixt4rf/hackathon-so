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
	/* Time off a CPU, in total and split by why: runnable or blocked. */
	__u64 off_cpu_ns;
	__u64 off_cpu_runnable_ns;
	__u64 off_cpu_blocked_ns;
	__u64 off_cpu_hist[SYSCALL_HIST_BUCKETS];
	__u64 cpu_migrations;
	/* Handled page faults; page_faults = minor + major. */
	__u64 page_faults;
	__u64 major_page_faults;
	__u64 page_fault_hist[SYSCALL_HIST_BUCKETS];
	/* Completed I/O syscalls on file descriptors. */
	__u64 read_bytes;
	__u64 write_bytes;
	__u64 read_ops;
	__u64 write_ops;
	__u64 io_errors;
	__u64 io_hist[SYSCALL_HIST_BUCKETS];
	/* Block requests completed on the device, any process. */
	__u64 block_requests;
	/* Those issued from the target's own context. */
	__u64 block_requests_target;
	__u64 block_hist[SYSCALL_HIST_BUCKETS];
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

#define MAX_IO_RESOURCES 256
#define IO_NAME_LEN 32

enum io_kind {
	IO_OTHER,
	IO_FILE,
	IO_SOCKET,
	IO_PIPE,
};

struct io_key {
	__u64 ino;
	__u32 fd;
	__u32 kind;
};

struct io_totals {
	__u64 read_bytes;
	__u64 write_bytes;
	__u64 read_ops;
	__u64 write_ops;
	__u64 errors;
	char name[IO_NAME_LEN];
};

enum thread_event_type {
	THREAD_START,
	THREAD_EXIT,
};

struct thread_event {
	__u64 ts;
	__u32 tid;
	__u32 type;
	char comm[16];
};

#endif /* OBSERVER_H */
