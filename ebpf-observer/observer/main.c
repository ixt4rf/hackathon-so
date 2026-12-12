#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/types.h>
#include <bpf/libbpf.h>

#include "observer.h"
#include "observer.skel.h"

/* Generated at build time from the system headers; gaps stay NULL. */
static const char *const syscall_names[MAX_SYSCALLS] = {
#include "syscall_names.h"
};

#define SAMPLE_INTERVAL_SEC 1

static volatile sig_atomic_t stopping;

static void on_signal(int sign)
{
	(void)sign;
	stopping = 1;
}

static int parse_pid(const char *str, pid_t *pid)
{
	char *end;
	long val;

	errno = 0;
	val = strtol(str, &end, 10);
	if (errno || end == str || *end || val <= 0 || val > INT_MAX)
		return -1;

	*pid = (pid_t)val;
	return 0;
}

static void stats_add(struct syscall_stats *dst,
			  const struct syscall_stats *src)
{
	int b;

	/* Merge both histograms across CPUs. */
	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++) {
		dst->duration_hist[b] += src->duration_hist[b];
		dst->fsync_duration_hist[b] += src->fsync_duration_hist[b];
		dst->runnable_delay_hist[b] += src->runnable_delay_hist[b];
		dst->off_cpu_hist[b] += src->off_cpu_hist[b];
		dst->page_fault_hist[b] += src->page_fault_hist[b];
		dst->io_hist[b] += src->io_hist[b];
		dst->block_hist[b] += src->block_hist[b];
	}

	dst->errors += src->errors;
	dst->fsync_count += src->fsync_count;
	dst->unmatched_exits += src->unmatched_exits;
	dst->start_failures += src->start_failures;
	dst->cpu_time_ns += src->cpu_time_ns;
	dst->context_switches += src->context_switches;
	dst->runnable_delay_ns += src->runnable_delay_ns;
	dst->off_cpu_ns += src->off_cpu_ns;
	dst->off_cpu_runnable_ns += src->off_cpu_runnable_ns;
	dst->off_cpu_blocked_ns += src->off_cpu_blocked_ns;
	dst->cpu_migrations += src->cpu_migrations;
	dst->page_faults += src->page_faults;
	dst->major_page_faults += src->major_page_faults;
	dst->read_bytes += src->read_bytes;
	dst->write_bytes += src->write_bytes;
	dst->read_ops += src->read_ops;
	dst->write_ops += src->write_ops;
	dst->io_errors += src->io_errors;
	dst->block_requests += src->block_requests;
	dst->block_requests_target += src->block_requests_target;
}

/* TODO 5: turn two cumulative readings into the counts for one interval. */
static void stats_sub(struct syscall_stats *dst,
			  const struct syscall_stats *src)
{
	int b;

	// subtract each field between two syscall_stats structs to get interval reading
	/* The kernel counters never reset: subtract the previous reading, for both histograms. */
	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++) {
		dst->duration_hist[b] -= src->duration_hist[b];
		dst->fsync_duration_hist[b] -= src->fsync_duration_hist[b];
		dst->runnable_delay_hist[b] -= src->runnable_delay_hist[b];
		dst->off_cpu_hist[b] -= src->off_cpu_hist[b];
		dst->page_fault_hist[b] -= src->page_fault_hist[b];
		dst->io_hist[b] -= src->io_hist[b];
		dst->block_hist[b] -= src->block_hist[b];
	}

	dst->errors -= src->errors;
	/* Keep only fsync calls from this interval. */
	dst->fsync_count -= src->fsync_count;
	dst->unmatched_exits -= src->unmatched_exits;
	dst->start_failures -= src->start_failures;
	dst->context_switches -= src->context_switches;
	dst->runnable_delay_ns -= src->runnable_delay_ns;
	dst->off_cpu_ns -= src->off_cpu_ns;
	dst->off_cpu_runnable_ns -= src->off_cpu_runnable_ns;
	dst->off_cpu_blocked_ns -= src->off_cpu_blocked_ns;
	dst->cpu_migrations -= src->cpu_migrations;
	dst->page_faults -= src->page_faults;
	dst->major_page_faults -= src->major_page_faults;
	dst->read_bytes -= src->read_bytes;
	dst->write_bytes -= src->write_bytes;
	dst->read_ops -= src->read_ops;
	dst->write_ops -= src->write_ops;
	dst->io_errors -= src->io_errors;
	dst->block_requests -= src->block_requests;
	dst->block_requests_target -= src->block_requests_target;
}

