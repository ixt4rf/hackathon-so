#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "observer.h"

#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL
/* Numărul syscall-ului fsync pe Linux x86-64. */
#define X86_64_NR_FSYNC 74

/* st_mode file types, which vmlinux.h does not have. */
/* Task state of an exited thread, from linux/sched.h. */
#define TASK_DEAD 0x80

#define S_IFMT 0170000
#define S_IFSOCK 0140000
#define S_IFREG 0100000
#define S_IFIFO 0010000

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

/* Descriptor of each target thread's I/O syscall in progress. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u32);   /* thread ID */
	__type(value, __u32); /* fd */
} io_fd SEC(".maps");

/* Bytes and operations per descriptor. User space empties it every interval. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, MAX_IO_RESOURCES);
	__type(key, struct io_key);
	__type(value, struct io_totals);
} io_resources SEC(".maps");

/* Resources that did not fit in the map. */
__u64 io_resources_lost;

/* 1 for a read, 2 for a write, 0 otherwise. x86-64 numbers only, like fsync. */
static __always_inline int io_direction(__u32 nr)
{
	switch (nr) {
	case 0: case 17: case 19: case 45: case 47: case 295: case 327:
		return 1; /* read pread64 readv recvfrom recvmsg preadv preadv2 */
	case 1: case 18: case 20: case 44: case 46: case 296: case 328:
		return 2; /* write pwrite64 writev sendto sendmsg pwritev pwritev2 */
	}
	return 0;
}

/* Identify what fd refers to in the current task; leaves key->ino 0 and kind IO_OTHER on failure. */
static __always_inline void resolve_fd(__u32 fd, struct io_key *key,
				       char *name)
{
	struct task_struct *task = bpf_get_current_task_btf();
	struct file **fds, *file = NULL;
	struct fdtable *fdt;
	struct dentry *dentry;
	struct inode *inode;
	const unsigned char *str;
	__u16 type;

	key->fd = fd;
	fdt = BPF_CORE_READ(task, files, fdt);
	if (!fdt || fd >= BPF_CORE_READ(fdt, max_fds))
		return;
	fds = BPF_CORE_READ(fdt, fd);
	if (!fds || bpf_probe_read_kernel(&file, sizeof(file), &fds[fd]) || !file)
		return;
	inode = BPF_CORE_READ(file, f_inode);
	if (!inode)
		return;
	key->ino = BPF_CORE_READ(inode, i_ino);
	type = BPF_CORE_READ(inode, i_mode) & S_IFMT;
	if (type == S_IFSOCK) {
		key->kind = IO_SOCKET;
	} else if (type == S_IFIFO) {
		key->kind = IO_PIPE;
	} else if (type == S_IFREG) {
		key->kind = IO_FILE;
		dentry = BPF_CORE_READ(file, f_path.dentry);
		if (!dentry)
			return;
		str = BPF_CORE_READ(dentry, d_name.name);
		bpf_probe_read_kernel_str(name, IO_NAME_LEN, str);
	}
}

static __always_inline void count_io(__u32 nr, long ret, __u32 fd)
{
	struct io_totals zero = {};
	struct io_totals *info;
	struct io_key key = {};

	resolve_fd(fd, &key, zero.name);
	info = bpf_map_lookup_elem(&io_resources, &key);
	if (!info) {
		/* NOEXIST: another CPU may insert it first, then we use theirs. */
		bpf_map_update_elem(&io_resources, &key, &zero, BPF_NOEXIST);
		info = bpf_map_lookup_elem(&io_resources, &key);
	}
	if (!info) {
		__sync_fetch_and_add(&io_resources_lost, 1);
		return;
	}
	if (ret < 0) {
		__sync_fetch_and_add(&info->errors, 1);
	} else if (io_direction(nr) == 1) {
		__sync_fetch_and_add(&info->read_bytes, ret);
		__sync_fetch_and_add(&info->read_ops, 1);
	} else {
		__sync_fetch_and_add(&info->write_bytes, ret);
		__sync_fetch_and_add(&info->write_ops, 1);
	}
}

