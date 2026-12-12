#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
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

// todo 1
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

//todo 2
SEC("tracepoint/raw_syscalls/sys_enter")
int on_sys_enter(void *ctx)
{
	__u64 id = bpf_get_current_pid_tgid();
	struct syscall_stats *s;
	__u64 now;

	if (!is_target(id))
		return 0;

	/* Keyed by thread, so concurrent syscalls don't overwrite each other. */
	now = bpf_ktime_get_ns();
	if (bpf_map_update_elem(&syscall_start, &id, &now, BPF_ANY)) {
		s = this_cpu_stats();
		if (s)
			s->start_failures++;
	}
	return 0;
}

//todo 3
SEC("tracepoint/raw_syscalls/sys_exit")
int on_sys_exit(struct trace_event_raw_sys_exit *ctx)
{
	__u64 id = bpf_get_current_pid_tgid();
	struct syscall_stats *s;
	__u64 *start;
	__u32 bucket;

	if (!is_target(id))
		return 0;
	s = this_cpu_stats();
	if (!s)
		return 0;

	/* No entry: the syscall began before attach, or saving it failed. */
	start = bpf_map_lookup_elem(&syscall_start, &id);
	if (!start) {
		s->unmatched_exits++;
		return 0;
	}

	/* Reuse one duration bucket for both histograms. */
	bucket = duration_bucket(bpf_ktime_get_ns() - *start);
	s->duration_hist[bucket]++;

	/* Track completed fsync calls separately. */
	if (ctx->id == X86_64_NR_FSYNC) {
		s->fsync_count++;
		s->fsync_duration_hist[bucket]++;
	}

	/* Count syscalls that returned a negative value. */
	if (ctx->ret < 0)
    	s->errors++;

	/* Remove this thread's saved start time now that the syscall is complete. */
	bpf_map_delete_elem(&syscall_start, &id);
	return 0;
}


//todo 4
SEC("tracepoint/sched/sched_process_exit")
int on_thread_exit(void *ctx)
{
	__u64 id = bpf_get_current_pid_tgid();

	/* exit() never returns, so its saved entry would stay in the map. */
	if (is_target(id))
		bpf_map_delete_elem(&syscall_start, &id);
	return 0;
}
