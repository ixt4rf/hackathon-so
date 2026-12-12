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
	}

	dst->errors += src->errors;
	dst->fsync_count += src->fsync_count;
	dst->unmatched_exits += src->unmatched_exits;
	dst->start_failures += src->start_failures;
	dst->cpu_time_ns += src->cpu_time_ns;
	dst->context_switches += src->context_switches;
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
	}

	dst->errors -= src->errors;
	/* Keep only fsync calls from this interval. */
	dst->fsync_count -= src->fsync_count;
	dst->unmatched_exits -= src->unmatched_exits;
	dst->start_failures -= src->start_failures;
	dst->context_switches -= src->context_switches;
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
	printf("]}\n");
	fflush(stdout);
}

int main(int argc, char **argv)
{
	struct syscall_stats prev = {0}, cur, delta;
	struct syscall_stats *percpu = NULL;
	struct observer_bpf *skel = NULL;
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

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	fprintf(stderr, "Watching PID %d; Ctrl-C to stop.\n", pid);

	prev_ns = monotonic_ns();
	while (!stopping) {
		sleep(SAMPLE_INTERVAL_SEC);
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
		prev_cpu_ns = cpu_ns;
		prev_ns = now;
	}
	ret = 0;

out:
	observer_bpf__destroy(skel);
	free(percpu);
	free(since);
	return ret;
}