/* TODO 2: on syscall entry, save the start time of the target's thread. */
SEC("tracepoint/raw_syscalls/sys_enter")
int on_sys_enter(struct trace_event_raw_sys_enter *ctx)
{
	// id = (current_task->tgid << 32) | current_task->pid
	__u64 id = bpf_get_current_pid_tgid();
	struct syscall_stats *s;
	__u32 tid = (__u32)id;
	__u32 fd;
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
	/* Remember the descriptor: it is read again at exit to name the resource. */
	if (io_direction(ctx->id)) {
		fd = ctx->args[0];
		bpf_map_update_elem(&io_fd, &tid, &fd, BPF_ANY);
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
	__u32 tid = (__u32)id;
	__u32 *fdp;
	__u32 fd;
	__u64 *start;
	__u64 duration;
	__u32 bucket;
	int dir;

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

	dir = io_direction(ctx->id);
	if (dir) {
		fdp = bpf_map_lookup_elem(&io_fd, &tid);
		if (fdp) {
			fd = *fdp;
			bpf_map_delete_elem(&io_fd, &tid);
			count_io(ctx->id, ctx->ret, fd);
			s->io_hist[bucket]++;
			if (ctx->ret < 0) {
				s->io_errors++;
			} else if (dir == 1) {
				s->read_bytes += ctx->ret;
				s->read_ops++;
			} else {
				s->write_bytes += ctx->ret;
				s->write_ops++;
			}
		}
	}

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

/* When and how each target thread left its CPU. */
struct off_cpu {
	__u64 ts;
	__u32 runnable;
};

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u32);   /* thread ID */
	__type(value, struct off_cpu);
} off_since SEC(".maps");

/* Thread start and exit, for user space to print. */
struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 256 * 1024);
} events SEC(".maps");

/* Events that did not fit in the buffer. */
__u64 events_lost;

static __always_inline void send_event(__u32 type, __u32 tid, const char *comm,
				       bool kernel_comm)
{
	struct thread_event *e = bpf_ringbuf_reserve(&events, sizeof(*e), 0);

	if (!e) {
		__sync_fetch_and_add(&events_lost, 1);
		return;
	}
	e->ts = bpf_ktime_get_ns();
	e->tid = tid;
	e->type = type;
	if (kernel_comm)
		bpf_probe_read_kernel_str(e->comm, sizeof(e->comm), comm);
	else
		bpf_get_current_comm(e->comm, sizeof(e->comm));
	bpf_ringbuf_submit(e, 0);
}

/* Start of each target thread's page fault in progress. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u32);   /* thread ID */
	__type(value, __u64); /* ns */
} fault_start SEC(".maps");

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
		bpf_map_delete_elem(&off_since, &tid);
		bpf_map_delete_elem(&fault_start, &tid);
		bpf_map_delete_elem(&io_fd, &tid);
		send_event(THREAD_EXIT, tid, NULL, false);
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
	     struct task_struct *next, unsigned int prev_state)
{
	__u64 now = bpf_ktime_get_ns();
	struct syscall_stats *s = this_cpu_stats();
	struct mm_struct *mm;
	__u32 zero = 0;
	__u64 *since;
	__u64 *ready;
	__u64 wait;
	struct off_cpu off;
	struct off_cpu *gone;
	bool still_runnable;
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
		gone = bpf_map_lookup_elem(&off_since, &tid);
		if (gone) {
			wait = now - gone->ts;
			s->off_cpu_ns += wait;
			if (gone->runnable)
				s->off_cpu_runnable_ns += wait;
			else
				s->off_cpu_blocked_ns += wait;
			s->off_cpu_hist[duration_bucket(wait)]++;
			bpf_map_delete_elem(&off_since, &tid);
		}
	}

	if (prev->tgid != target_tgid)
		return 0;
	/* Counted before the mm check, so a thread's final switch is included. */
	s->context_switches++;
	/* Preempted or still runnable: it waits again. Otherwise it sleeps. */
	tid = prev->pid;
	still_runnable = preempt || !prev_state;
	off.ts = now;
	off.runnable = still_runnable;
	/* Skip the final switch of an exited thread: it never returns. If the map is full, this absence is not measured. */
	if (!(prev_state & TASK_DEAD))
		bpf_map_update_elem(&off_since, &tid, &off, BPF_ANY);
	if (still_runnable)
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