/* TODO 6: read the per-CPU stats map and sum all CPUs into total. */
static int read_totals(const struct bpf_map *map, struct syscall_stats *percpu,
			   int ncpus, struct syscall_stats *total)
{
	__u32 zero = 0;
	int cpu;
	int err;

	/* A per-CPU lookup returns one value for every possible CPU. */
	err = bpf_map__lookup_elem(map, &zero, sizeof(zero), percpu,
				   ncpus * sizeof(*percpu), 0);
	if (err)
		return err;

	memset(total, 0, sizeof(*total));
	for (cpu = 0; cpu < ncpus; cpu++)
		stats_add(total, &percpu[cpu]);
	return 0;
}

static __u64 monotonic_ns(void)
{
	struct timespec ts;

	/* Same clock as bpf_ktime_get_ns(). */
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* Add the time of target threads that are on a CPU right now. */
static int add_running(const struct bpf_map *map, __u64 *since, int ncpus,
		       __u64 *cpu_ns)
{
	__u32 zero = 0;
	__u64 now;
	int cpu;
	int err;

	err = bpf_map__lookup_elem(map, &zero, sizeof(zero), since,
				   ncpus * sizeof(*since), 0);
	if (err)
		return err;

	now = monotonic_ns();
	for (cpu = 0; cpu < ncpus; cpu++)
		if (since[cpu] && now > since[cpu])
			*cpu_ns += now - since[cpu];
	return 0;
}

/* Process names are chosen by other programs: keep the JSON valid. */
static void print_name(const char *name, int len)
{
	int i;

	for (i = 0; i < len && name[i]; i++) {
		unsigned char c = name[i];

		putchar(c < 32 || c > 126 || c == '"' || c == '\\' ? '?' : c);
	}
}

/* Print this interval's wakers and remove them from the map. */
static void print_wakers(const struct bpf_map *map)
{
	static const char *const via[] = {"task", "softirq", "interrupt"};
	struct waker_key key;
	__u64 count;
	int n;

	printf(",\"woken_by\":[");
	/* Bounded, in case new wakers keep arriving while we drain. */
	for (n = 0; n < MAX_WAKERS; n++) {
		if (bpf_map__get_next_key(map, NULL, &key, sizeof(key)) ||
		    bpf_map__lookup_and_delete_elem(map, &key, sizeof(key),
						    &count, sizeof(count), 0))
			break;
		printf("%s{\"pid\":%u,\"name\":\"", n ? "," : "", key.tgid);
		print_name(key.name, WAKER_NAME_LEN);
		printf("\",\"via\":\"%s\",\"count\":%llu}",
		       via[key.via <= VIA_INTERRUPT ? key.via : VIA_INTERRUPT],
		       (unsigned long long)count);
	}
	printf("]");
}

/* Print this interval's syscalls by number and remove them from the map. */
static void print_syscalls(const struct bpf_map *map)
{
	struct syscall_totals info;
	const char *name;
	__u32 nr;
	int n;

	printf(",\"syscalls\":[");
	for (n = 0; n < MAX_SYSCALLS; n++) {
		if (bpf_map__get_next_key(map, NULL, &nr, sizeof(nr)) ||
		    bpf_map__lookup_and_delete_elem(map, &nr, sizeof(nr),
						    &info, sizeof(info), 0))
			break;
		name = nr < MAX_SYSCALLS ? syscall_names[nr] : NULL;
		printf("%s{\"nr\":%u,\"name\":\"%s\",\"count\":%llu,\"time_ms\":%.3f}",
		       n ? "," : "", nr, name ? name : "?",
		       (unsigned long long)info.count, info.total_ns / 1e6);
	}
	printf("]");
}

/* Print this interval's I/O per descriptor and remove it from the map. */
static void print_io_resources(const struct bpf_map *map)
{
	static const char *const kind[] = {"other", "file", "socket", "pipe"};
	struct io_totals info;
	struct io_key key;
	int n;

	printf(",\"io_by_resource\":[");
	for (n = 0; n < MAX_IO_RESOURCES; n++) {
		if (bpf_map__get_next_key(map, NULL, &key, sizeof(key)) ||
		    bpf_map__lookup_and_delete_elem(map, &key, sizeof(key),
						    &info, sizeof(info), 0))
			break;
		printf("%s{\"fd\":%u,\"kind\":\"%s\",\"ino\":%llu,\"name\":\"",
		       n ? "," : "", key.fd, kind[key.kind <= IO_PIPE ? key.kind : IO_OTHER],
		       (unsigned long long)key.ino);
		print_name(info.name, IO_NAME_LEN);
		printf("\",\"read_bytes\":%llu,\"write_bytes\":%llu,"
		       "\"read_operations\":%llu,\"write_operations\":%llu,"
		       "\"errors\":%llu}",
		       (unsigned long long)info.read_bytes,
		       (unsigned long long)info.write_bytes,
		       (unsigned long long)info.read_ops,
		       (unsigned long long)info.write_ops,
		       (unsigned long long)info.errors);
	}
	printf("]");
}

static void print_hist(const char *name, const __u64 *hist)
{
	int b;

	printf(",\"%s\":[", name);
	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++)
		printf("%s%llu", b ? "," : "", (unsigned long long)hist[b]);
	printf("]");
}