SEC("tp_btf/sched_migrate_task")
int BPF_PROG(on_migrate, struct task_struct *p, int dest_cpu)
{
	struct syscall_stats *s;

	if (p->tgid != target_tgid)
		return 0;
	s = this_cpu_stats();
	if (s)
		s->cpu_migrations++;
	return 0;
}

SEC("fentry/handle_mm_fault")
int BPF_PROG(on_fault_enter, struct vm_area_struct *vma, unsigned long address,
	     unsigned int flags, struct pt_regs *regs)
{
	__u64 id = bpf_get_current_pid_tgid();
	__u32 tid = (__u32)id;
	__u64 now;

	if (!is_target(id))
		return 0;
	now = bpf_ktime_get_ns();
	bpf_map_update_elem(&fault_start, &tid, &now, BPF_ANY);
	return 0;
}

/* Retried or failed faults are not counted, like the kernel's minflt/majflt. */
#define FAULT_NOT_COUNTED (VM_FAULT_RETRY | VM_FAULT_OOM | VM_FAULT_SIGBUS | \
			   VM_FAULT_SIGSEGV | VM_FAULT_HWPOISON | \
			   VM_FAULT_HWPOISON_LARGE | VM_FAULT_FALLBACK)

SEC("fexit/handle_mm_fault")
int BPF_PROG(on_fault_exit, struct vm_area_struct *vma, unsigned long address,
	     unsigned int flags, struct pt_regs *regs, vm_fault_t ret)
{
	__u64 id = bpf_get_current_pid_tgid();
	__u32 tid = (__u32)id;
	struct syscall_stats *s;
	__u64 *start;
	__u64 d;

	if (!is_target(id))
		return 0;
	start = bpf_map_lookup_elem(&fault_start, &tid);
	if (!start)
		return 0;
	d = bpf_ktime_get_ns() - *start;
	bpf_map_delete_elem(&fault_start, &tid);
	if (ret & FAULT_NOT_COUNTED)
		return 0;
	s = this_cpu_stats();
	if (!s)
		return 0;
	s->page_faults++;
	if (ret & VM_FAULT_MAJOR)
		s->major_page_faults++;
	s->page_fault_hist[duration_bucket(d)]++;
	return 0;
}

/* Block requests in flight, by request pointer. */
struct block_entry {
	__u64 ts;
	__u32 target;
};

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u64);
	__type(value, struct block_entry);
} block_start SEC(".maps");

/*
 * Block I/O is mostly issued by kernel threads (jbd2, writeback), so the
 * target-attributed count is a lower bound.
 */
SEC("tp_btf/block_rq_issue")
int BPF_PROG(on_block_issue, struct request *rq)
{
	struct block_entry e = {
		.ts = bpf_ktime_get_ns(),
		.target = is_target(bpf_get_current_pid_tgid()),
	};
	__u64 key = (__u64)rq;

	/* ANY: a reissued request overwrites its old entry. */
	bpf_map_update_elem(&block_start, &key, &e, BPF_ANY);
	return 0;
}

SEC("tp_btf/block_rq_requeue")
int BPF_PROG(on_block_requeue, struct request *rq)
{
	__u64 key = (__u64)rq;

	bpf_map_delete_elem(&block_start, &key);
	return 0;
}

/* Often runs in interrupt context of an unrelated task: no pid filter. */
SEC("tp_btf/block_rq_complete")
int BPF_PROG(on_block_complete, struct request *rq, blk_status_t error,
	     unsigned int nr_bytes)
{
	__u64 key = (__u64)rq;
	struct block_entry *e;
	struct syscall_stats *s;

	e = bpf_map_lookup_elem(&block_start, &key);
	if (!e)
		return 0;
	s = this_cpu_stats();
	if (s) {
		s->block_requests++;
		s->block_hist[duration_bucket(bpf_ktime_get_ns() - e->ts)]++;
		if (e->target)
			s->block_requests_target++;
	}
	bpf_map_delete_elem(&block_start, &key);
	return 0;
}

/* A forked child with the target's tgid is a new thread; a new process is not reported. */
SEC("tp_btf/sched_process_fork")
int BPF_PROG(on_fork, struct task_struct *parent, struct task_struct *child)
{
	if (child->tgid == target_tgid)
		send_event(THREAD_START, child->pid, child->comm, true);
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