/* One thread start/exit per line; the "event" key tells it from a sample. */
static int handle_event(void *ctx, void *data, size_t size)
{
	static const char *const type[] = {"thread_start", "thread_exit"};
	const struct thread_event *e = data;

	if (size < sizeof(*e))
		return 0;
	printf("{\"timestamp\":%lld,\"event\":\"%s\",\"pid\":%d,\"tid\":%u,\"name\":\"",
	       (long long)time(NULL), type[e->type <= THREAD_EXIT ? e->type : THREAD_EXIT],
	       *(pid_t *)ctx, e->tid);
	print_name(e->comm, sizeof(e->comm));
	printf("\"}\n");
	fflush(stdout);
	return 0;
}

static void print_sample(pid_t pid, const struct syscall_stats *s,
			 __u64 cpu_ns, double cpu_percent, __u64 rss_bytes)
{
	unsigned long long calls = 0;
	int b;

	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++)
		calls += s->duration_hist[b];

	printf("{\"timestamp\":%lld,\"pid\":%d", (long long)time(NULL), pid);
	printf(",\"cpu_time_ms\":%llu", (unsigned long long)(cpu_ns / 1000000));
	printf(",\"cpu_percent\":%.1f", cpu_percent);
	printf(",\"rss_bytes\":%llu", (unsigned long long)rss_bytes);
	printf(",\"context_switches\":%llu",
		   (unsigned long long)s->context_switches);
	printf(",\"runnable_delay_ms\":%.3f", s->runnable_delay_ns / 1e6);
	printf(",\"runnable_delay_histogram\":[");
	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++)
		printf("%s%llu", b ? "," : "",
		       (unsigned long long)s->runnable_delay_hist[b]);
	printf("]");
	printf(",\"off_cpu_ms\":%.3f", s->off_cpu_ns / 1e6);
	printf(",\"off_cpu_runnable_ms\":%.3f", s->off_cpu_runnable_ns / 1e6);
	printf(",\"off_cpu_blocked_ms\":%.3f", s->off_cpu_blocked_ns / 1e6);
	print_hist("off_cpu_histogram", s->off_cpu_hist);
	printf(",\"cpu_migrations\":%llu", (unsigned long long)s->cpu_migrations);
	printf(",\"page_faults\":%llu", (unsigned long long)s->page_faults);
	printf(",\"minor_page_faults\":%llu",
	       (unsigned long long)(s->page_faults - s->major_page_faults));
	printf(",\"major_page_faults\":%llu",
	       (unsigned long long)s->major_page_faults);
	print_hist("page_fault_duration_histogram", s->page_fault_hist);
	printf(",\"read_bytes\":%llu", (unsigned long long)s->read_bytes);
	printf(",\"write_bytes\":%llu", (unsigned long long)s->write_bytes);
	printf(",\"read_operations\":%llu", (unsigned long long)s->read_ops);
	printf(",\"write_operations\":%llu", (unsigned long long)s->write_ops);
	printf(",\"io_errors\":%llu", (unsigned long long)s->io_errors);
	print_hist("io_duration_histogram", s->io_hist);
	/* All processes, device level; the target's share is a lower bound. */
	printf(",\"block_io_requests\":%llu", (unsigned long long)s->block_requests);
	printf(",\"block_io_requests_target\":%llu",
	       (unsigned long long)s->block_requests_target);
	print_hist("block_io_latency_histogram", s->block_hist);
	printf(",\"syscall_count\":%llu", calls);
	printf(",\"syscall_errors\":%llu", (unsigned long long)s->errors);
	/* Print the interval count as a JSON field. */
	printf(",\"fsync_count\":%llu", (unsigned long long)s->fsync_count);
	printf(",\"unmatched_exits\":%llu",
		   (unsigned long long)s->unmatched_exits);
	printf(",\"start_failures\":%llu",
		   (unsigned long long)s->start_failures);
	printf(",\"syscall_duration_histogram\":[");
	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++)
		printf("%s%llu", b ? "," : "",
			   (unsigned long long)s->duration_hist[b]);

	/* Print the fsync duration buckets for this interval. */
	printf("],\"fsync_duration_histogram\":[");
	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++)
		printf("%s%llu", b ? "," : "",
			   (unsigned long long)s->fsync_duration_hist[b]);
	printf("]");
}

int main(int argc, char **argv)
{
	struct syscall_stats prev = {0}, cur, delta;
	struct syscall_stats *percpu = NULL;
	struct observer_bpf *skel = NULL;
	struct ring_buffer *rb = NULL;
	__u64 start_ns, next_ns, k = 1;
	__u64 cpu_ns, prev_cpu_ns = 0;
	__u64 now, prev_ns;
	__u64 *since = NULL;
	long page_size = sysconf(_SC_PAGESIZE);
	int ret = 1;
	int ncpus;
	pid_t pid;
	int err;

	if (argc != 2 || parse_pid(argv[1], &pid)) {
		fprintf(stderr, "Usage: %s PID\n", argv[0]);
		return 1;
	}

	ncpus = libbpf_num_possible_cpus();
	if (ncpus <= 0) {
		fprintf(stderr, "Cannot determine CPU count: %s\n",
			strerror(-ncpus));
		return 1;
	}

	percpu = calloc(ncpus, sizeof(*percpu));
	since = calloc(ncpus, sizeof(*since));
	if (!percpu || !since) {
		perror("calloc");
		goto out;
	}

	skel = observer_bpf__open();
	if (!skel) {
		fprintf(stderr, "Failed to open BPF object\n");
		goto out;
	}
	skel->rodata->target_tgid = pid;

	err = observer_bpf__load(skel);
	if (!err)
		err = observer_bpf__attach(skel);
	if (err) {
		fprintf(stderr, "Failed to load/attach BPF programs: %s\n",
			strerror(-err));
		goto out;
	}

	rb = ring_buffer__new(bpf_map__fd(skel->maps.events), handle_event,
			      &pid, NULL);
	if (!rb) {
		fprintf(stderr, "Failed to create ring buffer\n");
		goto out;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	fprintf(stderr, "Watching PID %d; Ctrl-C to stop.\n", pid);

	prev_ns = start_ns = monotonic_ns();
	while (!stopping) {
		/* Absolute deadlines, so samples don't drift; after a stall, skip the missed ones instead of catching up. */
		do
			next_ns = start_ns + k++ * SAMPLE_INTERVAL_SEC * 1000000000ULL;
		while (next_ns <= monotonic_ns());
		while (!stopping && (now = monotonic_ns()) < next_ns) {
			err = ring_buffer__poll(rb, (next_ns - now + 999999) / 1000000);
			if (err < 0 && err != -EINTR) {
				fprintf(stderr, "Failed to poll events: %s\n",
					strerror(-err));
				goto out;
			}
		}
		if (stopping)
			break; /* don't emit a partial interval */

		err = read_totals(skel->maps.stats, percpu, ncpus, &cur);
		cpu_ns = cur.cpu_time_ns;
		if (!err)
			err = add_running(skel->maps.running_since, since,
					  ncpus, &cpu_ns);
		if (err) {
			fprintf(stderr, "Failed to read stats: %s\n",
				strerror(-err));
			goto out;
		}
		delta = cur;
		stats_sub(&delta, &prev);
		prev = cur;
		/* The two maps are read at slightly different times: never go back. */
		if (cpu_ns < prev_cpu_ns)
			cpu_ns = prev_cpu_ns;
		now = monotonic_ns();
		print_sample(pid, &delta, cpu_ns,
			     100.0 * (cpu_ns - prev_cpu_ns) / (now - prev_ns),
			     skel->bss->rss_pages * page_size);
		print_wakers(skel->maps.wakers);
		print_syscalls(skel->maps.syscalls);
		print_io_resources(skel->maps.io_resources);
		printf(",\"io_resources_lost\":%llu",
		       (unsigned long long)skel->bss->io_resources_lost);
		printf(",\"events_lost\":%llu",
		       (unsigned long long)skel->bss->events_lost);
		printf(",\"syscalls_lost\":%llu",
		       (unsigned long long)skel->bss->syscalls_lost);
		/* Total since attach: non-zero means woken_by is incomplete. */
		printf(",\"wakeups_lost\":%llu}\n",
		       (unsigned long long)skel->bss->wakeups_lost);
		fflush(stdout);
		prev_cpu_ns = cpu_ns;
		prev_ns = now;
	}
	ret = 0;

out:
	ring_buffer__free(rb);
	observer_bpf__destroy(skel);
	free(percpu);
	free(since);
	return ret;
}
